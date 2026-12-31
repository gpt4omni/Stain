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
bool changed{};
std::optional<std::string> queued;
pid_t child = -1;
int channel = -1;
jlong account = 0;
using Clock = std::chrono::steady_clock;
Clock::time_point next_check{};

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

bool reap(std::string* selection = nullptr) {
    int status = 0;
    if (child < 0) return true;
    auto pid = waitpid(child, &status, WNOHANG);
    if (!pid || (pid < 0 && errno == EINTR)) return false;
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
    return true;
}

void close_child() {
    if (child < 0) return;
    // Losing the private socket also closes the helper if the player dies.
    if (channel >= 0) close(std::exchange(channel, -1));
    for (int i = 0; i < 25; ++i) {
        if (reap()) return;
        std::this_thread::sleep_for(4ms);
    }
    kill(child, SIGKILL);
    while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
    child = -1;
    account = 0;
}

bool open_page(const std::string& url) {
    auto script = helper();
    if (script.empty() || !trusted_site(url)) return false;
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
    auto link = json_object_new_string(url.c_str());
    if (!link) {
        close_child();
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
    const bool sent = message.size() <= 65536 &&
        send(channel, message.data(), message.size(), MSG_DONTWAIT | MSG_NOSIGNAL) == ssize_t(message.size());
    explicit_bzero(message.data(), message.size());
    if (!sent) close_child();
    return sent;
}

void enqueue(std::optional<std::string> link) {
    std::lock_guard lock(mutex);
    if (!enabled) return;
    queued = std::move(link);
    changed = true;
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

void request(std::string url) { enqueue(std::move(url)); }
void dismiss() { enqueue(std::nullopt); }

void process(JNIEnv* env) {
    std::optional<std::string> open;
    bool update = false;
    {
        std::lock_guard lock(mutex);
        update = std::exchange(changed, false);
        open = std::exchange(queued, std::nullopt);
        pending.store(update || child >= 0, std::memory_order_release);
    }
    if (update) {
        bool was_open = child >= 0;
        close_child();
        if (open && open_page(*open)) {
            next_check = Clock::now() + 50ms;
            return;
        }
        if (open)
            std::fputs("stain: could not open the requested in-app page.\n", stderr);
        if (open || was_open) report_closed(env);
    } else if (child >= 0 && Clock::now() >= next_check) {
        next_check = Clock::now() + 50ms;
        if (account != session::user().id) close_child();
        std::string selection;
        if (reap(&selection)) {
            if (!selection.empty()) {
                if (!join_server(env, selection))
                    std::fputs("stain: server selection unavailable.\n", stderr);
                explicit_bzero(selection.data(), selection.size());
            }
            report_closed(env);
        }
    }
}

void stop() {
    {
        std::lock_guard lock(mutex);
        if (!enabled) return;
        enabled = false;
        changed = false;
        queued.reset();
        pending.store(false, std::memory_order_release);
    }
    shutdown_bus();
    close_child();
}
} // namespace stain::web
