#include "activity.h"
#include "profile.h"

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

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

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
    jboolean (*mouse_locked)(JNIEnv*, jclass);
    StainEdit edit;
    void (*sync)(JNIEnv*, jclass, jstring, jint);
    jobject self, surface, observer;
    jstring activity_name;
    jlong code;
    bool initialized, started, resumed, has_surface, focused, ready, retried;
    unsigned surface_events;
    Uint64 next_menu_camera;
    int width, height;

    Callback<> start, resume, pause, stop, terminate, destroy_surface;
    Callback<jobject> create_surface, redraw, configuration;
    Callback<jobject, jint, jint, jint> resize_surface;
    Callback<jint, jint, jint, jint> content_rect;
    Callback<jboolean> focus;
    void (*retry)(JNIEnv*, jclass);
    void (*messages)(JNIEnv*, jclass);
    void (*supported_rates)(JNIEnv*, jclass, jfloatArray);
    void (*current_rate)(JNIEnv*, jclass, jfloat);
    std::vector<float> rates;
    float hz;
    bool rates_changed;
    bool frame_setting_sent;
    std::optional<unsigned> rejoin_attempt;
    unsigned shortcuts;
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

// These fixed JNI names fit on the stack. Keep the full name even if a
// future class or method exceeds the common buffer size.
void* resolve(void* handle, std::string_view cls, std::string_view method, bool required) {
    char local[128];
    std::string longer;
    const auto bytes = sizeof("Java__") + cls.size() + method.size();
    if (bytes > sizeof local) longer.resize(bytes);
    char* symbol = longer.empty() ? local : longer.data();
    auto next = std::copy_n("Java_", 5, symbol);
    next = std::replace_copy(cls.begin(), cls.end(), next, '/', '_');
    *next++ = '_';
    *std::copy(method.begin(), method.end(), next) = '\0';
    auto fn = stain_symbol(handle, symbol);
    if (!fn && required) std::fprintf(stderr, "stain: missing JNI entry point %s\n", symbol);
    return fn;
}

