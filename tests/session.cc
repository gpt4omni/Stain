// The real JNI tables, a synthetic engine, and an in-memory keyring.
#include "jni_vm.h"
#include "keyring.h"
#include "loader.h"
#include "rejoin.h"
#include "session_data.h"

#include <atomic>
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <map>
#include <poll.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
namespace session = stain::session;
namespace {
using std::string;
using std::string_view;

constexpr char login_json[] = R"({"userId":6000000001,"username":"TestPlayer","displayName":"☀",
    "isUnder13":false,"membershipType":2,"hasRobloxSubscription":true,"unrelated":"ignore"})";
const session::User player{6000000001, "TestPlayer", "☀", 2, false, true};
const string prefix = "#HttpOnly_.roblox.com\tTRUE\t/\tTRUE\t0\t.ROBLOSECURITY\t";
const string other = ".roblox.com\tTRUE\t/\tFALSE\t0\tUnrelated\tignore";

void check_data() {
    using namespace stain::session;
    assert(parse_user(login_json) == player);
    assert(!parse_user("invalid") && !parse_user(R"({"userId":2})"));
    assert(!parse_user(R"({"userId":0,"username":"x"})"));
    assert(!parse_user(R"({"userId":9223372036854775808,"username":"x"})"));
    assert(!parse_user(R"({"userId":2,"username":"x\u0000y"})"));
    assert(parse_user(R"({"userId":2,"username":"x"})")->under13);
    const string row = prefix + "synthetic==";
    const Cookie expected{"synthetic==", 0};
    assert(parse_cookie(other + "; " + row) == expected);
    assert(!parse_cookie(other) && !parse_cookie(row + "; " + row));
    assert(!parse_cookie(prefix) && !parse_cookie(row + "\n") && !parse_cookie(row + ";x"));
    assert(!parse_cookie(".example.org\tTRUE\t/\tTRUE\t0\t.ROBLOSECURITY\tx"));
    assert(!parse_cookie(".roblox.com\tTRUE\t/account\tTRUE\t0\t.ROBLOSECURITY\tx"));
    assert(!parse_cookie(".roblox.com\tTRUE\t/\tTRUE\t1\t.ROBLOSECURITY\tx"));
    const Record record{player, expected};
    assert(decode(encode(record)) == record);
    assert(!decode(login_json) && !decode(encode({player, {"expired", 1}})));
    assert(!decode(encode({player, {"x; unwanted=y", 0}})));
}

std::map<string, string> items;
bool fail_erase, drop_restore, logout_during_read;
std::atomic<bool> fail_next_save{};
string jar, restored_header, native_id;
const auto main_thread = std::this_thread::get_id();

string text(JNIEnv* env, jstring value) {
    assert(std::this_thread::get_id() == main_thread);
    auto chars = env->GetStringUTFChars(value, nullptr);
    assert(chars);
    string result(chars);
    env->ReleaseStringUTFChars(value, chars);
    return result;
}

jstring get(JNIEnv* env, jclass, jstring domain) {
    assert(text(env, domain) == session::domain);
    if (logout_during_read) std::thread(session::logout).join();
    return env->NewStringUTF(jar.c_str());
}
void put(JNIEnv* env, jclass, jstring domain, jstring header) {
    assert(text(env, domain) == session::domain);
    restored_header = text(env, header);
    assert(restored_header.starts_with(".ROBLOSECURITY="));
    if (!drop_restore) jar = prefix + restored_header.substr(restored_header.find('=') + 1);
}
void set_user(JNIEnv* env, jclass, jstring id) { native_id = text(env, id); }

void start(const fs::path& dir) {
    stain::rejoin::configure(dir);
    jar = other;
    restored_header.clear();
    native_id.clear();
    session::open(dir, &jar);
    assert(!session::user().id && restored_header.empty() && native_id.empty());
    session::restore(stain_env());
}
void select_public_server() {
    using namespace stain::rejoin;
    requested("placeId=42&gameInstanceId=12345678-1234-4321-8123-123456789abc");
    published(true);
    started(1);
    loaded(1, 42);
    assert(!last().empty());
}
void stop() {
    session::poll(stain_env(), true);
    session::close();
}

void login_while_locked(const fs::path& dir) {
    start(dir);
    // The writer reports failure under the session lock. Wait for that
    // report so a switch cannot race ahead of the failed save.
    int notice[2];
    assert(pipe(notice) == 0);
    auto saved = dup(STDERR_FILENO);
    assert(saved >= 0 && dup2(notice[1], STDERR_FILENO) == STDERR_FILENO);
    close(notice[1]);
    fail_next_save = true;
    jar = prefix + "synthetic-retry";
    session::login(login_json);
    session::poll(stain_env());
    pollfd fd{notice[0], POLLIN, 0};
    assert(poll(&fd, 1, 2500) == 1 && (fd.revents & POLLIN));
    assert(dup2(saved, STDERR_FILENO) == STDERR_FILENO);
    close(saved);
    close(notice[0]);
    assert(!fail_next_save);
}

