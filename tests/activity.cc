// Exercise the host's real JNI registration and activity looper without an APK.
#include "activity.h"
#include "display.h"
#include "ime.h"
#include "input.h"
#include "java.h"
#include "jni_vm.h"
#include "loader.h"
#include "looper.h"

#include <SDL3/SDL_events.h>
#undef NDEBUG
#include <cassert>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <sys/eventfd.h>
#include <unistd.h>

namespace {
std::string trace;
std::string observed;
std::string startup;
bool have_urls = true, have_base_dirs = true;
int pixel_w = 1280, pixel_h = 720, snapshots = 0, updates = 0;
int java_w = pixel_w, java_h = pixel_h;
int input_events = 0;
void (*dispatch)(const SDL_Event&);
bool wrong_signature = true;
bool fail_params = false;
int save_fd = -1;
bool display_focus = false;
jobject focused_activity;
jobject activity, local_metrics;
constexpr jlong token = 0x123456789LL;

constexpr std::string_view stages[] = {
    "PreCreated", "Created", "PostCreated", "PreStarted", "Started", "PostStarted",
    "PreResumed", "Resumed", "PostResumed", "PrePaused", "Paused", "PostPaused",
    "PreStopped", "Stopped", "PostStopped", "PreDestroyed", "Destroyed", "PostDestroyed"};
jobject observer;
template <size_t I> void observe(JNIEnv* env, jobject obj, jstring name) {
    assert(env == stain_env());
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
    trace += event;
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
    assert(startup == expected + "assets ");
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

void retry(JNIEnv*, jclass) {
    trace += 'F';
}
void messages(JNIEnv*, jclass) {
    trace += 'M';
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
void commit(JNIEnv*, jclass, jlong, jstring, jboolean, jint) {
    trace += 'K';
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

int start() {
    startup.clear();
    return stain_activity_start(&trace, "/package/base.apk", "/profile/files", "/package", 1280, 720,
                                &dispatch);
}

void check_resize_before_poll(void (*pump)()) {
    // pollOnce may draw immediately in a choreographer callback. Queue a
    // ready descriptor to exercise the same ordering without relying on timing.
    bool polled = false;
    int fd = eventfd(1, EFD_CLOEXEC);
    assert(fd >= 0);
    auto frame = [](int, int, void* data) {
        assert(trace == "GWBD" && java_w == pixel_w && java_h == pixel_h);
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
void stain_display_client_ready(bool ready) {
    assert(dispatch);
    trace += ready ? '>' : '<';
}
void stain_display_pixels(int* w, int* h) {
    ++snapshots;
    *w = pixel_w;
    *h = pixel_h;
}
void stain_java_resize(int w, int h) {
    ++updates;
    java_w = w;
    java_h = h;
}
void stain_direct_input(const SDL_Event& e, jobject self, jlong code, const StainDirectInput*, bool) {
    assert(self == activity && code == token);
    if (e.type == SDL_EVENT_WINDOW_DESTROYED) trace += 'Q';
    if (e.type > SDL_EVENT_WINDOW_LAST) ++input_events;
    if (e.type == SDL_EVENT_MOUSE_MOTION || e.type == SDL_EVENT_FINGER_DOWN ||
        e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_AUDIO_DEVICE_ADDED)
        assert(java_w == pixel_w && java_h == pixel_h);
}

void* stain_symbol(void*, const char* symbol) {
    std::string_view s(symbol);
    constexpr std::string_view prefix =
        "Java_com_roblox_universalapp_activitylifecyclecallbacks_JNIActivityLifecycleCallbacks_nativeOn";
    if (s.starts_with(prefix))
        return observer_symbol(s.substr(prefix.size()), std::make_index_sequence<std::size(stages)>{});
    if (s.ends_with("_initializeNativeCode")) return reinterpret_cast<void*>(initialize);
    if (s.ends_with("_nativePassText")) return reinterpret_cast<void*>(commit);
    if (s.ends_with("_syncTextboxTextAndCursorPosition2")) return reinterpret_cast<void*>(sync_text);
    if (s.ends_with("_nativePassKeyEvent"))
        return reinterpret_cast<void*>(unexpected_input<jboolean, jint, jint, jboolean>);
    if (s.ends_with("_nativePassMouseMove"))
        return reinterpret_cast<void*>(unexpected_input<jfloat, jfloat, jfloat, jfloat>);
    if (s.ends_with("_nativePassMouseButton"))
        return reinterpret_cast<void*>(unexpected_input<jfloat, jfloat, jboolean, jint>);
    if (s.ends_with("_nativePassMouseWheel"))
        return reinterpret_cast<void*>(unexpected_input<jfloat, jfloat, jfloat>);
    if (s.ends_with("_nativeRetryInit")) return reinterpret_cast<void*>(retry);
    if (s.ends_with("_nativeCallMessagesFromMainThread")) return reinterpret_cast<void*>(messages);
    if (s.ends_with("_nativeAppBridgeSetInitParams")) return reinterpret_cast<void*>(init_params);
    constexpr std::string_view settings = "Java_com_roblox_engine_jni_NativeSettingsInterface_";
    if (s.starts_with(settings)) {
        auto method = s.substr(settings.size());
        if (method == "nativeSetBaseUrl") return have_urls ? reinterpret_cast<void*>(set_urls) : nullptr;
        if (method == "nativeSetBaseDataDirectories")
            return have_base_dirs ? reinterpret_cast<void*>(set_base_dirs) : nullptr;
        if (method == "nativeSetFilesDirectory") return reinterpret_cast<void*>(set_path<'F'>);
        if (method == "nativeSetCacheDirectory") return reinterpret_cast<void*>(set_path<'C'>);
        if (method == "nativeSetExternalDirectory") return reinterpret_cast<void*>(set_path<'E'>);
    }
    if (s.ends_with("_nativeSetAssetPath")) return reinterpret_cast<void*>(set_path<'A'>);
    if (s.ends_with("_initNative") || s.ends_with("_nativeSetDeviceInfo"))
        return reinterpret_cast<void*>(configure<jobject>);
    if (s.ends_with("_nativeSetRobloxVersion")) return reinterpret_cast<void*>(configure<jstring>);
    return nullptr;
}

int main() {
    test_editor();
    // A failed startup must not dispatch work into a partial activity.
    auto save = [](int, int, void*) {
        assert(!dispatch && !focused_activity);
        trace += 'V';
        return 0;
    };
    int queued = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    assert(queued >= 0 && ALooper_addFd(ALooper_prepare(0), queued, 0, ALOOPER_EVENT_INPUT, save, nullptr) == 1);
    assert(start() != 0 && !dispatch && trace == "IT");
    assert(ALooper_removeFd(ALooper_forThread(), queued) == 1);
    close(queued);
    assert(observed.empty());
    trace.clear();
    wrong_signature = false;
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
    check_resize_before_poll(stain_activity_tick);
    assert(trace == "GWBD" && updates == 1 && snapshots == 1);
    assert(stain_env()->GetObjectRefType(local_metrics) == JNIInvalidRefType);
    dispatch(e);
    stain_activity_tick();
    assert(trace == "GWBD" && updates == 1 && snapshots == 2);
    for (auto type : {SDL_EVENT_WINDOW_MINIMIZED, SDL_EVENT_WINDOW_MINIMIZED, SDL_EVENT_WINDOW_RESTORED,
                      SDL_EVENT_WINDOW_FOCUS_GAINED}) {
        e.type = type;
        dispatch(e);
    }
    stain_activity_tick();
    assert(trace == "GWBD-PR+GWBD" && updates == 1 && snapshots == 3);
    assert(observed == "PrePaused Paused PostPaused PreResumed Resumed PostResumed ");
    observed.clear();
    trace.clear();

    std::thread(stain_activity_flags_failed).join();
    assert(trace.empty());
    stain_activity_tick();
    stain_activity_flags_failed();
    stain_activity_tick();
    assert(trace == "F");
    std::thread(stain_activity_flags_loaded).join();
    assert(trace == "F");
    stain_activity_tick();
    assert(trace == "FAD");
    std::thread(stain_activity_engine_ready).join();
    assert(trace == "FAD");
    stain_activity_tick();
    assert(trace == "FAD>GWBDM");
    stain_activity_engine_ready();
    stain_activity_tick();
    assert(trace == "FAD>GWBDMM");
    trace.clear();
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
    dispatch(e);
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
    stain_ime_focus(stain_env(), 0, nullptr);
    e = {};
    e.type = SDL_EVENT_TEXT_INPUT;
    e.text.text = "abc";
    dispatch(e);
    assert(trace == "U");
    // Work made ready by onPause must run once before surface destruction.
    save_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    assert(save_fd >= 0 && ALooper_addFd(ALooper_forThread(), save_fd, 0, ALOOPER_EVENT_INPUT, save, nullptr) == 1);
    stain_activity_stop();
    stain_activity_stop();
    stain_activity_tick();
    assert(!dispatch && trace == "U<Q-PVXET");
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
    dispatch(SDL_Event{.type = SDL_EVENT_WINDOW_FOCUS_LOST});
    dispatch(SDL_Event{.type = SDL_EVENT_MOUSE_BUTTON_DOWN});
    trace.clear();
    stain_activity_stop();
    assert(trace == "<QPXET");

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