template <class Fn> Fn exported(void* handle, const char* cls, const char* method, bool required = true) {
    return reinterpret_cast<Fn>(resolve(handle, cls, method, required));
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

// Supply NativeGLInterface with the display's actual modes before startup
// and after SDL monitor changes. Zero is SDL's "unknown", never an FPS cap.
void publish_rates() {
    app.rates_changed = false;
    if (app.supported_rates) {
        auto rates = stain_display_refresh_rates();
        if (!rates.empty() && rates != app.rates) {
            auto count = static_cast<jsize>(rates.size());
            auto array = stain_local_float_array(count);
            if (array) {
                app.env->SetFloatArrayRegion(array, 0, count, rates.data());
                if (!app.env->ExceptionCheck()) app.supported_rates(app.env, app.direct.graphics, array);
                app.env->DeleteLocalRef(array);
            }
            if (succeeded("nativePassSupportedRefreshRates") && array) app.rates = std::move(rates);
        }
    }
    auto hz = stain_display_refresh_rate();
    if (app.current_rate && hz > 0 && hz != app.hz) {
        app.current_rate(app.env, app.direct.graphics, hz);
        if (succeeded("nativePassCurrentDisplayRefreshRate")) app.hz = hz;
    }
}

bool set_focus(bool focused) {
    if (focused == app.focused) return true;
    app.focused = focused;
    app.next_menu_camera = 0;
    stain_java_focus(focused ? app.self : nullptr);
    app.focus(app.env, app.self, app.code, focused ? JNI_TRUE : JNI_FALSE);
    return succeeded("onWindowFocusChangedNative");
}

void enable_frame_rate_setting() {
    // The client reads its saved FramerateCap during bootstrap. Zero leaves
    // the choice to Maximum Frame Rate in the game's own settings menu.
    if (app.frame_setting_sent) return;
    using InitSettings = jint (*)(JNIEnv*, jclass, jstring, jstring, jstring);
    auto init = exported<InitSettings>(app.handle, gl, "nativeInitClientSettings", false);
    if (!init) return;
    auto doc = app.env->NewStringUTF(R"({"applicationSettings":{}})");
    auto choices = app.env->NewStringUTF(
        R"({"FFlagGameBasicSettingsFramerateCap5":"True","DFIntTaskSchedulerTargetFps":"0"})");
    auto empty = app.env->NewStringUTF("");
    auto status = init(app.env, app.direct.graphics, doc, choices, empty);
    stain_release_string(doc);
    stain_release_string(choices);
    stain_release_string(empty);
    app.frame_setting_sent = succeeded("nativeInitClientSettings") && status == 0;
    if (!app.frame_setting_sent)
        std::fputs("stain: client declined the frame rate setting.\n", stderr);
}

// Raising the close event skips the normal activity tick for the final
// SDL batch. Apply its pending input and check whether an in-game Leave
// already completed before asking the client to save again.
void leave_game() {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    const auto attempt = stain::join::state.load();
    if (!app.ready || !app.direct.graphics || attempt.phase != StainFrameState::Phase::Game) return;
    constexpr auto name = "nativeAppBridgeV2LeaveGame";
    auto leave = exported<void (*)(JNIEnv*, jclass)>(app.handle, gl, name, false);
    if (!leave) return;
    succeeded("activity events before close");
    app.messages(app.env, app.direct.graphics);
    succeeded("nativeCallMessagesFromMainThread");
    if (stain::join::state.load() != attempt) return;

    leave(app.env, app.direct.graphics);
    if (!succeeded(name)) return;

    // A synchronous leave changes the attempt immediately. Allow deferred
    // saves to run while the surface is alive, without dispatching frames
    // or spinning on a callback that keeps its descriptor readable.
    const auto deadline = Clock::now() + 100ms;
    while (stain::join::state.load() == attempt && Clock::now() < deadline) {
        const auto next = Clock::now() + 1ms;
        app.messages(app.env, app.direct.graphics);
        if (!succeeded("nativeCallMessagesFromMainThread") || stain::join::state.load() != attempt) break;
        stain_looper_dispatch_on_close();
        if (!succeeded("leave callbacks") || stain::join::state.load() != attempt) break;
        std::this_thread::sleep_until(std::min(deadline, next));
    }
}

bool publish_size(int w, int h) {
    if (w == app.width && h == app.height) return false;
    if (app.width) stain_java_resize(w, h);
    app.width = w;
    app.height = h;
    return true;
}

bool resize(int w, int h) {
    bool initial = !app.width;
    publish_size(w, h);
    bool ok = true;
    if (!initial) {
        app.configuration(app.env, app.self, app.code, stain_java_configuration());
        ok = succeeded("onConfigurationChangedNative");
    }
    constexpr jint rgba8888 = 1;
    app.resize_surface(app.env, app.self, app.code, app.surface, rgba8888, w, h);
    if (!succeeded("onSurfaceChangedNative")) ok = false;
    app.content_rect(app.env, app.self, app.code, 0, 0, w, h);
    return succeeded("onContentRectChangedNative") && ok;
}

bool draw_surface(int w, int h, bool layout) {
    // These callbacks enter native code directly, without a Java caller to
    // retire local references or clear exceptions before the next callback.
    if (app.env->PushLocalFrame(16) != JNI_OK) {
        succeeded("PushLocalFrame");
        return false;
    }
    bool ok = !layout || resize(w, h);
    app.redraw(app.env, app.self, app.code, app.surface);
    if (!succeeded("onSurfaceRedrawNeededNative")) ok = false;
    app.env->PopLocalFrame(nullptr);
    return ok;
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
    if (!draw_surface(width, height, true)) return false;
    // Wayland cannot grant keyboard focus until the first buffer maps the
    // window. Bootstrap rendering, then follow SDL's actual focus changes.
    return set_focus(true);
}

void update_text(JNIEnv* env, jclass cls, jlong id, jstring text, jboolean submit, jint cursor) {
    if (!submit && app.sync)
        app.sync(env, cls, text, cursor);
    else if (app.edit)
        app.edit(env, cls, id, text, submit, cursor);
}

// A rapidly rendering Home page can pump thousands of times per second.
// Probe a free menu pointer at most every 4 ms between interactions. Once
// captured, keep checking every tick until the engine releases the pointer.
bool camera_due() {
    using Phase = StainFrameState::Phase;
    const auto phase = stain::join::state.load(std::memory_order_relaxed).phase;
    if (phase != Phase::Menu && phase != Phase::Left && phase != Phase::Failed) {
        app.next_menu_camera = 0;
        return true;
    }
    const auto now = stain_display_tick_start();
    if (now < app.next_menu_camera) return false;
    app.next_menu_camera = now + 4'000'000;
    return true;
}

// Handle only exact, unconsumed shortcuts. Deliver the matching key-up
// to the same owner even if the modifiers have already been released.
bool shortcut(const SDL_KeyboardEvent& key) {
    const auto bit = key.scancode == SDL_SCANCODE_M ? 1u : key.scancode == SDL_SCANCODE_J ? 2u : 0u;
    if (!bit) return false;
    if (app.shortcuts & bit) {
        if (key.type == SDL_EVENT_KEY_UP) app.shortcuts &= ~bit;
        return true;
    }
    if (key.type != SDL_EVENT_KEY_DOWN || key.repeat || !(key.mod & SDL_KMOD_CTRL) ||
        !(key.mod & SDL_KMOD_SHIFT) || (key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI | SDL_KMOD_MODE)) ||
        !app.ready || stain_ime_active()) return false;
    if (bit == 1) {
        bool muted = stain::audio::toggle_mute();
        if (auto window = SDL_GetWindowFromID(key.windowID))
            SDL_SetWindowTitle(window, muted ? "Stain · Muted" : "Stain");
    } else {
        using Phase = StainFrameState::Phase;
        const auto state = stain_frame_state();
        if (state.phase != Phase::Menu && state.phase != Phase::Left && state.phase != Phase::Failed) return false;
        app.rejoin_attempt = state.attempt;
    }
    app.shortcuts |= bit;
    return true;
}