void check_profile(const fs::path& dir) {
    for (auto& file : fs::recursive_directory_iterator(dir)) {
        if (!file.is_regular_file()) continue;
        std::ifstream in(file.path());
        string contents(std::istreambuf_iterator<char>{in}, {});
        assert(contents.find("synthetic") == string::npos);
        assert(contents.find(player.username) == string::npos);
    }
}
} // namespace

namespace stain::keyring {
Result load(const string& key, string& result) {
    result.clear();
    if (!items.contains(key)) return Result::missing;
    result = items.at(key);
    return Result::ok;
}
bool save(const string& key, const string& data) {
    assert(!key.empty() && key.find(player.username) == string::npos);
    assert(data.find("ignore") == string::npos);
    if (fail_next_save.exchange(false)) return false;
    items[key] = data;
    return true;
}
bool erase(const string& key) {
    if (fail_erase) return false;
    items.erase(key);
    return true;
}
} // namespace stain::keyring

jvalue stain_call(JNIEnv*, jobject, const char*, const char*, const char*, const jvalue*) { return {}; }
void* stain_symbol(void* handle, const char* symbol) {
    assert(handle == &jar);
    const string_view s(symbol);
    if (s.ends_with("_nativeSetMultipleCookies")) return reinterpret_cast<void*>(put);
    if (s.ends_with("_nativeGetCookiesForDomain")) return reinterpret_cast<void*>(get);
    if (s.ends_with("_nativeSetUserId")) return reinterpret_cast<void*>(set_user);
    return nullptr;
}

int main() {
    check_data();
    char scratch[] = "/tmp/stain-session.XXXXXX";
    assert(mkdtemp(scratch));
    auto profile = fs::path(scratch) / "player", second = fs::path(scratch) / "second";
    fs::create_directory(profile);
    fs::create_directory(second);

    start(profile);
    assert(!session::user().id);
    select_public_server(); // A stale record with no remembered account.
    jlong page_user = -1;
    assert(session::web_session(page_user).empty() && !page_user);
    jar += "; " + prefix + "synthetic";
    std::thread([] { session::login(login_json); }).join();
    assert(session::user() == player);
    assert(stain::rejoin::last().empty());
    session::poll(stain_env());
    stop();
    assert(items.size() == 1);
    check_profile(profile);

    start(second);
    assert(!session::user().id && restored_header.empty());
    stop();

    // A native setter that silently discarded the header cannot authenticate.
    drop_restore = true;
    start(profile);
    assert(!restored_header.empty() && !session::user().id && native_id.empty());
    stop();
    drop_restore = false;

    start(profile);
    assert(session::user() == player && native_id == "6000000001");
    select_public_server();
    session::login(login_json);
    assert(!stain::rejoin::last().empty());
    assert(session::web_session(page_user) == "synthetic" && page_user == player.id);
    assert(restored_header == ".ROBLOSECURITY=synthetic");
    jar = prefix + "synthetic-rotated";
    session::changed();
    stop();
    start(profile);
    assert(restored_header == ".ROBLOSECURITY=synthetic-rotated");
    assert(!stain::rejoin::last().empty());
    assert(session::web_session(page_user) == "synthetic-rotated" && page_user == player.id);
    // A sign-out on an engine thread invalidates the snapshot in progress.
    logout_during_read = true;
    jar = prefix + "synthetic-stale";
    session::changed();
    session::poll(stain_env());
    logout_during_read = false;
    assert(!session::user().id);
    assert(stain::rejoin::last().empty());
    assert(session::web_session(page_user).empty() && !page_user);
    session::changed(); // A late sync still sees the old jar.
    stop();
    assert(items.empty());

    start(profile);
    assert(!session::user().id && restored_header.empty());
    jar = prefix + "synthetic";
    session::login(login_json);
    stop();
    assert(items.size() == 1);
    start(profile);
    assert(session::user() == player);
    fail_erase = true;
    session::logout();
    stop();
    assert(!items.empty());
    fail_erase = false;
    start(profile);
    assert(!session::user().id && restored_header.empty());
    stop();
    // A new login can reach Java before the client's cookie changes.
    start(second);
    jar = prefix + "synthetic-first";
    session::login(login_json);
    session::poll(stain_env());
    select_public_server();
    session::login(R"({"userId":9,"username":"Next"})", true);
    assert(stain::rejoin::last().empty());
    stop();
    start(second);
    assert(!session::user().id && restored_header.empty());
    session::login(R"({"userId":9,"username":"Next"})");
    jar = prefix + "synthetic-next";
    stop();
    start(second);
    assert(session::user().id == 9 && restored_header == ".ROBLOSECURITY=synthetic-next");
    session::logout();
    stop();
    check_profile(profile);

    // A failed save must not let the next account inherit this cookie.
    login_while_locked(second);
    session::login(R"({"userId":9,"username":"Next"})", true);
    stop();
    start(second);
    assert(!session::user().id && restored_header.empty());
    stop();

    // Without a switch, the same cookie should be retried at shutdown.
    login_while_locked(second);
    stop();
    start(second);
    assert(session::user() == player && restored_header == ".ROBLOSECURITY=synthetic-retry");
    session::logout();
    stop();
    check_profile(second);
    fs::remove_all(scratch);
}
