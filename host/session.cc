#include "session.h"
#include "rejoin.h"

#include "jni_vm.h"
#include "keyring.h"
#include "loader.h"
#include "session_data.h"

#include <glib.h>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace stain::session {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct Engine {
    jclass settings{};
    jstring site{};
    jstring (*get)(JNIEnv*, jclass, jstring){};
    void (*set)(JNIEnv*, jclass, jstring, jstring){};
    void (*set_id)(JNIEnv*, jclass, jstring){};
} engine;

struct State {
    std::mutex mutex;
    User current;
    unsigned generation{};
    std::optional<Record> startup, last;
    std::string previous;
    std::string profile;
    std::filesystem::path marker;

    // Only the activity thread calls into the engine. Callbacks just update
    // state and request a snapshot once the native has returned.
    std::atomic<bool> dirty{};
    Clock::time_point next{};
    bool publish_id{};

    std::thread writer;
    std::condition_variable wake;
    std::optional<Record> pending;
    bool erase{}, stopping{}, retry_save{};
} state;

void warning() {
    std::fputs("stain: cannot save sign-in. Check that the desktop keyring is unlocked.\n", stderr);
}

// The empty marker is permission to restore this profile's keyring entry.
// Recreating a profile at the same path or signing out while the keyring
// is locked must not resurrect an older account.
bool remembered() {
    struct stat st{};
    return lstat(state.marker.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 0;
}

bool remember() {
    if (remembered()) return true;
    int fd = ::open(state.marker.c_str(), O_CREAT | O_WRONLY | O_EXCL | O_CLOEXEC, 0600);
    return fd >= 0 && ::close(fd) == 0;
}

std::string fingerprint(const std::string& value) {
    g_autofree char* digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, value.data(), value.size());
    return digest;
}

void forget_locked() {
    if (!state.profile.empty()) {
        if (unlink(state.marker.c_str()) && errno != ENOENT)
            std::fputs("stain: could not clear the sign-in marker.\n", stderr);
        state.erase = true;
        state.wake.notify_one();
    }
    // A switch notification can precede replacement of the engine's jar.
    // Keep only a digest to recognize that stale value during this run.
    if (state.last) state.previous = fingerprint(state.last->cookie.value);
    state.current = {};
    ++state.generation;
    state.last.reset();
    state.startup.reset();
    state.pending.reset();
    state.retry_save = false;
    state.publish_id = false;
    state.dirty = false;
}

// Serialize replacement and deletion. An older save finishing after a
// logout cannot re-enable its marker. Never block rendering on D-Bus.
void write_pending() {
    std::unique_lock lock(state.mutex);
    for (;;) {
        state.wake.wait(lock, [] { return state.stopping || state.erase || state.pending; });
        if (std::exchange(state.erase, false)) {
            lock.unlock();
            if (!keyring::erase(state.profile))
                std::fputs("stain: could not delete the saved sign-in from the desktop keyring.\n", stderr);
            lock.lock();
        } else if (state.pending) {
            auto record = std::move(*state.pending);
            state.pending.reset();
            auto generation = state.generation;
            lock.unlock();
            auto value = encode(record);
            bool saved = keyring::save(state.profile, value);
            explicit_bzero(value.data(), value.size());
            lock.lock();
            if (generation == state.generation && (!saved || !remember())) {
                warning();
                // An account switch can arrive before the engine replaces
                // its cookie. Keep the last observation for forget_locked(),
                // even if the keyring was locked when we tried to save it.
                if (!state.pending && state.last == record) state.retry_save = true;
            }
        } else return;
    }
}

bool failed(JNIEnv* env) {
    if (!env->ExceptionCheck()) return false;
    env->ExceptionClear();
    std::fputs("stain: client session operation failed.\n", stderr);
    return true;
}

std::optional<Cookie> read_cookie(JNIEnv* env) {
    auto jar = engine.get(env, engine.settings, engine.site);
    std::optional<Cookie> result;
    if (!failed(env) && jar && env->GetStringUTFLength(jar) <= 128 * 1024) {
        if (auto text = env->GetStringUTFChars(jar, nullptr)) {
            result = parse_cookie(text);
            env->ReleaseStringUTFChars(jar, text);
        }
    }
    if (jar) stain_release_string(jar);
    return result;
}

bool set_user(JNIEnv* env, jlong id) {
    auto text = env->NewStringUTF(std::to_string(id).c_str());
    engine.set_id(env, engine.settings, text);
    stain_release_string(text);
    return !failed(env);
}
} // namespace

