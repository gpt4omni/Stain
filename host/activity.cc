#include "activity.h"

#include "display.h"
#include "ime.h"
#include "input.h"
#include "java.h"
#include "jni_vm.h"
#include "loader.h"
#include "looper.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <string>

namespace {
constexpr auto game = "com/google/androidgamesdk/GameActivity";
constexpr auto main_activity = "com/roblox/client/startup/MainGameActivity";
constexpr auto settings = "com/roblox/engine/jni/NativeSettingsInterface";
constexpr auto asset_setup = "com/roblox/client/JNIAAssetManagerSetup";
constexpr auto gl = "com/roblox/engine/jni/NativeGLInterface";
constexpr auto lifecycle = "com/roblox/universalapp/activitylifecyclecallbacks/JNIActivityLifecycleCallbacks";

template <class... Args> using Callback = void (*)(JNIEnv*, jobject, jlong, Args...);

struct Activity {
    void* handle;
    JNIEnv* env;
    StainDirectInput direct;
    StainEdit edit;
    void (*sync)(JNIEnv*, jclass, jstring, jint);
    jobject self, surface, observer;
    jstring activity_name;
    jlong code;
    bool started, resumed, has_surface, focused, ready, retried;
    int width, height;

    Callback<> start, resume, pause, stop, terminate, destroy_surface;
    Callback<jobject> create_surface, redraw, configuration;
    Callback<jobject, jint, jint, jint> resize_surface;
    Callback<jint, jint, jint, jint> content_rect;
    Callback<jboolean> focus;
    void (*retry)(JNIEnv*, jclass);
    void (*messages)(JNIEnv*, jclass);
};

Activity app{};
enum Event : unsigned {
    Bootstrap = 1,
    FlagsFailed = 2,
    EngineReady = 4,
    FlagsLoaded = 8,
    PixelsChanged = 16,
    RefreshSurface = 32,
    Redraw = 64,
};
std::atomic<unsigned> pending{};

// GameActivity registers its callbacks while initializing native code.
template <class Fn> bool bind(Fn& fn, const char* name, const char* signature = "(J)V") {
    void* ptr = stain_native(game, name, signature);
    if (!ptr) ptr = stain_native(main_activity, name, signature);
    if (!ptr) std::fprintf(stderr, "stain: missing GameActivity method %s%s\n", name, signature);
    fn = reinterpret_cast<Fn>(ptr);
    return ptr != nullptr;
}

bool bind_lifecycle() {
    return bind(app.terminate, "terminateNativeCode") && bind(app.start, "onStartNative") &&
           bind(app.resume, "onResumeNative") && bind(app.pause, "onPauseNative") &&
           bind(app.stop, "onStopNative") &&
           bind(app.configuration, "onConfigurationChangedNative",
                "(JLandroid/content/res/Configuration;)V") &&
           bind(app.focus, "onWindowFocusChangedNative", "(JZ)V") &&
           bind(app.create_surface, "onSurfaceCreatedNative", "(JLandroid/view/Surface;)V") &&
           bind(app.resize_surface, "onSurfaceChangedNative", "(JLandroid/view/Surface;III)V") &&
           bind(app.content_rect, "onContentRectChangedNative", "(JIIII)V") &&
           bind(app.redraw, "onSurfaceRedrawNeededNative", "(JLandroid/view/Surface;)V") &&
           bind(app.destroy_surface, "onSurfaceDestroyedNative");
}

// The names used here contain only ASCII letters and '/'.
template <class Fn> Fn exported(void* handle, const char* cls, const char* method) {
    std::string symbol = std::string("Java_") + cls + "_" + method;
    for (char& c : symbol)
        if (c == '/') c = '_';
    auto fn = reinterpret_cast<Fn>(stain_symbol(handle, symbol.c_str()));
    if (!fn) std::fprintf(stderr, "stain: missing JNI entry point %s\n", symbol.c_str());
    return fn;
}

bool succeeded(const char* method) {
    if (!app.env->ExceptionCheck()) return true;
    std::fprintf(stderr, "stain: exception in %s\n", method);
    app.env->ExceptionDescribe();
    app.env->ExceptionClear();
    return false;
}

// Application.ActivityLifecycleCallbacks uses an instance receiver. Its
// Android adapter forwards the same Activity.getClass().getName() throughout.
void notify(const std::string& method) {
    using Handler = void (*)(JNIEnv*, jobject, jstring);
    if (auto fn = exported<Handler>(app.handle, lifecycle, method.c_str())) {
        fn(app.env, app.observer, app.activity_name);
        succeeded(method.c_str());
    }
}

// GameActivity calls the Activity superclass before each of these native
// transitions. Creation and destruction have different ordering.
bool transition(const char* phase, Callback<> action) {
    notify(std::string("nativeOnPre") + phase);
    notify(std::string("nativeOn") + phase);
    action(app.env, app.self, app.code);
    if (!succeeded(phase)) return false;
    notify(std::string("nativeOnPost") + phase);
    return true;
}

template <class Arg> bool configure(void* handle, const char* cls, const char* method, Arg arg) {
    auto fn = exported<void (*)(JNIEnv*, jclass, Arg)>(handle, cls, method);
    if (!fn || !arg) return false;
    fn(app.env, app.env->FindClass(cls), arg);
    return succeeded(method);
}

void set_focus(bool focused) {
    if (focused == app.focused) return;
    app.focused = focused;
    app.focus(app.env, app.self, app.code, focused ? JNI_TRUE : JNI_FALSE);
}

void resize(int w, int h) {
    if (app.width != 0) {
        if (w != app.width || h != app.height) stain_java_resize(w, h);
        app.configuration(app.env, app.self, app.code, stain_java_configuration());
    }
    app.width = w;
    app.height = h;
    constexpr jint rgba8888 = 1;
    app.resize_surface(app.env, app.self, app.code, app.surface, rgba8888, w, h);
    app.content_rect(app.env, app.self, app.code, 0, 0, w, h);
    app.redraw(app.env, app.self, app.code, app.surface);
}

// One window transition may send pixel, scale, focus and expose events.
// Read the final physical dimensions once after SDL drains that batch.
void refresh_surface(unsigned events) {
    int w, h;
    stain_display_pixels(&w, &h);
    if (w <= 0 || h <= 0) return;
    if ((events & RefreshSurface) || w != app.width || h != app.height)
        resize(w, h);
    else if (events & Redraw)
        app.redraw(app.env, app.self, app.code, app.surface);
}

bool start_lifecycle(int width, int height) {
    app.observer = stain_object(lifecycle);
    std::string name = stain_class(app.self);
    std::replace(name.begin(), name.end(), '/', '.');
    app.activity_name = app.env->NewStringUTF(name.c_str());
    notify("nativeOnPreCreated");
    notify("nativeOnCreated");
    notify("nativeOnPostCreated");
    if (!transition("Started", app.start)) return false;
    app.started = true;
    if (!transition("Resumed", app.resume)) return false;
    app.resumed = true;
    app.create_surface(app.env, app.self, app.code, app.surface);
    if (!succeeded("onSurfaceCreatedNative")) return false;
    app.has_surface = true;
    resize(width, height);
    if (!succeeded("GameActivity surface setup")) return false;
    set_focus(true);
    return succeeded("onWindowFocusChangedNative");
}

void update_text(JNIEnv* env, jclass cls, jlong id, jstring text, jboolean submit, jint cursor) {
    if (!submit && app.sync)
        app.sync(env, cls, text, cursor);
    else if (app.edit)
        app.edit(env, cls, id, text, submit, cursor);
}

void event(const SDL_Event& e) {
    bool consumed = app.ready && (app.sync || app.edit) &&
                    stain_ime_event(e, app.env, app.direct.graphics, update_text);
    stain_direct_input(e, app.self, app.code, app.ready ? &app.direct : nullptr, consumed);
    switch (e.type) {
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            if (!app.focused) pending.fetch_or(RefreshSurface);
            set_focus(true);
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            set_focus(false);
            break;
        case SDL_EVENT_WINDOW_MINIMIZED:
            set_focus(false);
            if (app.resumed) transition("Paused", app.pause);
            app.resumed = false;
            break;
        case SDL_EVENT_WINDOW_RESTORED:
            if (!app.resumed) app.resumed = transition("Resumed", app.resume);
            [[fallthrough]];
        case SDL_EVENT_WINDOW_SHOWN:
        case SDL_EVENT_WINDOW_MAXIMIZED:
        case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
        case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
            pending.fetch_or(RefreshSurface);
            break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            if (e.window.data1 > 0 && e.window.data2 > 0) pending.fetch_or(PixelsChanged);
            break;
        case SDL_EVENT_WINDOW_EXPOSED:
            pending.fetch_or(Redraw);
            break;
    }
}
} // namespace

