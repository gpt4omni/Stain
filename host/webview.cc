#include "webview.h"

#include "session.h"
#include "web_bus.h"

#include <json-c/json.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <spawn.h>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace stain::web {
using namespace std::chrono_literals;
std::atomic<bool> pending{};

namespace {
std::mutex mutex;
bool enabled{};
std::atomic<bool> changed{};
struct Page {
    std::string url;
    jlong owner{};
};
std::optional<Page> queued;
pid_t child = -1;
int channel = -1;
jlong account = 0;
using Clock = std::chrono::steady_clock;
constexpr auto close_interval = 4ms;
Clock::time_point next_check{};
std::optional<Clock::time_point> kill_at;

std::filesystem::path helper() {
    // AppImage's native host lives under usr/lib/stain, outside usr/bin.
    std::error_code error;
    auto binary = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error || !binary.is_absolute()) return {};
    auto dir = binary.parent_path();
    if (dir.filename() == "stain" && dir.parent_path().filename() == "lib" &&
        dir.parent_path().parent_path().filename() == "usr")
        dir = dir.parent_path().parent_path() / "bin";
    auto script = dir / "webview.py";
    return std::filesystem::is_regular_file(script, error) ? script : std::filesystem::path{};
}

void begin_close() {
    if (channel < 0) return;
    // EOF tells the helper to quit and discards any pending selection. Keep
    // its PID until it exits so a replacement never overlaps the old window.
    close(std::exchange(channel, -1));
    next_check = {};
    kill_at = Clock::now() + 100ms;
}

bool reap(std::string* selection = nullptr) {
    int status = 0;
    if (child < 0) return true;
    auto pid = waitpid(child, &status, WNOHANG);
    if (!pid) {
        if (kill_at && Clock::now() >= *kill_at) {
            kill(child, SIGKILL);
            kill_at.reset();
        }
        return false;
    }
    if (pid < 0 && errno == EINTR) return false;
    if (pid > 0 && WIFEXITED(status) && WEXITSTATUS(status))
        std::fputs("stain: in-app page unavailable. Check Python, PyGObject and WebKitGTK.\n", stderr);
    if (selection && channel >= 0 && pid > 0 && WIFEXITED(status) && !WEXITSTATUS(status) &&
        account && account == session::user().id) {
        char reply[1025];
        auto count = recv(channel, reply, sizeof(reply), MSG_DONTWAIT);
        if (count > 0 && size_t(count) < sizeof(reply)) selection->assign(reply, count);
        explicit_bzero(reply, sizeof(reply));
    }
    if (channel >= 0) close(channel);
    channel = -1;
    child = -1;
    account = 0;
    kill_at.reset();
    return true;
}

bool open_page(const Page& page) {
    if (!trusted_site(page.url)) return false;
    auto script = helper();
    if (script.empty()) return false;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets)) return false;
    // Private channel, with no links or session data in argv or the environment.
    // Close all game descriptors and reset the AppImage private library paths.
    char python[] = "/usr/bin/python3", flags[] = "-IB";
    char* args[]{python, flags, const_cast<char*>(script.c_str()), nullptr};
    std::vector<char*> env;
    for (char** var = environ; *var; ++var) {
        std::string_view entry(*var);
        if (!entry.starts_with("LD_") && !entry.starts_with("STAIN_") &&
            (!entry.starts_with("WEBKIT_") || entry == "WEBKIT_DISABLE_DMABUF_RENDERER=1")) env.push_back(*var);
    }
    env.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    bool spawned = false;
    if (!posix_spawn_file_actions_init(&actions)) {
        spawned = !posix_spawn_file_actions_adddup2(&actions, sockets[1], STDIN_FILENO) &&
                  !posix_spawn_file_actions_addclosefrom_np(&actions, 3) &&
                  !posix_spawn(&child, python, &actions, nullptr, args, env.data());
        posix_spawn_file_actions_destroy(&actions);
    }
    close(sockets[1]);
    if (!spawned) {
        close(sockets[0]);
        child = -1;
        return false;
    }
    channel = sockets[0];
    auto link = json_object_new_string(page.url.c_str());
    if (!link) {
        begin_close();
        return false;
    }
    std::string message = "{\"url\":";
    message += json_object_to_json_string_ext(link, JSON_C_TO_STRING_PLAIN);
    json_object_put(link);
    if (auto version = std::getenv("STAIN_VERSION_NAME")) {
        std::string_view name(version);
        if (!name.empty() && name.size() <= 32 && name.find_first_not_of("0123456789.") == name.npos)
            message += ",\"version\":\"" + std::string(name) + "\"";
    }
    auto session = stain::session::web_session(account);
    // The session parser admits only printable cookie octets excluding
    // quotes and backslashes. Never persist this temporary copy.
    message.reserve(message.size() + session.size() + 20);
    message += ",\"session\":\"";
    message += session;
    message += "\"}\n";
    explicit_bzero(session.data(), session.size());
    // The account can change again between the activity poll and web_session.
    const bool sent = account == page.owner && message.size() <= 65536 &&
        send(channel, message.data(), message.size(), MSG_DONTWAIT | MSG_NOSIGNAL) == ssize_t(message.size());
    explicit_bzero(message.data(), message.size());
    if (!sent) begin_close();
    return sent;
}