void open(const std::filesystem::path& profile, void* handle) {
    auto symbol = [handle](auto& fn, const char* name) {
        auto path = std::string("Java_com_roblox_engine_jni_NativeSettingsInterface_") + name;
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(stain_symbol(handle, path.c_str()));
    };
    symbol(engine.get, "nativeGetCookiesForDomain");
    symbol(engine.set, "nativeSetMultipleCookies");
    symbol(engine.set_id, "nativeSetUserId");
    if (!engine.get || !engine.set || !engine.set_id) {
        std::fputs("stain: this client lacks the session interface. Sign-in will not be saved.\n", stderr);
        return;
    }
    engine.settings = stain_env()->FindClass("com/roblox/engine/jni/NativeSettingsInterface");
    engine.site = stain_env()->NewStringUTF(domain);
    const auto root = std::filesystem::canonical(profile);
    state.profile = fingerprint(root.native());
    state.marker = root / ".remember-sign-in";
    if (remembered()) {
        std::string value;
        auto result = keyring::load(state.profile, value);
        if (result == keyring::Result::unavailable)
            std::fputs("stain: cannot restore sign-in. Check that the desktop keyring is unlocked.\n", stderr);
        if (result == keyring::Result::ok) {
            state.startup = decode(value);
            explicit_bzero(value.data(), value.size());
            if (!state.startup) forget_locked();
        }
    }
    state.writer = std::thread(write_pending);
}

void restore(JNIEnv* env) {
    std::unique_lock lock(state.mutex);
    auto record = std::exchange(state.startup, {});
    if (!record) return;
    auto generation = state.generation;
    lock.unlock();

    auto header = std::string(cookie_name) + "=" + record->cookie.value;
    auto text = env->NewStringUTF(header.c_str());
    explicit_bzero(header.data(), header.size());
    engine.set(env, engine.settings, engine.site, text);
    stain_release_string(text);
    auto returned = failed(env) ? std::nullopt : read_cookie(env);
    if (!returned || returned->value != record->cookie.value || !set_user(env, record->user.id)) {
        std::fputs("stain: the client could not restore the saved sign-in.\n", stderr);
        return;
    }
    lock.lock();
    if (generation != state.generation) return;
    state.current = record->user;
    state.last = std::move(record);
    state.next = Clock::now() + 30s;
}

User user() {
    std::lock_guard lock(state.mutex);
    return state.current;
}

std::string web_session(jlong& account) {
    std::lock_guard lock(state.mutex);
    account = state.current.id;
    if (!account || !state.last || state.last->user.id != account) return {};
    const auto& cookie = state.last->cookie;
    if (cookie.expires && cookie.expires <= std::time(nullptr)) return {};
    return cookie.value;
}

void login(std::string_view data, bool switching) {
    auto account = parse_user(data);
    std::lock_guard lock(state.mutex);
    // An implicit switch can arrive without a preceding logout. After a
    // fresh sign-in we cannot associate an old selection with this account.
    const bool different = account && account->id != state.current.id;
    if (switching || different) rejoin::clear();
    if ((switching && !account) || (different && (state.current.id || remembered())))
        forget_locked();
    if (account && *account != state.current) {
        state.startup.reset();
        if (account->id != state.current.id) ++state.generation;
        state.current = std::move(*account);
        state.publish_id = true;
    }
    state.dirty = true;
}

void logout() {
    std::lock_guard lock(state.mutex);
    rejoin::clear();
    forget_locked();
}

void changed() { state.dirty = true; }

void poll(JNIEnv* env, bool closing) {
    if (state.profile.empty()) return;
    auto now = Clock::now();
    // Most ticks have no notification. Only write the shared flag when
    // processing one or doing the scheduled refresh.
    if (!closing && now < state.next && !state.dirty.load(std::memory_order_relaxed)) return;
    state.dirty.exchange(false);
    state.next = now + 30s;
    std::unique_lock lock(state.mutex);
    if (!state.current.id) return;
    auto generation = state.generation;
    auto id = state.current.id;
    bool publish = std::exchange(state.publish_id, false);
    lock.unlock();
    if (publish) set_user(env, id);
    auto cookie = read_cookie(env);
    lock.lock();
    if (generation != state.generation) return;
    if (!cookie || (!state.previous.empty() && fingerprint(cookie->value) == state.previous)) {
        // Login may arrive just before the engine updates its jar. An
        // empty read is not a logout notification.
        state.next = now + 1s;
        return;
    }
    state.previous.clear();
    // The setter takes only name=value, so its readback can lose expiry.
    if (!cookie->expires && state.last && state.last->cookie.value == cookie->value)
        cookie->expires = state.last->cookie.expires;
    Record record{state.current, std::move(*cookie)};
    if (!state.retry_save && state.last == record) return;
    state.retry_save = false;
    state.last = record;
    state.pending = std::move(record);
    state.wake.notify_one();
}

void close() {
    if (!state.writer.joinable()) return;
    {
        std::lock_guard lock(state.mutex);
        state.stopping = true;
        state.wake.notify_one();
    }
    state.writer.join();
    std::lock_guard lock(state.mutex);
    state.profile.clear();
    state.marker.clear();
    state.stopping = false;
    forget_locked();
    state.previous.clear();
    stain_release_string(engine.site);
    engine = {};
}
} // namespace stain::session