void event(const SDL_Event& e) {
    if (e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED ||
        (e.type >= SDL_EVENT_DISPLAY_FIRST && e.type <= SDL_EVENT_DISPLAY_LAST))
        app.rates_changed = true;
    // The interruption itself releases held input. Ignore queued input until
    // the window is active again, but keep processing its lifecycle events.
    bool window = e.type >= SDL_EVENT_WINDOW_FIRST && e.type <= SDL_EVENT_WINDOW_LAST;
    if (!app.resumed && !window) return;
    if (!app.focused && (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP ||
                         e.type == SDL_EVENT_TEXT_INPUT || e.type == SDL_EVENT_TEXT_EDITING))
        return;
    if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WINDOW_MINIMIZED ||
        e.type == SDL_EVENT_WINDOW_HIDDEN || e.type == SDL_EVENT_KEYBOARD_REMOVED)
        app.shortcuts = 0;
    if ((e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) && shortcut(e.key)) return;
    // Input (including releases on focus loss) uses the new framebuffer
    // coordinates as soon as the display publishes a pixel change.
    if ((app.surface_events & PixelsChanged) &&
        (!window || e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WINDOW_MINIMIZED ||
         e.type == SDL_EVENT_WINDOW_HIDDEN))
        refresh_surface();
    if (app.next_menu_camera && (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP ||
        e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP ||
        e.type == SDL_EVENT_MOUSE_WHEEL || e.type == SDL_EVENT_FINGER_DOWN || e.type == SDL_EVENT_FINGER_UP))
        app.next_menu_camera = 0;
    bool consumed = app.ready && (app.sync || app.edit) &&
                    stain_ime_event(e, app.env, app.direct.graphics, update_text);
    stain_direct_input(e, app.self, app.code, app.ready ? &app.direct : nullptr, consumed);
    switch (e.type) {
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            // A queued gain can outlive an unmap. Resume samples the
            // current keyboard owner after the activity is running again.
            if (!app.resumed) break;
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
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
            app.surface_events |= RefreshSurface;
            break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            if (e.window.data1 > 0 && e.window.data2 > 0) {
                // The display publishes the new native dimensions immediately.
                // Resume and focus callbacks may read metrics before the next tick.
                // A logical-only resize updates captured input above. Keep
                // pending redraws batched when the framebuffer did not change.
                if (publish_size(e.window.data1, e.window.data2))
                    app.surface_events |= RefreshSurface | PixelsChanged;
            }
            break;
        // Mode changes and pixel changes can arrive in separate batches.
        // Redraw immediately, but only rebuild the layout for new pixels.
        case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
        case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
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
    stain::profile::Scope configure_time(stain::profile::Stage::Configure);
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
    // GameActivity fallback needs an absolute pointer.
    if (app.direct.move && app.direct.button && app.direct.wheel)
        app.mouse_locked = exported<decltype(app.mouse_locked)>(
            handle, input, "nativeGetMainWindowIsMouseLockedCenter", false);
    app.direct.key = exported<decltype(app.direct.key)>(handle, gl, "nativePassKeyEvent");
    const char* arrows = std::getenv("STAIN_ARROW_KEYS");
    if (!arrows || std::string_view(arrows) != "game")
        app.direct.pan = exported<decltype(app.direct.pan)>(handle, input, "nativePassMousePan", false);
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
    auto optional_setting = [handle](const char* name, auto... values) {
        using Setter = void (*)(JNIEnv*, jclass, decltype(values)...);
        auto fn = exported<Setter>(handle, settings, name, false);
        if (!fn) return true;
        if ((!values || ...)) return false;
        fn(app.env, app.env->FindClass(settings), values...);
        return succeeded(name);
    };
    // Set the web and API origins before the engine configures its directories.
    if (!optional_setting("nativeSetBaseUrl", app.env->NewStringUTF(web_url), app.env->NewStringUTF(api_url)) ||
        !configure(handle, asset_setup, "initNative", manager) ||
        !configure(handle, settings, "nativeSetFilesDirectory", internal) ||
        !configure(handle, settings, "nativeSetCacheDirectory", cache) ||
        !configure(handle, settings, "nativeSetExternalDirectory", external) ||
        !optional_setting("nativeSetBaseDataDirectories", internal, cache) ||
        !optional_setting("nativeSetPreferencesFile", path(data / "files/appData/GlobalBasicSettings_13.xml")) ||
        !optional_setting("nativeSetDefaultAppPolicyFile",
                          app.env->NewStringUTF("content/guac/defaultConfigs/GuacDefaultPolicy-GlobalDist.json")))
        return 1;

    // Keep the installed package version and publish the Android release
    // channel before initializeNativeCode starts loading client settings.
    auto version = std::getenv("STAIN_VERSION_NAME");
    if ((version && !configure(handle, settings, "nativeSetRobloxVersion", app.env->NewStringUTF(version))) ||
        !optional_setting("nativeOverrideChannelPlatformName", app.env->NewStringUTF("GoogleAndroidApp")) ||
        !optional_setting("nativeSetRobloxChannel", app.env->NewStringUTF("production")) ||
        !configure(handle, settings, "nativeSetDeviceInfo",
                   stain_object("com/roblox/engine/jni/model/DeviceParams")) ||
        !configure(handle, main_activity, "nativeSetAssetPath", path(assets)))
        return 1;

    app.supported_rates = exported<decltype(app.supported_rates)>(handle, gl, "nativePassSupportedRefreshRates", false);
    app.current_rate = exported<decltype(app.current_rate)>(handle, gl, "nativePassCurrentDisplayRefreshRate", false);
    publish_rates();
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

void stain_activity_rejoin() { app.rejoin_attempt = stain_frame_state().attempt; }

void stain_activity_tick() {
    stain::profile::Scope tick_time(stain::profile::Stage::Tick);
    if (!app.code) return;
    if (app.rates_changed && app.resumed) publish_rates();
    stain_activity_poll();
    stain_ime_present(app.focused && app.resumed);
    unsigned events = pending.load(std::memory_order_relaxed) ? pending.exchange(0) : 0;
    if (events & (Bootstrap | FlagsLoaded)) enable_frame_rate_setting();
    // GameActivity's cookie jar is ready at FlagsLoaded. SetInitParams
    // synchronously reads NativeUserJavaInterface, so restore before it.
    if (events & (FlagsLoaded | EngineReady)) {
        stain::profile::Scope session_time(stain::profile::Stage::Session);
        stain::session::restore(app.env);
    }
    if ((events & FlagsLoaded) &&
        configure(app.handle, main_activity, "nativeAppBridgeSetInitParams",
                  stain_object("com/roblox/engine/jni/autovalue/InitParams")))
        app.surface_events |= Redraw;
    if ((events & EngineReady) && !app.ready) {
        app.ready = true;
        stain_display_client_ready(true);
        stain::web::ready(app.env, app.handle);
        // Initial layout can settle before the renderer starts listening.
        app.surface_events |= RefreshSurface;
    }
    refresh_surface();
    if (!app.ready && (events & FlagsFailed) && !app.retried) {
        app.retried = true;
        app.retry(app.env, app.env->FindClass(main_activity));
        succeeded("nativeRetryInit");
    }
    if (app.ready || (events & Bootstrap)) {
        stain::profile::Scope message_time(stain::profile::Stage::Message);
        app.messages(app.env, app.direct.graphics);
        if (!succeeded("nativeCallMessagesFromMainThread")) app.next_menu_camera = 0;
    }
    // First person and Shift Lock can change without a mouse button event.
    if (app.ready && app.focused && app.resumed && (!app.mouse_locked || camera_due())) {
        stain::profile::Scope mouse_lock_time(stain::profile::Stage::MouseLock);
        // A failed poll during a right hold can defer unlock until button-up.
        auto locked = app.mouse_locked ? app.mouse_locked(app.env, app.direct.input) : JNI_FALSE;
        if (app.mouse_locked && !succeeded("nativeGetMainWindowIsMouseLockedCenter")) {
            app.mouse_locked = nullptr;
            locked = JNI_FALSE;
        }
        if (locked == JNI_TRUE) app.next_menu_camera = 0;
        stain_input_camera(locked == JNI_TRUE, &app.direct);
    }
    if (app.ready) {
        stain::profile::Scope session_time(stain::profile::Stage::Session);
        stain::session::poll(app.env);
        // A manual server selection takes precedence over a queued launch.
        if (app.rejoin_attempt && stain::web::pending.load(std::memory_order_acquire))
            app.rejoin_attempt.reset();
        stain::web::poll(app.env);
        if (app.rejoin_attempt && app.resumed) {
            using Phase = StainFrameState::Phase;
            auto state = stain_frame_state();
            if (state.phase == Phase::Startup) return;
            const auto requested = *app.rejoin_attempt;
            app.rejoin_attempt.reset();
            if (state.attempt != requested || state.phase == Phase::Joining || state.phase == Phase::Game) return;
            // Re-read after sign-in. A logout or account change can clear
            // the saved server while the player is starting.
            const auto account = stain::session::user().id;
            auto selection = account ? stain::rejoin::last() : std::string{};
            const bool available = !selection.empty() && stain::session::user().id == account;
            // Client callbacks can start a different join or open a server
            // picker during the profile read. A newer request wins.
            if (stain_frame_state().attempt != requested ||
                stain::web::pending.load(std::memory_order_acquire)) return;
            if (!available || !stain::web::join_server(app.env, selection))
                std::fputs("stain: rejoin unavailable. Sign in and choose a public server from Servers.\n", stderr);
        }
    }
}

void stain_activity_stop() {
    if (!app.code) return;
    leave_game();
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
    if (app.ready && !app.env->ExceptionCheck()) stain::session::poll(app.env, true);
    if (app.has_surface) {
        app.destroy_surface(app.env, app.self, app.code);
        succeeded("onSurfaceDestroyedNative");
    }
    if (app.started) transition("Stopped", app.stop);
    if (app.observer) notify("nativeOnPreDestroyed");
    if (app.terminate) {
        app.terminate(app.env, app.self, app.code);
        succeeded("terminateNativeCode");
    }
    if (app.observer) {
        notify("nativeOnDestroyed");
        notify("nativeOnPostDestroyed");
    }
    stain_ime_shutdown();
    app = {};
}