void stain_activity_bootstrap() {
    pending.fetch_or(Bootstrap);
}
void stain_activity_flags_loaded() {
    pending.fetch_or(FlagsLoaded);
}
void stain_activity_flags_failed() {
    pending.fetch_or(FlagsFailed);
}
void stain_activity_engine_ready() {
    pending.fetch_or(EngineReady);
}

int stain_activity_start(void* handle, const char* apk, const char* files, const char* /*libdir*/,
                         int width, int height, void* native_window) {
    // ANativeWindow_fromSurface resolves the display's single active window.
    if (app.code || !handle || !apk || !files || !native_window || width <= 0 || height <= 0) return 1;
    if (!ALooper_prepare(0)) {
        std::fprintf(stderr, "stain: cannot prepare activity looper\n");
        return 1;
    }

    pending.store(0);
    app = {};
    app.handle = handle;
    app.env = stain_env();
    app.self = stain_object(main_activity);
    constexpr auto input = "com/roblox/engine/jni/NativeInputInterface";
    app.direct.input = app.env->FindClass(input);
    app.direct.graphics = app.env->FindClass(gl);
    app.sync = exported<decltype(app.sync)>(handle, gl, "syncTextboxTextAndCursorPosition2");
    app.edit = exported<StainEdit>(handle, gl, "nativePassText");
    app.direct.move = exported<decltype(app.direct.move)>(handle, input, "nativePassMouseMove");
    app.direct.button = exported<decltype(app.direct.button)>(handle, input, "nativePassMouseButton");
    app.direct.wheel = exported<decltype(app.direct.wheel)>(handle, input, "nativePassMouseWheel");
    app.direct.key = exported<decltype(app.direct.key)>(handle, gl, "nativePassKeyEvent");
    app.surface = stain_java_surface();
    using Init = jlong (*)(JNIEnv*, jobject, jstring, jstring, jstring, jobject, jbyteArray, jobject);
    auto init = exported<Init>(handle, game, "initializeNativeCode");
    app.retry = exported<decltype(app.retry)>(handle, main_activity, "nativeRetryInit");
    app.messages = exported<decltype(app.messages)>(handle, gl, "nativeCallMessagesFromMainThread");
    if (!init || !app.retry || !app.messages) return 1;

    const auto data = std::filesystem::path(files).parent_path();
    const auto assets = std::filesystem::path(apk).parent_path() / "resources/content/";
    auto path = [](const std::filesystem::path& p) { return app.env->NewStringUTF(p.c_str()); };
    auto internal = path(files);
    auto external = path(data / "external/files");
    auto manager = stain_java_assets();
    using Pair = void (*)(JNIEnv*, jclass, jstring, jstring);
    auto directories = exported<Pair>(handle, settings, "nativeSetBaseDataDirectories");
    auto urls = exported<Pair>(handle, settings, "nativeSetBaseUrl");
    auto version = std::getenv("STAIN_VERSION_NAME");
    if (directories) directories(app.env, app.env->FindClass(settings), internal, path(data / "cache"));
    if (urls)
        urls(app.env, app.env->FindClass(settings), app.env->NewStringUTF("https://www.roblox.com/"),
             app.env->NewStringUTF("https://www.roblox.com/"));
    if (version && !configure(handle, settings, "nativeSetRobloxVersion", app.env->NewStringUTF(version)))
        return 1;
    if (!configure(handle, asset_setup, "initNative", manager) ||
        !configure(handle, settings, "nativeSetFilesDirectory", internal) ||
        !configure(handle, settings, "nativeSetCacheDirectory", path(data / "cache")) ||
        !configure(handle, settings, "nativeSetExternalDirectory", external) ||
        !configure(handle, settings, "nativeSetDeviceInfo",
                   stain_object("com/roblox/engine/jni/model/DeviceParams")) ||
        !configure(handle, main_activity, "nativeSetAssetPath", path(assets)))
        return 1;

    app.code = init(app.env, app.self, internal, path(data / "external/obb"), external, manager, nullptr,
                    stain_java_configuration());
    bool initialized = succeeded("initializeNativeCode");
    if (!app.code || !bind_lifecycle() || !initialized || !start_lifecycle(width, height)) {
        std::fprintf(stderr, "stain: GameActivity initialization failed\n");
        stain_activity_stop();
        return 1;
    }
    stain_on_event(event);

    return 0;
}

