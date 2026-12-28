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
constexpr auto web_url = "https://www.roblox.com/";
constexpr auto api_url = "https://api.roblox.com/";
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
    bool initialized, started, resumed, has_surface, focused, ready, retried;
    unsigned surface_events;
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
};
std::atomic<unsigned> pending{};
// Only the SDL thread schedules and delivers surface callbacks.
enum SurfaceEvent : unsigned { PixelsChanged = 1, RefreshSurface = 2, Redraw = 4 };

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
template <class Fn> Fn exported(void* handle, const char* cls, const char* method, bool required = true) {
    std::string symbol = std::string("Java_") + cls + "_" + method;
    for (char& c : symbol)
        if (c == '/') c = '_';
    auto fn = reinterpret_cast<Fn>(stain_symbol(handle, symbol.c_str()));
    if (!fn && required) std::fprintf(stderr, "stain: missing JNI entry point %s\n", symbol.c_str());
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
    stain_java_focus(focused ? app.self : nullptr);
    app.focus(app.env, app.self, app.code, focused ? JNI_TRUE : JNI_FALSE);
}

bool publish_size(int w, int h) {
    if (w == app.width && h == app.height) return false;
    if (app.width) stain_java_resize(w, h);
    app.width = w;
    app.height = h;
    return true;
}

void resize(int w, int h) {
    bool initial = !app.width;
    publish_size(w, h);
    if (!initial) app.configuration(app.env, app.self, app.code, stain_java_configuration());
    constexpr jint rgba8888 = 1;
    app.resize_surface(app.env, app.self, app.code, app.surface, rgba8888, w, h);
    app.content_rect(app.env, app.self, app.code, 0, 0, w, h);
}

void draw_surface(int w, int h, bool layout) {
    // These callbacks enter native code directly, without a Java caller to
    // retire local references such as WindowMetrics after a resize.
    if (app.env->PushLocalFrame(16) != JNI_OK) return;
    if (layout) resize(w, h);
    app.redraw(app.env, app.self, app.code, app.surface);
    app.env->PopLocalFrame(nullptr);
}

