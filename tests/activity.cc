// Exercise the host's real JNI registration and activity looper without an APK.
#include "activity.h"
#include "audio_device.h"
#include "display.h"
#include "ime.h"
#include "input.h"
#include "java.h"
#include "jni_vm.h"
#include "join.h"
#include "loader.h"
#include "looper.h"
#include "rejoin.h"
#include "session.h"
#include "web_bus.h"
#include "webview.h"

#include <SDL3/SDL_events.h>
#undef NDEBUG
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#include <sys/eventfd.h>
#include <unistd.h>

namespace {
int mute_toggles;
Uint64 camera_now{};
std::string trace;
std::string observed;
std::string startup;
bool have_urls = true, have_base_dirs = true;
bool have_policy = true, have_platform = true, have_channel = true;
bool fail_platform = false;
int pixel_w = 1280, pixel_h = 720, snapshots = 0, updates = 0;
int java_w = pixel_w, java_h = pixel_h;
int input_events = 0;
bool ime_consumed;
bool refocus_on_commit;
void (*dispatch)(const SDL_Event&);
bool wrong_signature = true;
bool fail_params = false;
bool fail_focus, fail_retry, fail_terminate, fail_destroy;
bool fail_configuration, fail_resize, fail_content, fail_redraw;
void fail_next(JNIEnv* env, bool& flag) {
    if (std::exchange(flag, false))
        env->ThrowNew(env->FindClass("java/lang/IllegalStateException"), "callback failed");
}
int save_fd = -1;
bool display_focus = false;
bool have_rates = true;
bool have_preferences = true;
bool have_leave = true;
bool fail_message, fail_frame_setting;
int leave_messages, deferred_leave;
int frame_settings, camera_queries;
bool request_camera, camera_centered, fail_lock, hold_right;
bool have_mouse_wheel = true;
bool have_pan = true, can_pan;
float current_hz = 144.f;
std::vector<float> display_rates{59.94f, 60.f, 144.f};
std::string rate_trace;
jfloatArray last_rates;
jobject focused_activity;
jobject activity, local_metrics;
constexpr jlong token = 0x123456789LL;

constexpr std::string_view stages[] = {
    "PreCreated", "Created", "PostCreated", "PreStarted", "Started", "PostStarted",
    "PreResumed", "Resumed", "PostResumed", "PrePaused", "Paused", "PostPaused",
    "PreStopped", "Stopped", "PostStopped", "PreDestroyed", "Destroyed", "PostDestroyed"};
jobject observer;
template <size_t I> void observe(JNIEnv* env, jobject obj, jstring name) {
    assert(env == stain_env() && !env->ExceptionCheck());
    if (!observer) observer = obj;
    assert(obj == observer && obj != activity);
    assert(std::string_view(stain_class(obj)) ==
           "com/roblox/universalapp/activitylifecyclecallbacks/JNIActivityLifecycleCallbacks");
    auto chars = env->GetStringUTFChars(name, nullptr);
    assert(std::string_view(chars) == "com.roblox.client.startup.MainGameActivity");
    env->ReleaseStringUTFChars(name, chars);
    observed += stages[I];
    observed += ' ';
}

template <size_t... I> void* observer_symbol(std::string_view name, std::index_sequence<I...>) {
    static const auto callbacks = {&observe<I>...};
    for (size_t i = 0; i < std::size(stages); ++i)
        if (name == stages[i]) return reinterpret_cast<void*>(callbacks.begin()[i]);
    return nullptr;
}

template <char event, class... Args> void record(JNIEnv* env, jobject self, jlong code, Args...) {
    assert(env == stain_env() && self == activity && code == token);
    assert(!env->ExceptionCheck());
    trace += event;
    if constexpr (event == 'G') fail_next(env, fail_configuration);
    if constexpr (event == 'W') fail_next(env, fail_resize);
    if constexpr (event == 'B') fail_next(env, fail_content);
    if constexpr (event == 'D') fail_next(env, fail_redraw);
    if constexpr (event == 'T') fail_next(env, fail_terminate);
    if constexpr (event == 'X') fail_next(env, fail_destroy);
}

void pause_activity(JNIEnv* env, jobject self, jlong code) {
    record<'P'>(env, self, code);
    if (save_fd >= 0) assert(eventfd_write(save_fd, 1) == 0);
}

void focus(JNIEnv* env, jobject self, jlong code, jboolean focused) {
    assert(focused_activity == (focused ? self : nullptr));
    if (focused) assert(java_w == pixel_w && java_h == pixel_h);
    if (focused)
        record<'+'>(env, self, code);
    else
        record<'-'>(env, self, code);
    fail_next(env, fail_focus);
}

void resize(JNIEnv* env, jobject self, jlong code, jobject surface, jint format, jint w, jint h) {
    assert(surface == stain_java_surface() && format == 1);
    assert(w == pixel_w && h == pixel_h && w == java_w && h == java_h);
    local_metrics = stain_local_object("android/view/WindowMetrics");
    assert(env->GetObjectRefType(local_metrics) == JNILocalRefType);
    record<'W'>(env, self, code);
}

void content(JNIEnv* env, jobject self, jlong code, jint x, jint y, jint w, jint h) {
    assert(x == 0 && y == 0 && w == pixel_w && h == pixel_h);
    record<'B'>(env, self, code);
}

void check_string(JNIEnv* env, jstring value, std::string_view expected) {
    assert(value);
    auto chars = env->GetStringUTFChars(value, nullptr);
    assert(chars && expected == chars);
    env->ReleaseStringUTFChars(value, chars);
}

void check_settings(JNIEnv* env, jclass cls) {
    assert(env == stain_env());
    assert(cls && env->IsSameObject(cls, env->FindClass("com/roblox/engine/jni/NativeSettingsInterface")));
}
void set_urls(JNIEnv* env, jclass cls, jstring web, jstring api) {
    check_settings(env, cls);
    check_string(env, web, "https://www.roblox.com/");
    check_string(env, api, "https://api.roblox.com/");
    startup += "urls ";
}
void set_base_dirs(JNIEnv* env, jclass cls, jstring files, jstring cache) {
    check_settings(env, cls);
    check_string(env, files, "/profile/files");
    check_string(env, cache, "/profile/cache");
    startup += "base ";
}
void set_policy(JNIEnv* env, jclass cls, jstring value) {
    check_settings(env, cls);
    check_string(env, value, "content/guac/defaultConfigs/GuacDefaultPolicy-GlobalDist.json");
    startup += "policy ";
}
void set_preferences(JNIEnv* env, jclass cls, jstring value) {
    check_settings(env, cls);
    check_string(env, value, "/profile/files/appData/GlobalBasicSettings_13.xml");
    startup += "prefs ";
}
jint frame_rate_settings(JNIEnv* env, jclass cls, jstring doc, jstring overrides, jstring empty) {
    assert(cls == env->FindClass("com/roblox/engine/jni/NativeGLInterface"));
    check_string(env, doc, R"({"applicationSettings":{}})");
    check_string(env, overrides,
                 R"({"FFlagGameBasicSettingsFramerateCap5":"True","DFIntTaskSchedulerTargetFps":"0"})");
    check_string(env, empty, "");
    ++frame_settings;
    return std::exchange(fail_frame_setting, false) ? -1 : 0;
}
jboolean mouse_lock(JNIEnv* env, jclass cls) {
    assert(cls == env->FindClass("com/roblox/engine/jni/NativeInputInterface"));
    assert(focused_activity);
    ++camera_queries;
    if (std::exchange(fail_lock, false))
        env->ThrowNew(env->FindClass("java/lang/IllegalStateException"), "lock failed");
    return request_camera;
}
void set_version(JNIEnv* env, jclass cls, jstring value) {
    check_settings(env, cls);
    check_string(env, value, "2.749.1427");
    startup += "version ";
}
void set_platform(JNIEnv* env, jclass cls, jstring value) {
    check_settings(env, cls);
    check_string(env, value, "GoogleAndroidApp");
    startup += "platform ";
    if (fail_platform) env->ThrowNew(env->FindClass("java/lang/IllegalStateException"), "platform failed");
}
void set_channel(JNIEnv* env, jclass cls, jstring value) {
    check_settings(env, cls);
    check_string(env, value, "production");
    startup += "channel ";
}
void supported_rates(JNIEnv* env, jclass cls, jfloatArray rates) {
    assert(cls == env->FindClass("com/roblox/engine/jni/NativeGLInterface"));
    assert(env->GetObjectRefType(rates) == JNILocalRefType);
    assert(env->GetArrayLength(rates) == jsize(display_rates.size()) && !display_rates.empty());
    auto values = env->GetFloatArrayElements(rates, nullptr);
    assert(values && std::equal(display_rates.begin(), display_rates.end(), values));
    env->ReleaseFloatArrayElements(rates, values, JNI_ABORT);
    last_rates = rates;
    rate_trace += 'S';
}
void current_rate(JNIEnv* env, jclass cls, jfloat hz) {
    assert(cls == env->FindClass("com/roblox/engine/jni/NativeGLInterface"));
    assert(hz == current_hz && hz > 0);
    if (rate_trace.ends_with('S')) assert(env->GetObjectRefType(last_rates) == JNIInvalidRefType);
    rate_trace += 'C';
}
template <char kind> void set_path(JNIEnv* env, jclass cls, jstring path) {
    if constexpr (kind != 'A') check_settings(env, cls);
    if (kind == 'F') {
        check_string(env, path, "/profile/files");
        startup += "files ";
    } else if (kind == 'C') {
        check_string(env, path, "/profile/cache");
        startup += "cache ";
    } else if (kind == 'E') {
        check_string(env, path, "/profile/external/files");
        startup += "external ";
    } else {
        check_string(env, path, "/package/resources/content/");
        startup += "assets ";
    }
}

jlong initialize(JNIEnv* env, jobject self, jstring internal, jstring obb, jstring external, jobject assets,
                 jbyteArray saved, jobject config) {
    assert(ALooper_forThread() && internal && obb && external);
    check_string(env, internal, "/profile/files");
    check_string(env, obb, "/profile/external/obb");
    check_string(env, external, "/profile/external/files");
    std::string expected = have_urls ? "urls " : "";
    expected += "files cache external ";
    if (have_base_dirs) expected += "base ";
    if (have_preferences) expected += "prefs ";
    if (have_policy) expected += "policy ";
    if (std::getenv("STAIN_VERSION_NAME")) expected += "version ";
    if (have_platform) expected += "platform ";
    if (have_channel) expected += "channel ";
    assert(startup == expected + "assets ");
    assert(rate_trace == (have_rates && current_hz ? "SC" : ""));
    assert(!saved && config == stain_java_configuration() && assets == stain_java_assets());
    activity = self;
    auto cls = env->FindClass("com/google/androidgamesdk/GameActivity");
    auto add = [&](const char* name, const char* signature, auto fn) {
        JNINativeMethod entry{const_cast<char*>(name), const_cast<char*>(signature),
                              reinterpret_cast<void*>(fn)};
        assert(env->RegisterNatives(cls, &entry, 1) == JNI_OK);
    };
    add("terminateNativeCode", "(J)V", record<'T'>);
    add("onStartNative", "(J)V", record<'S'>);
    add("onResumeNative", "(J)V", record<'R'>);
    add("onPauseNative", "(J)V", pause_activity);
    add("onStopNative", "(J)V", record<'E'>);
    add("onConfigurationChangedNative", "(JLandroid/content/res/Configuration;)V", record<'G', jobject>);
    add("onWindowFocusChangedNative", "(JZ)V", focus);
    add("onSurfaceCreatedNative", "(JLandroid/view/Surface;)V", record<'C', jobject>);
    add("onSurfaceChangedNative", "(JLandroid/view/Surface;III)V", resize);
    add("onContentRectChangedNative", "(JIIII)V", content);
    add("onSurfaceRedrawNeededNative", "(JLandroid/view/Surface;)V", record<'D', jobject>);
    add("onSurfaceDestroyedNative", wrong_signature ? "(I)V" : "(J)V", record<'X'>);
    trace += 'I';
    return token;
}

template <class T> void configure(JNIEnv*, jclass cls, T argument) {
    assert(cls && argument);
}

void retry(JNIEnv* env, jclass) {
    trace += 'F';
    fail_next(env, fail_retry);
}
void messages(JNIEnv* env, jclass) {
    trace += 'M';
    if (std::exchange(fail_message, false))
        env->ThrowNew(env->FindClass("java/lang/IllegalStateException"), "message failed");
    if (leave_messages > 0 && --leave_messages == 0)
        stain::join::state.store({StainFrameState::Phase::Left});
}
void leave_game(JNIEnv* env, jclass cls) {
    assert(cls == env->FindClass("com/roblox/engine/jni/NativeGLInterface"));
    trace += 'L';
    leave_messages = std::exchange(deferred_leave, 0);
    if (!leave_messages) stain::join::state.store({StainFrameState::Phase::Left});
}
void init_params(JNIEnv* env, jclass, jobject params) {
    assert(std::string_view(stain_class(params)) == "com/roblox/engine/jni/autovalue/InitParams");
    trace += 'A';
    if (fail_params) env->ThrowNew(env->FindClass("java/lang/IllegalStateException"), "setup failed");
}
void sync_text(JNIEnv* env, jclass, jstring s, jint position) {
    assert(env->GetStringLength(s) == 3 && position == 3);
    trace += 'U';
}
void commit(JNIEnv* env, jclass, jlong id, jstring text, jboolean submit, jint position) {
    assert(id == 0 && submit && position == 3);
    check_string(env, text, "abc");
    trace += 'K';
    if (refocus_on_commit) stain_ime_focus(env, 1, nullptr);
}

template <class... Args> void unexpected_input(JNIEnv*, jclass, Args...) {
    assert(false);
}

void test_editor() {
    auto* env = stain_env();
    static jint count, position;
    auto edit = [](JNIEnv* env, jclass, jlong id, jstring s, jboolean submit, jint pos) {
        assert(id == 0 && !submit);
        count = env->GetStringLength(s);
        position = pos;
    };
    SDL_Event e{};
    auto send = [&] { return stain_ime_event(e, env, nullptr, edit); };
    e.type = SDL_EVENT_TEXT_INPUT;
    e.text.text = "A\U0001F311B";
    assert(!send());
    stain_ime_focus(env, 0, nullptr);
    assert(send() && count == 4 && position == 4);
    e = {};
    e.type = SDL_EVENT_KEY_DOWN;
    e.key.scancode = SDL_SCANCODE_LEFT;
    assert(send() && count == 4 && position == 3);
    e.key.scancode = SDL_SCANCODE_BACKSPACE;
    assert(send() && count == 2 && position == 1);
    e.key.scancode = SDL_SCANCODE_DELETE;
    assert(send() && count == 1 && position == 1);
    e.key.scancode = SDL_SCANCODE_A;
    e.key.mod = SDL_KMOD_CTRL;
    assert(send());
    e = {};
    e.type = SDL_EVENT_TEXT_INPUT;
    e.text.text = "xy";
    assert(send() && count == 2 && position == 2);
    stain_ime_blur();
    assert(!send());
}

void test_mute_shortcut() {
    auto send = [](bool down, SDL_Keymod mods, bool repeat = false) {
        SDL_Event e{};
        e.key.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        e.key.down = down;
        e.key.scancode = SDL_SCANCODE_M;
        e.key.mod = mods;
        e.key.repeat = repeat;
        dispatch(e);
    };
    constexpr auto chord = SDL_KMOD_LCTRL | SDL_KMOD_RSHIFT;
    auto before = input_events;
    send(true, chord);
    send(true, chord, true);
    send(true, chord);
    send(false, 0);
    assert(mute_toggles == 1 && input_events == before);
    send(true, chord | SDL_KMOD_LALT);
    send(false, 0);
    send(true, 0);
    send(false, 0);
    assert(mute_toggles == 1 && input_events == before + 4);
    stain_ime_focus(stain_env(), 0, nullptr);
    send(true, chord);
    send(false, 0);
    assert(mute_toggles == 1 && input_events == before + 6);
    stain_ime_blur();
    send(true, chord);
    send(false, chord);
    assert(mute_toggles == 2 && input_events == before + 6);
}

void test_keyboard_handoff() {
    auto key = [](SDL_Scancode scancode, bool down, bool consumed) {
        SDL_Event e{};
        e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        e.key.scancode = scancode;
        e.key.down = down;
        int before = input_events;
        dispatch(e);
        assert(input_events == before + 1 && ime_consumed == consumed);
    };
    auto type = [] {
        SDL_Event e{};
        e.type = SDL_EVENT_TEXT_INPUT;
        e.text.text = "abc";
        dispatch(e);
        assert(ime_consumed);
    };

    // Even keys released during chat must reach the input adapter. It
    // remembers which keys were pressed before the editor took focus.
    key(SDL_SCANCODE_W, true, false);
    stain_ime_focus(stain_env(), 0, nullptr);
    key(SDL_SCANCODE_A, true, true);
    type();
    key(SDL_SCANCODE_W, false, true);
    key(SDL_SCANCODE_A, false, true);
    key(SDL_SCANCODE_RETURN, true, true);
    // Gameplay resumes in the same batch, before an asynchronous hide.
    assert(trace == "UK" && !stain_ime_active());
    key(SDL_SCANCODE_RETURN, false, false);
    // All four movement keys can arrive in the same SDL batch.
    for (auto code : {SDL_SCANCODE_W, SDL_SCANCODE_A, SDL_SCANCODE_S, SDL_SCANCODE_D})
        key(code, true, false);
    for (auto code : {SDL_SCANCODE_A, SDL_SCANCODE_W, SDL_SCANCODE_D, SDL_SCANCODE_S})
        key(code, false, false);

    // Submitting the first field may synchronously focus another field.
    stain_ime_focus(stain_env(), 0, nullptr);
    type();
    refocus_on_commit = true;
    key(SDL_SCANCODE_KP_ENTER, true, true);
    refocus_on_commit = false;
    key(SDL_SCANCODE_KP_ENTER, false, true);
    type();
    assert(trace == "UKUKU");
    stain_ime_blur();
    trace.clear();
}

int start() {
    startup.clear();
    rate_trace.clear();
    last_rates = nullptr;
    return stain_activity_start(&trace, "/package/base.apk", "/profile/files", "/package", 1280, 720,
                                &dispatch);
}

// Exercise the real activity, persisted selection, and JNI publisher together.
// The fake engine does not open a browser or load a client package.
stain::session::User test_user;
void (*on_account_check)();
int rejoin_messages;
constexpr char target[] = "placeId=42&gameInstanceId=12345678-1234-4321-8123-123456789abc";

jstring web_key(JNIEnv* env, jclass) { return env->NewStringUTF("test"); }
jstring web_id(JNIEnv* env, jclass, jstring, jstring) { return env->NewStringUTF("test.id"); }
jobject web_subscribe(JNIEnv*, jclass, jstring, jobject callback, jboolean) { return callback; }
void web_publish(JNIEnv* env, jclass, jstring id, jstring payload) {
    assert(env == stain_env() && trace.ends_with('M'));
    check_string(env, id, "Linking.detectURL");
    check_string(env, payload, std::string(R"({"url":"roblox://experiences/start?)") + target + R"("})");
    ++rejoin_messages;
}

void test_rejoin() {
    using Phase = StainFrameState::Phase;
    namespace rejoin = stain::rejoin;
    char scratch[] = "activity-rejoin-XXXXXX";
    assert(mkdtemp(scratch));
    rejoin::configure(scratch);
    rejoin::requested(target);
    rejoin::published(true);
    rejoin::started(1);
    rejoin::loaded(1, 42);
    rejoin::configure(scratch);
    assert(rejoin::last() == target);

    observer = nullptr;
    stain::join::state.store({});
    stain::web::enable();
    assert(start() == 0);
    stain_activity_rejoin();
    stain_activity_engine_ready();
    stain_activity_tick();
    assert(!rejoin_messages);
    dispatch(SDL_Event{.type = SDL_EVENT_WINDOW_MINIMIZED});
    test_user.id = 7;
    stain::join::state.store({Phase::Menu});
    stain_activity_tick();
    assert(!rejoin_messages);
    dispatch(SDL_Event{.type = SDL_EVENT_WINDOW_RESTORED});
    dispatch(SDL_Event{.type = SDL_EVENT_WINDOW_FOCUS_GAINED});
    stain_activity_tick();
    stain_activity_tick();
    assert(rejoin_messages == 1);

    // A manual selection or a newer join supersedes the queued request,
    // even if the entire attempt starts and finishes between ticks.
    stain_activity_rejoin();
    stain::web::dismiss();
    stain_activity_tick();
    stain_activity_tick();
    assert(rejoin_messages == 1);
    unsigned attempt = 0;
    for (auto next : {Phase::Joining, Phase::Game, Phase::Failed, Phase::Left}) {
        stain_activity_rejoin();
        stain::join::state.store({next, 0, ++attempt});
        stain_activity_tick();
        stain::join::state.store({Phase::Left, 0, attempt});
        stain_activity_tick();
        assert(rejoin_messages == 1);
    }

    // A new explicit shortcut from Left is valid and sends just once.
    SDL_Event key{.type = SDL_EVENT_KEY_DOWN};
    key.key.scancode = SDL_SCANCODE_J;
    key.key.mod = SDL_KMOD_CTRL | SDL_KMOD_SHIFT;
    dispatch(key);
    stain_activity_tick();
    key.type = SDL_EVENT_KEY_UP;
    dispatch(key);
    stain_activity_tick();
    assert(rejoin_messages == 2);

    // A worker can supersede the request during account and record lookup.
    auto other_join = +[] {
        stain::join::state.store({Phase::Joining, 0, stain_frame_state().attempt + 1});
    };
    for (auto event : {stain::web::dismiss, other_join}) {
        on_account_check = event;
        stain_activity_rejoin();
        stain_activity_tick();
        stain::join::state.store({Phase::Left, 0, stain_frame_state().attempt});
        stain_activity_tick();
        assert(!on_account_check && rejoin_messages == 2);
    }

    test_user.id = 0;
    stain_activity_rejoin();
    stain_activity_tick();
    test_user.id = 7;
    stain_activity_tick();
    assert(rejoin_messages == 2);
    stain_activity_rejoin();
    rejoin::clear();
    stain_activity_tick();
    assert(rejoin_messages == 2 && !stain_env()->ExceptionCheck());

    stain::web::stop();
    stain_activity_stop();
    stain::join::state.store({});
    test_user = {};
    assert(rmdir(scratch) == 0);
}

void test_refresh_rates() {
    auto send = [](SDL_EventType type) { dispatch(SDL_Event{.type = type}); };
    rate_trace.clear();
    current_hz = 60.f;
    send(SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED);
    send(SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED);
    assert(rate_trace.empty());
    stain_activity_tick();
    assert(rate_trace == "C");
    current_hz = 0;
    display_rates.clear();
    send(SDL_EVENT_DISPLAY_REMOVED);
    stain_activity_tick();
    assert(rate_trace == "C");
    current_hz = 165.f;
    display_rates = {60.f, 165.f};
    send(SDL_EVENT_DISPLAY_ADDED);
    send(SDL_EVENT_WINDOW_DISPLAY_CHANGED);
    stain_activity_tick();
    assert(rate_trace == "CSC");
    send(SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED);
    stain_activity_tick();
    assert(rate_trace == "CSC");
    trace.clear();

    // A native that retains either a global or the underlying storage
    // across the callback must still see the original float[] contents.
    auto env = stain_env();
    auto rates = stain_local_float_array(1);
    env->SetFloatArrayRegion(rates, 0, 1, &current_hz);
    auto global = env->NewGlobalRef(rates);
    auto data = env->GetFloatArrayElements(rates, nullptr);
    env->DeleteLocalRef(rates);
    assert(env->GetObjectRefType(global) == JNIGlobalRefType);
    env->DeleteGlobalRef(global);
    assert(data && *data == current_hz);
    env->ReleaseFloatArrayElements(rates, data, JNI_ABORT);
    assert(env->GetObjectRefType(rates) == JNIInvalidRefType);
}

void check_resize_before_poll(void (*pump)()) {
    // pollOnce may draw immediately in a choreographer callback. Queue a
    // ready descriptor to exercise the same ordering without relying on timing.
    bool polled = false;
    int fd = eventfd(1, EFD_CLOEXEC);
    assert(fd >= 0);
    auto frame = [](int, int, void* data) {
        assert(trace == "GWBD" && java_w == pixel_w && java_h == pixel_h);
        assert(!stain_env()->ExceptionCheck());
        *static_cast<bool*>(data) = true;
        return 0;
    };
    assert(ALooper_addFd(ALooper_forThread(), fd, 0, ALOOPER_EVENT_INPUT, frame, &polled) == 1);
    pump();
    assert(polled);
    close(fd);
}

void test_surface_transitions() {
    auto send = [](SDL_EventType type) { dispatch(SDL_Event{.type = type}); };
    auto change_size = [](int w, int h) {
        SDL_Event e{};
        e.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
        e.window.data1 = pixel_w = w;
        e.window.data2 = pixel_h = h;
        dispatch(e);
    };
    // SDL can clear MINIMIZED without a RESTORED event.
    for (auto type : {SDL_EVENT_WINDOW_MAXIMIZED, SDL_EVENT_WINDOW_SHOWN}) {
        bool hide = type == SDL_EVENT_WINDOW_SHOWN;
        if (hide) {
            // A hidden window can change state before it is visible again.
            send(SDL_EVENT_WINDOW_HIDDEN);
            send(SDL_EVENT_WINDOW_HIDDEN);
            assert(trace == "-PE");
            send(SDL_EVENT_WINDOW_MAXIMIZED);
        }
        send(SDL_EVENT_WINDOW_MINIMIZED);
        // Focus can race an unmap. Ignore the stale gain until the window
        // resumes, then sample the keyboard owner even without another gain.
        send(SDL_EVENT_WINDOW_FOCUS_GAINED);
        assert(!focused_activity);
        change_size(637, 496);
        int count = input_events;
        for (auto event : {SDL_EVENT_MOUSE_MOTION, SDL_EVENT_MOUSE_BUTTON_DOWN, SDL_EVENT_KEY_DOWN,
                           SDL_EVENT_TEXT_INPUT, SDL_EVENT_FINGER_DOWN})
            send(event);
        assert(input_events == count);
        stain_activity_tick();
        assert(trace == (hide ? "-PEM" : "-PM"));
        assert(java_w == pixel_w && java_h == pixel_h);
        // A remap can retain focus without a new SDL focus event. Otherwise
        // keyboard input must wait until focus actually returns.
        display_focus = hide;
        send(type);
        send(type);
        assert(focused_activity == (hide ? activity : nullptr));
        send(SDL_EVENT_KEY_DOWN);
        assert(input_events == count + int(hide));
        count = input_events;
        if (!hide) send(SDL_EVENT_WINDOW_FOCUS_GAINED);
        stain_activity_tick();
        assert(trace == (hide ? "-PEMSR+GWBDM" : "-PMR+GWBDM"));
        assert(observed == (hide ? "PrePaused Paused PostPaused PreStopped Stopped PostStopped "
                                    "PreStarted Started PostStarted PreResumed Resumed PostResumed "
                                  : "PrePaused Paused PostPaused PreResumed Resumed PostResumed "));
        trace.clear();
        observed.clear();

        // The pointer is already in the new pixel space when it reaches the activity.
        auto before = snapshots;
        change_size(1100, 716);
        send(SDL_EVENT_WINDOW_EXPOSED);
        send(type == SDL_EVENT_WINDOW_MAXIMIZED ? SDL_EVENT_MOUSE_MOTION : SDL_EVENT_FINGER_DOWN);
        assert(trace == "GWBD" && input_events == count + 1);
        auto published = updates;
        for (int i = 0; i < 64; ++i) send(SDL_EVENT_MOUSE_MOTION);
        stain_activity_tick();
        assert(trace == "GWBDM" && snapshots == before + 1 && updates == published);
        trace.clear();
    }
    for (auto mode : {SDL_EVENT_WINDOW_ENTER_FULLSCREEN, SDL_EVENT_WINDOW_LEAVE_FULLSCREEN}) {
        send(mode);
        stain_activity_tick();
        assert(trace == "DM");
        trace.clear();
        change_size(mode == SDL_EVENT_WINDOW_ENTER_FULLSCREEN ? 1280 : 1100, 716);
        send(mode);
        stain_activity_tick();
        assert(trace == "GWBDM");
        trace.clear();
    }
    // A logical shrink can keep the render extent. Pointer input
    // between expose events must not split their single pending redraw.
    change_size(pixel_w, pixel_h);
    send(SDL_EVENT_WINDOW_EXPOSED);
    send(SDL_EVENT_MOUSE_MOTION);
    assert(trace.empty());
    send(SDL_EVENT_WINDOW_EXPOSED);
    stain_activity_tick();
    assert(trace == "DM");
    trace.clear();
    // The backend may publish a short intermediate size and then the original
    // dimensions before a native message pump. Reconfirm the final bounds once.
    change_size(637, 496);
    assert(java_w == 637 && java_h == 496 && trace.empty());
    change_size(1100, 716);
    assert(java_w == 1100 && java_h == 716 && trace.empty());
    check_resize_before_poll(stain_activity_poll);
    assert(trace == "GWBD");
    stain_activity_tick();
    assert(trace == "GWBDM");
    trace.clear();
    // A key or audio event can also precede the first frame at a new size.
    for (auto type : {SDL_EVENT_KEY_DOWN, SDL_EVENT_AUDIO_DEVICE_ADDED}) {
        change_size(type == SDL_EVENT_KEY_DOWN ? 637 : 1100, 716);
        send(type);
        assert(trace == "GWBD");
        trace.clear();
    }
    // A temporarily empty drawable must neither reach Java nor lose the last refresh.
    send(SDL_EVENT_WINDOW_RESTORED);
    pixel_w = 0;
    stain_activity_tick();
    assert(trace == "M" && java_w == 1100);
    pixel_w = 1100;
    stain_activity_tick();
    assert(trace == "MGWBDM");
    trace.clear();
}
} // namespace

namespace stain::session {
void restore(JNIEnv*) {}
void poll(JNIEnv*, bool) {}
User user() {
    if (auto event = std::exchange(on_account_check, nullptr)) std::thread(event).join();
    return test_user;
}
std::string web_session(jlong&) { std::abort(); }
} // namespace stain::session

jvalue stain_call(JNIEnv*, jobject, const char*, const char*, const char*, const jvalue*) {
    return {};
}
jobject stain_java_assets() {
    static auto o = stain_object("android/content/res/AssetManager");
    return o;
}
jobject stain_java_configuration() {
    static auto o = stain_object("android/content/res/Configuration");
    return o;
}
jobject stain_java_surface() {
    static auto o = stain_object("android/view/Surface");
    return o;
}

void stain_on_event(void (*handler)(const SDL_Event&)) {
    dispatch = handler;
}
void stain_java_focus(jobject self) { focused_activity = self; }
bool stain_display_focused() { return display_focus; }
float stain_display_refresh_rate() { return current_hz; }
std::vector<float> stain_display_refresh_rates() { return display_rates; }
void stain_input_camera(bool center, const StainDirectInput* direct) {
    assert(direct);
    can_pan = direct->pan != nullptr;
    if (!hold_right) camera_centered = center;
}
void stain_display_client_ready(bool ready) {
    assert(dispatch);
    trace += ready ? '>' : '<';
}
void stain_display_pixels(int* w, int* h) {
    ++snapshots;
    *w = pixel_w;
    *h = pixel_h;
}
void stain_display_logical_size(int* w, int* h) {
    *w = pixel_w;
    *h = pixel_h;
}
void stain_java_resize(int w, int h) {
    ++updates;
    java_w = w;
    java_h = h;
}
void stain_direct_input(const SDL_Event& e, jobject self, jlong code, const StainDirectInput* direct, bool consumed) {
    assert(self == activity && code == token);
    ime_consumed = consumed;
    if (e.type == SDL_EVENT_KEYBOARD_REMOVED) assert(e.kdevice.which == 17 && direct && !consumed);
    if (e.type == SDL_EVENT_WINDOW_DESTROYED) trace += 'Q';
    if (e.type > SDL_EVENT_WINDOW_LAST) ++input_events;
    if (e.type == SDL_EVENT_MOUSE_MOTION || e.type == SDL_EVENT_FINGER_DOWN ||
        e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_AUDIO_DEVICE_ADDED)
        assert(java_w == pixel_w && java_h == pixel_h);
}

void* stain_symbol(void*, const char* symbol) {
    std::string_view s(symbol);
    if (s.starts_with("Java_com_roblox_protocols_webview_WebViewProtocol_get"))
        return reinterpret_cast<void*>(web_key);
    if (s.ends_with("_MessageBus_getMessageId")) return reinterpret_cast<void*>(web_id);
    if (s.ends_with("_MessageBus_doSubscribeRaw")) return reinterpret_cast<void*>(web_subscribe);
    if (s.ends_with("_MessageBus_publishRaw")) return reinterpret_cast<void*>(web_publish);
    if (s == "Java_com_roblox_engine_jni_NativeGLInterface_nativeAppBridgeV2LeaveGame")
        return have_leave ? reinterpret_cast<void*>(leave_game) : nullptr;
    if (s.ends_with("_nativeInitClientSettings")) return reinterpret_cast<void*>(frame_rate_settings);
    if (s.ends_with("_nativeGetMainWindowIsMouseLockedCenter")) return reinterpret_cast<void*>(mouse_lock);
    if (s.ends_with("_nativePassSupportedRefreshRates"))
        return have_rates ? reinterpret_cast<void*>(supported_rates) : nullptr;
    if (s.ends_with("_nativePassCurrentDisplayRefreshRate"))
        return have_rates ? reinterpret_cast<void*>(current_rate) : nullptr;
    constexpr std::string_view prefix =
        "Java_com_roblox_universalapp_activitylifecyclecallbacks_JNIActivityLifecycleCallbacks_nativeOn";
    if (s.starts_with(prefix))
        return observer_symbol(s.substr(prefix.size()), std::make_index_sequence<std::size(stages)>{});
    if (s == "Java_com_google_androidgamesdk_GameActivity_initializeNativeCode")
        return reinterpret_cast<void*>(initialize);
    if (s.ends_with("_nativePassText")) return reinterpret_cast<void*>(commit);
    if (s.ends_with("_syncTextboxTextAndCursorPosition2")) return reinterpret_cast<void*>(sync_text);
    if (s.ends_with("_nativePassKeyEvent"))
        return reinterpret_cast<void*>(unexpected_input<jboolean, jint, jint, jboolean>);
    if (s.ends_with("_nativePassMouseMove"))
        return reinterpret_cast<void*>(unexpected_input<jfloat, jfloat, jfloat, jfloat>);
    if (s.ends_with("_nativePassMouseButton"))
        return reinterpret_cast<void*>(unexpected_input<jfloat, jfloat, jboolean, jint>);
    if (s == "Java_com_roblox_engine_jni_NativeInputInterface_nativePassMousePan" && have_pan)
        return reinterpret_cast<void*>(unexpected_input<jfloat, jfloat, jfloat, jfloat>);
    if (s.ends_with("_nativePassMouseWheel") && have_mouse_wheel)
        return reinterpret_cast<void*>(unexpected_input<jfloat, jfloat, jfloat>);
    if (s == "Java_com_roblox_client_startup_MainGameActivity_nativeRetryInit")
        return reinterpret_cast<void*>(retry);
    if (s == "Java_com_roblox_engine_jni_NativeGLInterface_nativeCallMessagesFromMainThread")
        return reinterpret_cast<void*>(messages);
    if (s == "Java_com_roblox_client_startup_MainGameActivity_nativeAppBridgeSetInitParams")
        return reinterpret_cast<void*>(init_params);
    constexpr std::string_view settings = "Java_com_roblox_engine_jni_NativeSettingsInterface_";
    if (s.starts_with(settings)) {
        auto method = s.substr(settings.size());
        if (method == "nativeSetBaseUrl") return have_urls ? reinterpret_cast<void*>(set_urls) : nullptr;
        if (method == "nativeSetBaseDataDirectories")
            return have_base_dirs ? reinterpret_cast<void*>(set_base_dirs) : nullptr;
        if (method == "nativeSetDefaultAppPolicyFile")
            return have_policy ? reinterpret_cast<void*>(set_policy) : nullptr;
        if (method == "nativeSetPreferencesFile")
            return have_preferences ? reinterpret_cast<void*>(set_preferences) : nullptr;
        if (method == "nativeSetRobloxVersion") return reinterpret_cast<void*>(set_version);
        if (method == "nativeOverrideChannelPlatformName")
            return have_platform ? reinterpret_cast<void*>(set_platform) : nullptr;
        if (method == "nativeSetRobloxChannel")
            return have_channel ? reinterpret_cast<void*>(set_channel) : nullptr;
        if (method == "nativeSetFilesDirectory") return reinterpret_cast<void*>(set_path<'F'>);
        if (method == "nativeSetCacheDirectory") return reinterpret_cast<void*>(set_path<'C'>);
        if (method == "nativeSetExternalDirectory") return reinterpret_cast<void*>(set_path<'E'>);
    }
    if (s.ends_with("_nativeSetAssetPath")) return reinterpret_cast<void*>(set_path<'A'>);
    if (s.ends_with("_initNative") || s.ends_with("_nativeSetDeviceInfo"))
        return reinterpret_cast<void*>(configure<jobject>);
    return nullptr;
}

std::uint64_t stain_display_tick_start() { return camera_now; }
bool stain::audio::toggle_mute() { return (++mute_toggles & 1) != 0; }

int main() {
    assert(unsetenv("STAIN_ARROW_KEYS") == 0);
    test_editor();
    assert(setenv("STAIN_VERSION_NAME", "2.749.1427", 1) == 0);
    fail_platform = true;
    assert(start() != 0 && !dispatch && trace.empty() && !stain_env()->ExceptionCheck());
    assert(startup == "urls files cache external base prefs policy version platform ");
    fail_platform = false;
    // A failed startup must not dispatch work into a partial activity.
    auto save = [](int, int, void*) {
        assert(!dispatch && !focused_activity);
        trace += 'V';
        return 0;
    };
    int queued = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    assert(queued >= 0 && ALooper_addFd(ALooper_prepare(0), queued, 0, ALOOPER_EVENT_INPUT, save, nullptr) == 1);
    // Even if startup could not bind every callback, a throwing terminate
    // must not leave an exception for a subsequent activity.
    fail_terminate = true;
    assert(start() != 0 && !dispatch && trace == "IT");
    assert(!stain_env()->ExceptionCheck());
    assert(ALooper_removeFd(ALooper_forThread(), queued) == 1);
    close(queued);
    assert(observed.empty());
    trace.clear();
    wrong_signature = false;
    // Initial surface failure still aborts setup and retires the JNI frame.
    fail_redraw = true;
    assert(start() != 0 && !dispatch && trace == "ISRCWBDQPXET");
    assert(!stain_env()->ExceptionCheck());
    assert(stain_env()->GetObjectRefType(local_metrics) == JNIInvalidRefType);
    trace.clear();
    observed.clear();
    observer = nullptr;
    assert(start() == 0 && dispatch && trace == "ISRCWBD+");
    assert(observed == "PreCreated Created PostCreated PreStarted Started PostStarted "
                       "PreResumed Resumed PostResumed ");
    observed.clear();
    assert(start() != 0);
    trace.clear();

    SDL_Event e{};
    e.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
    e.window.data1 = pixel_w = 637;
    e.window.data2 = pixel_h = 496;
    dispatch(e);
    dispatch(e);
    // No surface exception may escape into the next callback or early poll.
    fail_configuration = fail_resize = fail_content = fail_redraw = true;
    check_resize_before_poll(stain_activity_tick);
    assert(trace == "GWBD" && updates == 1 && snapshots == 1);
    assert(stain_env()->GetObjectRefType(local_metrics) == JNIInvalidRefType);
    dispatch(e);
    stain_activity_tick();
    assert(trace == "GWBD" && updates == 1 && snapshots == 1);
    for (auto type : {SDL_EVENT_WINDOW_MINIMIZED, SDL_EVENT_WINDOW_MINIMIZED, SDL_EVENT_WINDOW_RESTORED,
                      SDL_EVENT_WINDOW_FOCUS_GAINED}) {
        e.type = type;
        dispatch(e);
    }
    stain_activity_tick();
    assert(trace == "GWBD-PR+GWBD" && updates == 1 && snapshots == 2);
    assert(observed == "PrePaused Paused PostPaused PreResumed Resumed PostResumed ");
    observed.clear();
    trace.clear();

    std::thread(stain_activity_bootstrap).join();
    assert(!frame_settings);
    stain_activity_tick();
    assert(frame_settings == 1 && trace == "M" && !camera_queries);
    trace.clear();
    fail_retry = true;
    std::thread(stain_activity_flags_failed).join();
    assert(trace.empty());
    stain_activity_tick();
    stain_activity_flags_failed();
    stain_activity_tick();
    assert(trace == "F" && !stain_env()->ExceptionCheck());
    std::thread(stain_activity_flags_loaded).join();
    assert(trace == "F");
    stain_activity_tick();
    assert(trace == "FAD");
    assert(frame_settings == 1 && !camera_queries);
    request_camera = true;
    std::thread(stain_activity_engine_ready).join();
    assert(trace == "FAD");
    stain_activity_tick();
    assert(trace == "FAD>GWBDM");
    assert(camera_queries == 1 && camera_centered && can_pan);
    request_camera = false;
    stain_activity_engine_ready();
    stain_activity_tick();
    assert(trace == "FAD>GWBDMM");
    assert(camera_queries == 2 && !camera_centered);
    trace.clear();
    // A free menu pointer polls on the deadline and interaction edges.
    // Never delay a release, first join, game tick, or return from play.
    using Phase = StainFrameState::Phase;
    for (auto menu : {Phase::Menu, Phase::Left, Phase::Failed}) {
        stain::join::state.store({menu});
        const int before_camera = camera_queries;
        stain_activity_tick();
        camera_now += 3'999'999;
        stain_activity_tick();
        assert(camera_queries == before_camera + 1);
        ++camera_now;
        stain_activity_tick();
        assert(camera_queries == before_camera + 2);
        request_camera = true;
        dispatch(SDL_Event{.type = SDL_EVENT_MOUSE_BUTTON_DOWN});
        stain_activity_tick();
        assert(camera_queries == before_camera + 3 && camera_centered);
        request_camera = false;
        stain_activity_tick();
        assert(camera_queries == before_camera + 4 && !camera_centered);
        stain::join::state.store({Phase::Joining});
        stain_activity_tick();
        stain::join::state.store({Phase::Game});
        stain_activity_tick();
        stain_activity_tick();
        assert(camera_queries == before_camera + 7);
        assert(trace == "MMMMMMMM");
        trace.clear();
    }
    stain::join::state.store({});
    // A keyboard can disconnect mid-hold without a focus change or key up.
    auto before_removal = input_events;
    SDL_Event unplug{};
    unplug.type = SDL_EVENT_KEYBOARD_REMOVED;
    unplug.kdevice.which = 17;
    dispatch(unplug);
    assert(input_events == before_removal + 1);
    // A monitor change can affect the physical drawable without delivering
    // an extra pixel-size event, even after the engine has started.
    pixel_w = 1100;
    pixel_h = 716;
    auto before = snapshots;
    for (auto type : {SDL_EVENT_WINDOW_DISPLAY_CHANGED, SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED,
                      SDL_EVENT_WINDOW_MAXIMIZED, SDL_EVENT_WINDOW_EXPOSED}) {
        e.type = type;
        dispatch(e);
    }
    stain_activity_tick();
    assert(trace == "GWBDM" && updates == 2 && snapshots == before + 1);
    stain_activity_tick();
    assert(trace == "GWBDMM" && snapshots == before + 1);
    trace.clear();
    e.type = SDL_EVENT_WINDOW_FOCUS_LOST;
    fail_focus = true;
    dispatch(e);
    assert(!stain_env()->ExceptionCheck());
    auto count = input_events;
    dispatch(SDL_Event{.type = SDL_EVENT_KEY_DOWN});
    assert(input_events == count && observed.empty());
    e.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
    dispatch(e);
    dispatch(e);
    stain_activity_tick();
    assert(trace == "-+GWBDM" && updates == 2);
    trace.clear();
    test_surface_transitions();
    test_refresh_rates();
    test_mute_shortcut();
    test_keyboard_handoff();
    stain_ime_focus(stain_env(), 0, nullptr);
    e = {};
    e.type = SDL_EVENT_TEXT_INPUT;
    e.text.text = "abc";
    dispatch(e);
    assert(trace == "U");
    // Other readable sources can fill an ordinary poll batch before
    // onPause queues its last save. Each gets at most one turn on close.
    int busy[32];
    int close_calls = 0;
    auto stay_ready = [](int, int, void* data) {
        ++*static_cast<int*>(data);
        return 1;
    };
    for (int& fd : busy) {
        fd = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
        assert(fd >= 0);
        assert(ALooper_addFd(ALooper_forThread(), fd, 0, ALOOPER_EVENT_INPUT, stay_ready, &close_calls) == 1);
    }
    // Work made ready by onPause must run once before surface destruction.
    save_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    assert(save_fd >= 0 && ALooper_addFd(ALooper_forThread(), save_fd, 0, ALOOPER_EVENT_INPUT, save, nullptr) == 1);
    // Window close must save game preferences once, before pausing the app.
    stain::join::state.store({StainFrameState::Phase::Game});
    // A failed teardown callback must not contaminate the next one.
    fail_destroy = fail_terminate = true;
    stain_activity_stop();
    assert(!stain_env()->ExceptionCheck());
    stain_activity_stop();
    stain_activity_tick();
    assert(!dispatch && trace == "UML<Q-PVXET");
    assert(close_calls == 32);
    for (int fd : busy) {
        assert(ALooper_removeFd(ALooper_forThread(), fd) == 1);
        close(fd);
    }
    stain::join::state.store({StainFrameState::Phase::Left});
    assert(ALooper_removeFd(ALooper_forThread(), save_fd) == 0);
    close(save_fd);
    save_fd = -1;
    assert(observed == "PrePaused Paused PostPaused PreStopped Stopped PostStopped "
                       "PreDestroyed Destroyed PostDestroyed ");

    // A setup exception cannot consume an independent ready notification.
    observer = nullptr;
    pixel_w = java_w = 1280;
    pixel_h = java_h = 720;
    trace.clear();
    assert(start() == 0 && trace == "ISRCWBD+" && focused_activity == activity);
    dispatch(SDL_Event{.type = SDL_EVENT_WINDOW_FOCUS_GAINED});
    assert(trace == "ISRCWBD+" && focused_activity == activity);
    trace.clear();
    fail_params = true;
    stain_activity_flags_loaded();
    stain_activity_engine_ready();
    stain_activity_tick();
    assert(trace == "A>GWBDM" && !stain_env()->ExceptionCheck());
    assert(frame_settings == 2); // FlagsLoaded also works without a bootstrap notification.
    dispatch(SDL_Event{.type = SDL_EVENT_WINDOW_FOCUS_LOST});
    dispatch(SDL_Event{.type = SDL_EVENT_MOUSE_BUTTON_DOWN});
    trace.clear();
    stain_activity_stop();
    assert(trace == "<QPXET");

    // Retry a bootstrap refusal after flags load. A failed message must
    // not disable mouse lock or prevent a later save after losing focus.
    observer = nullptr;
    fail_params = false;
    assert(start() == 0);
    fail_frame_setting = true;
    stain_activity_bootstrap();
    stain_activity_tick();
    stain_activity_flags_loaded();
    stain_activity_engine_ready();
    stain_activity_tick();
    assert(frame_settings == 4);
    fail_message = request_camera = true;
    stain_activity_tick();
    assert(camera_centered);
    // A right hold defers the first unlock after a native query fails.
    fail_lock = hold_right = true;
    stain_activity_tick();
    assert(camera_centered && !stain_env()->ExceptionCheck());
    int failed_queries = camera_queries;
    hold_right = false;
    stain_activity_tick();
    assert(!camera_centered && camera_queries == failed_queries);
    dispatch(SDL_Event{.type = SDL_EVENT_WINDOW_FOCUS_LOST});
    fail_message = true;
    stain_activity_tick();
    assert(!stain_env()->ExceptionCheck());
    // The leave hook can defer completion to another main-thread message.
    stain::join::state.store({StainFrameState::Phase::Game});
    deferred_leave = 2;
    trace.clear();
    stain_activity_stop();
    assert(!leave_messages && trace == "MLMM<QPXET");
    request_camera = false;

    // A manual Leave in the final event batch must not be sent twice.
    observer = nullptr;
    assert(start() == 0);
    stain_activity_engine_ready();
    stain_activity_tick();
    stain::join::state.store({StainFrameState::Phase::Game});
    leave_messages = 1;
    trace.clear();
    stain_activity_stop();
    assert(!leave_messages && trace == "M<Q-PXET");

    // A missing pan API or an explicit Game keys choice keeps raw arrows.
    for (bool available : {false, true}) {
        have_pan = available;
        if (available) assert(setenv("STAIN_ARROW_KEYS", "game", 1) == 0);
        observer = nullptr;
        can_pan = true;
        assert(start() == 0);
        stain_activity_engine_ready();
        stain_activity_tick();
        assert(!can_pan);
        stain_activity_stop();
    }
    assert(unsetenv("STAIN_ARROW_KEYS") == 0);

    // Missing a direct pointer callback leaves GameActivity in control.
    observer = nullptr;
    have_mouse_wheel = false;
    request_camera = true;
    int previous_queries = camera_queries;
    assert(start() == 0);
    stain_activity_engine_ready();
    stain_activity_tick();
    assert(!camera_centered && camera_queries == previous_queries);
    stain_activity_stop();
    request_camera = false;
    have_mouse_wheel = true;

    // Older builds without the leave hook can still close normally.
    have_leave = false;
    fail_params = false;
    observer = nullptr;
    trace.clear();
    assert(start() == 0);
    stain_activity_engine_ready();
    stain_activity_tick();
    stain::join::state.store({StainFrameState::Phase::Game});
    trace.clear();
    stain_activity_stop();
    assert(trace.ends_with("PXET"));
    stain::join::state.store({});
    have_leave = true;

    test_rejoin();
    assert(unsetenv("STAIN_VERSION_NAME") == 0);
    for (auto* setting : {&have_policy, &have_platform, &have_channel, &have_rates, &have_preferences}) {
        *setting = false;
        observer = nullptr;
        trace.clear();
        assert(start() == 0 && trace == "ISRCWBD+");
        stain_activity_stop();
        *setting = true;
    }
    have_policy = have_platform = have_channel = false;
    current_hz = 0;
    display_rates.clear();
    for (auto [urls, dirs] : {std::pair{true, false}, {false, true}, {false, false}}) {
        have_urls = urls;
        have_base_dirs = dirs;
        observer = nullptr;
        trace.clear();
        assert(start() == 0 && trace == "ISRCWBD+");
        stain_activity_stop();
        assert(!dispatch);
    }
}
