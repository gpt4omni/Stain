// Exercise the actual helper socket and child lifecycle without GTK or a player.
#include "session.h"
#include "web_bus.h"
#include "webview.h"

#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
jlong current = 7;
int launches, closed, joins, shutdowns;
bool oversized, switch_on_launch;

// The held page notices EOF but refuses to quit. A blocking implementation
// would kill it and launch a replacement before the first poll returns.
constexpr auto helper = R"PY(
import json, os, sys, time
line = sys.stdin.buffer.readline()
if not line:
    sys.exit(0)
data = json.loads(line)
assert len(sys.argv) == 1 and "STAIN_VERSION_NAME" not in os.environ
assert data["version"] == "1.2" and data["session"] == "synthetic"
if data["url"] == "https://www.roblox.com/hold":
    open("ready", "w").close()
    assert os.read(0, 1) == b""
    open("eof", "w").close()
    time.sleep(5)
elif data["url"] == "https://www.roblox.com/join":
    os.write(0, b"placeId=123&gameInstanceId=job")
    open("sent", "w").close()
else:
    raise AssertionError("superseded page opened")
)PY";

void await_file(const char* path) {
    while (!fs::exists(path)) std::this_thread::sleep_for(1ms);
}

void hold() {
    fs::remove("ready");
    fs::remove("eof");
    stain::web::request("https://www.roblox.com/hold");
    stain::web::poll(nullptr);
    await_file("ready");
}

void no_children() {
    assert(waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD);
}

void drain() {
    while (stain::web::pending.load()) {
        stain::web::poll(nullptr);
        std::this_thread::sleep_for(1ms);
    }
    no_children();
}

void exercise() {
    using namespace stain::web;
    enable();
    hold();
    request("https://www.roblox.com/superseded");
    poll(nullptr);
    assert(launches == 1 && closed == 0);
    await_file("eof");
    std::thread([] { request("https://www.roblox.com/join"); }).join();
    drain();
    assert(launches == 2 && closed == 1 && joins == 1);

    hold();
    request("https://www.roblox.com/join");
    poll(nullptr);
    dismiss();
    drain();
    assert(launches == 3 && closed == 2 && joins == 1);

    // A reply from the previous account must be discarded.
    fs::remove("sent");
    request("https://www.roblox.com/join");
    poll(nullptr);
    await_file("sent");
    ++current;
    drain();
    assert(launches == 4 && closed == 3 && joins == 1);

    // Even a failed send must reap the freshly spawned child exactly once.
    oversized = true;
    request("https://www.roblox.com/join");
    drain();
    oversized = false;
    assert(launches == 5 && closed == 4 && joins == 1);

    hold();
    dismiss();
    poll(nullptr);
    assert(closed == 4 && pending.load());
    request("https://www.roblox.com/join");
    stop();
    stop();
    request("https://www.roblox.com/join");
    assert(!pending.load() && shutdowns == 1 && launches == 6 && closed == 4);
    no_children();

    // A fresh lifecycle must reject untrusted links without launching a helper.
    enable();
    request("https://elsewhere.invalid/");
    drain();
    assert(launches == 6 && closed == 5 && joins == 1);

    // Dismissing before the first poll still completes the opening request.
    request("https://www.roblox.com/join");
    dismiss();
    drain();
    assert(launches == 6 && closed == 6);
    dismiss();
    drain();
    assert(closed == 6);

    // A replacement belongs to the account that requested it. Switching
    // during the grace period must not open it as the next user.
    hold();
    request("https://www.roblox.com/join");
    poll(nullptr);
    ++current;
    drain();
    assert(launches == 7 && closed == 7 && joins == 1);

    // Also cover an account change while starting the new helper.
    switch_on_launch = true;
    request("https://www.roblox.com/join");
    drain();
    switch_on_launch = false;
    assert(launches == 8 && closed == 8 && joins == 1);
    request("https://www.roblox.com/join");
    drain();
    assert(launches == 9 && closed == 9 && joins == 2);
    stop();
}
} // namespace

stain::session::User stain::session::user() {
    User result;
    result.id = current;
    return result;
}

std::string stain::session::web_session(jlong& account) {
    ++launches;
    if (switch_on_launch) ++current;
    account = current;
    return oversized ? std::string(65536, 'x') : "synthetic";
}

void stain::web::arm(JNIEnv*, void*) {}
void stain::web::report_closed(JNIEnv*) { ++closed; }
void stain::web::shutdown_bus() { ++shutdowns; }
bool stain::web::join_server(JNIEnv*, std::string_view choice) {
    assert(choice == "placeId=123&gameInstanceId=job");
    ++joins;
    return true;
}

int main(int argc, char** argv) {
    // The host finds its helper beside /proc/self/exe. Run a private copy
    // with an empty desktop environment, never touching an installed helper.
    // Match the host's readlink operation. Under user-mode QEMU, stat on
    // the proc entry can identify the emulator instead of the guest.
    const auto binary = fs::read_symlink("/proc/self/exe");
    if (argc == 2) {
        assert(std::string_view(argv[1]) == "--fixture" && fs::equivalent(binary, "host"));
        alarm(10);
        exercise();
        return 0;
    }
    char scratch[] = "stain-webview-XXXXXX";
    assert(mkdtemp(scratch));
    fs::path root(scratch);
    fs::copy_file(binary, root / "host");
    std::ofstream(root / "webview.py") << helper;
    auto child = fork();
    assert(child >= 0);
    if (!child) {
        assert(!chdir(scratch));
        char version[] = "STAIN_VERSION_NAME=1.2";
        char* env[]{version, nullptr};
        execle("./host", "host", "--fixture", nullptr, env);
        _exit(127);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    fs::remove_all(root);
    assert(WIFEXITED(status) && !WEXITSTATUS(status));
}