// One window transition may send pixel, scale, focus and expose events.
// Coalesce them until input or the looper needs the new dimensions.
void refresh_surface() {
    if (!app.resumed || !app.surface_events) return;
    int w, h;
    stain_display_pixels(&w, &h);
    if (w <= 0 || h <= 0) return;
    unsigned events = app.surface_events;
    app.surface_events = 0;
    bool layout = (events & RefreshSurface) || w != app.width || h != app.height;
    if (layout || (events & Redraw)) draw_surface(w, h, layout);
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
    draw_surface(width, height, true);
    if (!succeeded("GameActivity surface setup")) return false;
    // Wayland cannot grant keyboard focus until the first buffer maps the
    // window. Bootstrap rendering, then follow SDL's actual focus changes.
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
    // The interruption itself releases held input. Ignore queued input until
    // the window is active again, but keep processing its lifecycle events.
    bool window = e.type >= SDL_EVENT_WINDOW_FIRST && e.type <= SDL_EVENT_WINDOW_LAST;
    if (!app.resumed && !window) return;
    if (!app.focused && (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP ||
                         e.type == SDL_EVENT_TEXT_INPUT || e.type == SDL_EVENT_TEXT_EDITING))
        return;
    // Input (including releases on focus loss) uses the new framebuffer
    // coordinates as soon as the display publishes a pixel change.
    if ((app.surface_events & PixelsChanged) &&
        (!window || e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WINDOW_MINIMIZED ||
         e.type == SDL_EVENT_WINDOW_HIDDEN))
        refresh_surface();
    bool consumed = app.ready && (app.sync || app.edit) &&
                    stain_ime_event(e, app.env, app.direct.graphics, update_text);
    stain_direct_input(e, app.self, app.code, app.ready ? &app.direct : nullptr, consumed);
    switch (e.type) {
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            if (!app.focused) app.surface_events |= RefreshSurface;
            set_focus(true);
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            set_focus(false);
            break;
        case SDL_EVENT_WINDOW_HIDDEN:
        case SDL_EVENT_WINDOW_MINIMIZED:
            set_focus(false);
            if (app.resumed) transition("Paused", app.pause);
            app.resumed = false;
            if (e.type == SDL_EVENT_WINDOW_HIDDEN && app.started) {
                transition("Stopped", app.stop);
                app.started = false;
            }
            break;
        case SDL_EVENT_WINDOW_SHOWN:
            if (!app.started) app.started = transition("Started", app.start);
            [[fallthrough]];
        case SDL_EVENT_WINDOW_RESTORED:
        case SDL_EVENT_WINDOW_MAXIMIZED:
            // All three events clear SDL_WINDOW_MINIMIZED.
            if (app.started && !app.resumed) {
                app.resumed = transition("Resumed", app.resume);
                // SDL may retain keyboard focus through an unmap and omit
                // FOCUS_GAINED when the same window becomes visible again.
                if (app.resumed) set_focus(stain_display_focused());
            }
            [[fallthrough]];
        case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
        case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
            app.surface_events |= RefreshSurface;
            break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            if (e.window.data1 > 0 && e.window.data2 > 0) {
                // The display publishes the new native dimensions immediately.
                // Resume and focus callbacks may read metrics before the next tick.
                if (publish_size(e.window.data1, e.window.data2)) app.surface_events |= RefreshSurface;
                app.surface_events |= PixelsChanged;
            }
            break;
        case SDL_EVENT_WINDOW_EXPOSED:
            app.surface_events |= Redraw;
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
    auto cache = path(data / "cache");
    auto external = path(data / "external/files");
    auto manager = stain_java_assets();
    auto optional_pair = [handle](const char* name, jstring first, jstring second) {
        using Pair = void (*)(JNIEnv*, jclass, jstring, jstring);
        auto fn = exported<Pair>(handle, settings, name, false);
        if (!fn) return true;
        if (!first || !second) return false;
        fn(app.env, app.env->FindClass(settings), first, second);
        return succeeded(name);
    };
    // Set the web and API origins before the engine configures its directories.
    if (!optional_pair("nativeSetBaseUrl", app.env->NewStringUTF(web_url), app.env->NewStringUTF(api_url)))
        return 1;
    auto version = std::getenv("STAIN_VERSION_NAME");
    if (version && !configure(handle, settings, "nativeSetRobloxVersion", app.env->NewStringUTF(version)))
        return 1;
    if (!configure(handle, asset_setup, "initNative", manager) ||
        !configure(handle, settings, "nativeSetFilesDirectory", internal) ||
        !configure(handle, settings, "nativeSetCacheDirectory", cache) ||
        !configure(handle, settings, "nativeSetExternalDirectory", external) ||
        !optional_pair("nativeSetBaseDataDirectories", internal, cache) ||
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
    app.initialized = true;
    stain_on_event(event);

    return 0;
}

void stain_activity_poll() {
    // AChoreographer can draw inside pollOnce, even on an early input wake.
    if (app.surface_events & PixelsChanged) refresh_surface();
    ALooper_pollOnce(0, nullptr, nullptr, nullptr);
}

void stain_activity_tick() {
    if (!app.code) return;
    stain_activity_poll();
    stain_ime_present(app.focused && app.resumed);
    unsigned events = pending.exchange(0);
    if ((events & FlagsLoaded) &&
        configure(app.handle, main_activity, "nativeAppBridgeSetInitParams",
                  stain_object("com/roblox/engine/jni/autovalue/InitParams")))
        app.surface_events |= Redraw;
    if ((events & EngineReady) && !app.ready) {
        app.ready = true;
        stain_display_client_ready(true);
        // Initial layout can settle before the renderer starts listening.
        app.surface_events |= RefreshSurface;
    }
    refresh_surface();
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
    // Pointer input can arrive without keyboard focus. Cancel any held
    // gestures on their original activity before tearing down its surface.
    if (app.has_surface) {
        event(SDL_Event{.type = SDL_EVENT_WINDOW_DESTROYED});
        set_focus(false);
    }
    stain_ime_blur();
    stain_ime_present(false);
    // Closing the window ends the event loop before its next poll. Give
    // work already queued by the activity or its pause callback one turn.
    bool paused = !app.resumed || transition("Paused", app.pause);
    if (paused && app.initialized && app.has_surface && !app.env->ExceptionCheck()) {
        stain_looper_dispatch_on_close();
        succeeded("activity close callback");
    }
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