void stain_activity_tick() {
    if (!app.code) return;
    ALooper_pollOnce(0, nullptr, nullptr, nullptr);
    stain_ime_present(app.focused && app.resumed);
    unsigned events = pending.exchange(0);
    if (events & FlagsLoaded) {
        if (!configure(app.handle, main_activity, "nativeAppBridgeSetInitParams",
                       stain_object("com/roblox/engine/jni/autovalue/InitParams")))
            return;
        events |= Redraw;
    }
    if ((events & EngineReady) && !app.ready) {
        app.ready = true;
        stain_display_client_ready(true);
        // Initial layout can settle before the renderer starts listening.
        events |= RefreshSurface;
    }
    if (app.resumed && (events & (PixelsChanged | RefreshSurface | Redraw))) refresh_surface(events);
    if (!app.ready && (events & FlagsFailed) && !app.retried) {
        app.retried = true;
        app.retry(app.env, app.env->FindClass(main_activity));
    }
    if (app.ready || (events & Bootstrap)) app.messages(app.env, app.direct.graphics);
}

void stain_activity_stop() {
    if (!app.code) return;
    if (app.ready) stain_display_client_ready(false);
    stain_on_event(nullptr);
    if (app.focused) event(SDL_Event{.type = SDL_EVENT_WINDOW_FOCUS_LOST});
    stain_ime_blur();
    stain_ime_present(false);
    if (app.resumed) transition("Paused", app.pause);
    if (app.has_surface) app.destroy_surface(app.env, app.self, app.code);
    if (app.started) transition("Stopped", app.stop);
    if (app.observer) notify("nativeOnPreDestroyed");
    if (app.terminate) app.terminate(app.env, app.self, app.code);
    if (app.observer) {
        notify("nativeOnDestroyed");
        notify("nativeOnPostDestroyed");
    }
    stain_ime_shutdown();
    app = {};
}