void enqueue(std::optional<Page> page) {
    std::lock_guard lock(mutex);
    if (!enabled) return;
    // A dismiss can arrive before the first poll. Preserve the opening
    // request's close acknowledgement using the bus's empty URL convention.
    // Reconstruct the page so a short replacement or a dismiss releases
    // the prior URL's allocation even while waiting for the child to exit.
    if (page) queued.emplace(std::move(*page));
    else if (queued) queued.emplace();
    changed.store(true, std::memory_order_release);
    pending.store(true, std::memory_order_release);
}
} // namespace

bool trusted_site(std::string_view url) {
    return url.size() <= 16384 && url.starts_with("https://www.roblox.com/") &&
           std::none_of(url.begin(), url.end(), [](unsigned char c) {
               return c <= 32 || c == 127 || c == '\\';
           });
}

void enable() {
    std::lock_guard lock(mutex);
    enabled = true;
}

void ready(JNIEnv* env, void* handle) {
    if (enabled) arm(env, handle);
}

void request(std::string url) {
    // Keep only the requesting account ID while a previous helper exits.
    auto owner = url.empty() ? 0 : session::user().id;
    enqueue(Page{std::move(url), owner});
}
void dismiss() { enqueue(std::nullopt); }

void process(JNIEnv* env) {
    const bool was_open = child >= 0;
    if (was_open) {
        if (changed.load(std::memory_order_acquire)) begin_close();
        auto now = Clock::now();
        if (now < next_check) return;
        if (channel >= 0 && account != session::user().id) begin_close();
        next_check = now + (channel >= 0 ? 50ms : close_interval);
    }
    std::string selection;
    if (!reap(&selection)) return;

    // Leave requests in the queue while closing. New requests supersede
    // earlier ones, and a dismiss can still cancel a pending replacement.
    std::optional<Page> open;
    bool update, launch;
    {
        std::lock_guard lock(mutex);
        update = changed.exchange(false, std::memory_order_relaxed);
        open = std::exchange(queued, std::nullopt);
        launch = open && !open->url.empty();
        pending.store(launch, std::memory_order_release);
    }
    if (!selection.empty()) {
        if (!update && !join_server(env, selection))
            std::fputs("stain: server selection unavailable.\n", stderr);
        explicit_bzero(selection.data(), selection.size());
    }
    if (launch && open->owner == session::user().id) {
        if (open_page(*open)) {
            next_check = Clock::now() + 50ms;
            return;
        }
        std::fputs("stain: could not open the requested in-app page.\n", stderr);
        if (child >= 0) return; // Failed send. Report once the helper exits.
    }
    if (open || was_open) report_closed(env);
}

void stop() {
    {
        std::lock_guard lock(mutex);
        if (!enabled) return;
        enabled = false;
        changed.store(false, std::memory_order_relaxed);
        queued.reset();
        pending.store(false, std::memory_order_release);
    }
    shutdown_bus();
    // No further polls after shutdown. Finish the same grace period here,
    // then wait for the killed helper so the player leaves no zombies.
    begin_close();
    while (kill_at) {
        if (reap()) return;
        if (kill_at) std::this_thread::sleep_for(close_interval);
    }
    if (child >= 0) {
        while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
        child = -1;
        account = 0;
    }
}
} // namespace stain::web
