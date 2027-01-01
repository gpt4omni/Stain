#include "input.h"
#include "ime.h"
#include "join.h"
#include "profile.h"
#include "display.h"
#include "jni_vm.h"

#include <SDL3/SDL.h>
#include <linux/input-event-codes.h>
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <optional>
#include <string_view>

namespace {

// Android InputDevice, MotionEvent and KeyEvent constants.
constexpr jint Keyboard = 0x101, Mouse = 0x2002, Touchscreen = 0x1002;
enum Action {
    Down = 0, Up = 1, Move = 2, Cancel = 3, PointerDown = 5, PointerUp = 6,
    HoverMove = 7, Scroll = 8, ButtonPress = 11, ButtonRelease = 12,
};

jlong uptime(Uint64 timestamp) {
    // SDL timestamps start at SDL initialization, Android uses uptimeMillis.
    static const jlong origin = [] {
        const auto ticks = SDL_GetTicksNS();
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return ts.tv_sec * 1000000000LL + ts.tv_nsec - jlong(ticks);
    }();
    return (origin + jlong(timestamp)) / 1000000;
}

// GameActivity exposes Android KeyEvent codes and Unicode. The engine's
// direct keyboard callback takes the Linux scan code first, then the
// Android code. SDL raw codes differ between X11 and Wayland.
struct KeyCode {
    jint scan, android;
};
KeyCode keycode(SDL_Scancode sc) {
    static constexpr jint letters[] = {
        KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M,
        KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z
    };
    static constexpr jint keypad[] = {
        KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9
    };
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z)
        return {letters[sc - SDL_SCANCODE_A], 29 + (sc - SDL_SCANCODE_A)};
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9)
        return {KEY_1 + (sc - SDL_SCANCODE_1), 8 + (sc - SDL_SCANCODE_1)};
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F10)
        return {KEY_F1 + (sc - SDL_SCANCODE_F1), 131 + (sc - SDL_SCANCODE_F1)};
    if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_9)
        return {keypad[sc - SDL_SCANCODE_KP_1], 145 + (sc - SDL_SCANCODE_KP_1)};
    switch (sc) {
    case SDL_SCANCODE_F11: return {KEY_F11, 141};
    case SDL_SCANCODE_F12: return {KEY_F12, 142};
    case SDL_SCANCODE_NONUSBACKSLASH: return {KEY_102ND, 73};
    case SDL_SCANCODE_AC_BACK: return {KEY_BACK, 4};
    case SDL_SCANCODE_0: return {KEY_0, 7};
    case SDL_SCANCODE_UP: return {KEY_UP, 19};
    case SDL_SCANCODE_DOWN: return {KEY_DOWN, 20};
    case SDL_SCANCODE_LEFT: return {KEY_LEFT, 21};
    case SDL_SCANCODE_RIGHT: return {KEY_RIGHT, 22};
    case SDL_SCANCODE_COMMA: return {KEY_COMMA, 55};
    case SDL_SCANCODE_PERIOD: return {KEY_DOT, 56};
    case SDL_SCANCODE_LALT: return {KEY_LEFTALT, 57};
    case SDL_SCANCODE_RALT: return {KEY_RIGHTALT, 58};
    case SDL_SCANCODE_LSHIFT: return {KEY_LEFTSHIFT, 59};
    case SDL_SCANCODE_RSHIFT: return {KEY_RIGHTSHIFT, 60};
    case SDL_SCANCODE_TAB: return {KEY_TAB, 61};
    case SDL_SCANCODE_SPACE: return {KEY_SPACE, 62};
    case SDL_SCANCODE_RETURN: return {KEY_ENTER, 66};
    case SDL_SCANCODE_BACKSPACE: return {KEY_BACKSPACE, 67};
    case SDL_SCANCODE_GRAVE: return {KEY_GRAVE, 68};
    case SDL_SCANCODE_MINUS: return {KEY_MINUS, 69};
    case SDL_SCANCODE_EQUALS: return {KEY_EQUAL, 70};
    case SDL_SCANCODE_LEFTBRACKET: return {KEY_LEFTBRACE, 71};
    case SDL_SCANCODE_RIGHTBRACKET: return {KEY_RIGHTBRACE, 72};
    case SDL_SCANCODE_BACKSLASH: return {KEY_BACKSLASH, 73};
    case SDL_SCANCODE_SEMICOLON: return {KEY_SEMICOLON, 74};
    case SDL_SCANCODE_APOSTROPHE: return {KEY_APOSTROPHE, 75};
    case SDL_SCANCODE_SLASH: return {KEY_SLASH, 76};
    case SDL_SCANCODE_APPLICATION: return {KEY_COMPOSE, 82};
    case SDL_SCANCODE_PAGEUP: return {KEY_PAGEUP, 92};
    case SDL_SCANCODE_PAGEDOWN: return {KEY_PAGEDOWN, 93};
    case SDL_SCANCODE_ESCAPE: return {KEY_ESC, 111};
    case SDL_SCANCODE_DELETE: return {KEY_DELETE, 112};
    case SDL_SCANCODE_LCTRL: return {KEY_LEFTCTRL, 113};
    case SDL_SCANCODE_RCTRL: return {KEY_RIGHTCTRL, 114};
    case SDL_SCANCODE_CAPSLOCK: return {KEY_CAPSLOCK, 115};
    case SDL_SCANCODE_SCROLLLOCK: return {KEY_SCROLLLOCK, 116};
    case SDL_SCANCODE_LGUI: return {KEY_LEFTMETA, 117};
    case SDL_SCANCODE_RGUI: return {KEY_RIGHTMETA, 118};
    case SDL_SCANCODE_PRINTSCREEN: return {KEY_SYSRQ, 120};
    case SDL_SCANCODE_PAUSE: return {KEY_PAUSE, 121};
    case SDL_SCANCODE_HOME: return {KEY_HOME, 122};
    case SDL_SCANCODE_END: return {KEY_END, 123};
    case SDL_SCANCODE_INSERT: return {KEY_INSERT, 124};
    case SDL_SCANCODE_NUMLOCKCLEAR: return {KEY_NUMLOCK, 143};
    case SDL_SCANCODE_KP_0: return {KEY_KP0, 144};
    case SDL_SCANCODE_KP_DIVIDE: return {KEY_KPSLASH, 154};
    case SDL_SCANCODE_KP_MULTIPLY: return {KEY_KPASTERISK, 155};
    case SDL_SCANCODE_KP_MINUS: return {KEY_KPMINUS, 156};
    case SDL_SCANCODE_KP_PLUS: return {KEY_KPPLUS, 157};
    case SDL_SCANCODE_KP_PERIOD: return {KEY_KPDOT, 158};
    case SDL_SCANCODE_KP_COMMA: return {KEY_KPCOMMA, 159};
    case SDL_SCANCODE_KP_ENTER: return {KEY_KPENTER, 160};
    case SDL_SCANCODE_KP_EQUALS: return {KEY_KPEQUAL, 161};
    case SDL_SCANCODE_KP_LEFTPAREN: return {KEY_KPLEFTPAREN, 162};
    case SDL_SCANCODE_KP_RIGHTPAREN: return {KEY_KPRIGHTPAREN, 163};
    default: return {};
    }
}

constexpr struct {
    SDL_Keycode key;
    SDL_Keymod mask;
    jint meta;
} modifier_keys[] = {
    {SDLK_LSHIFT, SDL_KMOD_LSHIFT, 0x41}, {SDLK_RSHIFT, SDL_KMOD_RSHIFT, 0x81},
    {SDLK_LALT, SDL_KMOD_LALT, 0x12}, {SDLK_RALT, SDL_KMOD_RALT, 0x22},
    {SDLK_LCTRL, SDL_KMOD_LCTRL, 0x3000}, {SDLK_RCTRL, SDL_KMOD_RCTRL, 0x5000},
    {SDLK_LGUI, SDL_KMOD_LGUI, 0x30000}, {SDLK_RGUI, SDL_KMOD_RGUI, 0x50000},
};

SDL_Keymod key_modifier(const SDL_KeyboardEvent& e) {
    // Modifier metadata follows the layout, even though gameplay uses
    // physical keys. A remapped Caps Lock can be another left Ctrl.
    auto key = e.key ? e.key : SDL_SCANCODE_TO_KEYCODE(e.scancode);
    if (key < SDLK_LCTRL || key > SDLK_RGUI) return 0;
    for (const auto& m : modifier_keys)
        if (key == m.key) return m.mask;
    return 0;
}

jint meta_state(SDL_Keymod mod) {
    jint meta = 0;
    for (const auto& m : modifier_keys)
        if (mod & m.mask) meta |= m.meta;
    if (mod & SDL_KMOD_CAPS) meta |= 0x100000;
    if (mod & SDL_KMOD_NUM) meta |= 0x200000;
    if (mod & SDL_KMOD_SCROLL) meta |= 0x400000;
    return meta;
}

struct HeldKey {
    enum Route { Idle, Bootstrap, Fallback, Direct, Consumed, Pan } route;
    SDL_KeyboardID keyboard;
    jint repeats;
    SDL_Keymod modifier;
    Uint64 down_ns;
};
struct Pointer {
    jint id;
    float x, y, pressure;
    SDL_TouchID touch;
    SDL_FingerID finger;
};
struct Motion {
    jlong down;
    jint buttons, count;
    // Retain window coordinates (mouse) or normalized positions (touch).
    // Every finger, including stationary ones, shares the event's transform.
    SDL_FPoint scale;
    std::array<Pointer, 8> points; // GameActivity's default pointer limit

    SDL_FPoint position(int i) const {
        return {points[i].x * scale.x, points[i].y * scale.y};
    }
};

struct Event {
    jobject object;
    jint source, device, action, meta;
    jlong time, down;
    jint code{}, scan{}, repeat{}, unicode{}, flags{};
    const Motion* motion{};
    jint action_button{};
    float dx{}, dy{}, hscroll{}, vscroll{};
};

// Only the SDL event thread dispatches input and advances the camera.
// Keep its held keys and pointer state out of each worker's TLS.
HeldKey keys[SDL_SCANCODE_COUNT];
// Keep the buttons, transform and first pointer on one line.
alignas(64) Motion mouse, touch;

// No JNI allocation per event. Only the callback's thread can read it.
thread_local const Event* current;

SDL_Keymod modifiers;
constexpr auto chord = SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI | SDL_KMOD_SHIFT | SDL_KMOD_MODE;
bool mouse_direct, cursor_restored;
struct Camera {
    // Accumulate the deltas already sent to the engine. A resize can
    // change the two scales independently, including at a fixed resolution.
    // Double precision keeps subpixel steps during long turns.
    struct { double x, y; } travel;
    StainWindowSize mapping;
    SDL_WindowID window;
    bool centered;
};
constinit Camera camera{};

// The engine can enter first person even when SDL rejects relative mode.
// Shift Lock uses the same center bit but can keep it set across zooms.
bool native_centered;
struct {
    Uint64 edge_until, follow_until;
    unsigned attempt;
} zoom;

bool zoom_drag() { return mouse_direct && (mouse.buttons & 2); }

bool zoom_allowed() {
    return (!mouse.buttons || zoom_drag()) && !(modifiers & chord) &&
           stain_display_focused() && !stain_ime_active();
}

void arm_zoom(float dy) {
    const auto game = stain::join::state.load(std::memory_order_relaxed);
    if (game.phase != StainFrameState::Phase::Game || !zoom_allowed()) {
        zoom = {};
        return;
    }
    if (zoom.attempt != game.attempt) zoom = {0, 0, game.attempt};
    const auto now = SDL_GetTicksNS();
    // A reversal can arrive before the first lock poll. Preserve the
    // original entry deadline without extending it on free zoom-out.
    if (native_centered || dy > 0) zoom.edge_until = now + 300'000'000;
    // A right drag pins the pointer and deliberately defers native lock
    // changes. The wheel still zooms, even across both first-person edges.
    if (native_centered || zoom_drag() || (zoom.follow_until && now <= zoom.follow_until))
        stain_zoom_transition();
}

void check_zoom(bool centered) {
    native_centered = centered;
    const auto pending = zoom;
    zoom = {};
    if (!pending.edge_until || !zoom_allowed()) return;
    const auto now = SDL_GetTicksNS();
    const auto game = stain::join::state.load(std::memory_order_relaxed);
    // A held zoom key can reach the boundary long after the initial press.
    const bool held = keys[centered ? SDL_SCANCODE_I : SDL_SCANCODE_O].route == HeldKey::Direct;
    if ((!held && now > pending.edge_until) || game.phase != StainFrameState::Phase::Game ||
        game.attempt != pending.attempt) return;
    // Start a full fade at the actual edge. On exit the pointer can be
    // free several wheel steps before the avatar is fully visible. Give
    // those steps one second from unlock, never from the last free scroll.
    zoom.attempt = game.attempt;
    if (centered) zoom.edge_until = pending.edge_until;
    else zoom.follow_until = now + 1'000'000'000;
    stain_zoom_transition();
}

void* native(const char* name, const char* signature) {
    if (auto ptr = stain_native("com/google/androidgamesdk/GameActivity", name, signature))
        return ptr;
    return stain_native("com/roblox/client/startup/MainGameActivity", name, signature);
}

constexpr auto key_signature = "(JLandroid/view/KeyEvent;)Z";
constexpr auto motion_signature = "(JLandroid/view/MotionEvent;IIIIIJJIIIIIIFF)Z";
using KeyCallback = jboolean (*)(JNIEnv*, jobject, jlong, jobject);
using MotionCallback = jboolean (*)(JNIEnv*, jobject, jlong, jobject,
    jint, jint, jint, jint, jint, jlong, jlong, jint, jint, jint, jint, jint, jint, jfloat, jfloat);

struct Target {
    jobject activity;
    jlong handle;
    Uint64 timestamp;
    const StainDirectInput* direct;
    mutable std::optional<Uint64> sampled{};

    // Keep key holds on the SDL clock. Only GameActivity needs Android
    // uptime. An unstamped SDL event shares one sample across callbacks.
    Uint64 ticks() const {
        if (timestamp) return timestamp;
        if (!sampled) sampled = SDL_GetTicksNS();
        return *sampled;
    }
    jlong time() const { return uptime(ticks()); }

    // A gesture that began before engine initialization finishes on its
    // original path, including the last button release.
    const StainDirectInput* pointer() const {
        if (mouse.buttons && !mouse_direct) return nullptr;
        return direct && direct->move && direct->button && direct->wheel ? direct : nullptr;
    }

    void key(const HeldKey& k, KeyCode code, bool down, jint unicode, bool canceled = false) const {
        if (k.route == HeldKey::Consumed || k.route == HeldKey::Pan) return;
        if (k.route == HeldKey::Direct && direct && direct->key) {
            direct->key(stain_env(), direct->graphics, down, code.scan, code.android, JNI_FALSE);
            return;
        }
        android_key(k, code, down, unicode, canceled);
    }

    // Keep the JNI fallback and its temporary Event out of direct dispatch.
    [[gnu::noinline]] void android_key(const HeldKey& k, KeyCode code, bool down,
                                      jint unicode, bool canceled) const {
        static auto press = reinterpret_cast<KeyCallback>(
            native("onKeyDownNative", key_signature));
        static auto release = reinterpret_cast<KeyCallback>(
            native("onKeyUpNative", key_signature));
        static jobject object = stain_object("android/view/KeyEvent");
        auto callback = down ? press : release;
        if (!callback) return;
        Event e{object, Keyboard, 1, down ? Down : Up, meta_state(modifiers), time(), uptime(k.down_ns),
                code.android, code.scan, down ? k.repeats : 0, unicode, canceled ? 0x20 : 0};
        current = &e;
        callback(stain_env(), activity, handle, object);
        current = nullptr;
    }

    [[gnu::noinline]] void motion(const Motion& state, jint action, jint button = 0,
                                  float dx = 0, float dy = 0, float sx = 0, float sy = 0) const {
        static auto callback = reinterpret_cast<MotionCallback>(
            native("onTouchEventNative", motion_signature));
        static jobject object = stain_object("android/view/MotionEvent");
        if (!callback) return;
        bool is_mouse = &state == &mouse;
        Event e{object, is_mouse ? Mouse : Touchscreen, is_mouse ? 2 : 3,
                action, meta_state(modifiers), time(), state.down};
        e.motion = &state;
        e.action_button = button;
        e.dx = dx;
        e.dy = dy;
        e.hscroll = sx;
        e.vscroll = sy;
        current = &e;
        callback(stain_env(), activity, handle, object, state.count, 0,
                 e.device, e.source, action, e.time, e.down, 0, e.meta,
                 button, state.buttons, 0, 0, 1.f, 1.f);
        current = nullptr;
    }
};

SDL_FPoint mouse_scale(const StainWindowSize& size, bool direct) {
    // Direct engine callbacks use density-independent units. Android
    // MotionEvent coordinates (including touch) remain surface pixels.
    const float factor = direct ? size.dp_per_pixel : 1.f;
    return {size.scale_x * factor, size.scale_y * factor};
}

// The display can publish a resize before its SDL notification. Recompute
// the center or clamp the original click only when the mapping changes.
bool update_anchor(const StainWindowSize& size) {
    if (camera.window) {
        auto& prior = camera.mapping;
        if (prior.pixel_width == size.pixel_width && prior.pixel_height == size.pixel_height &&
            prior.scale_x == size.scale_x && prior.scale_y == size.scale_y) return false;
        prior = size;
    }
    auto adjust = [](float position, float pixels, float scale) {
        // Recover integer window bounds without clipping subpixel clicks.
        const float limit = std::round(pixels / scale);
        if (camera.centered) return limit * .5f;
        return std::max(0.f, position < limit ? position : limit - 1);
    };
    auto& p = mouse.points[0];
    float x = adjust(p.x, size.pixel_width, size.scale_x);
    float y = adjust(p.y, size.pixel_height, size.scale_y);
    if (p.x == x && p.y == y) return false;
    p.x = x;
    p.y = y;
    return true;
}

// Only unmodified horizontal arrows in a loaded game can start a pan.
// The SDL thread owns the whole hold, including its final partial interval.
struct {
    Uint64 last;
    unsigned attempt;
    float rate;
} pan;

float arrow_rate() {
    // At sensitivity 1 the original arrow turn was 120 degrees/second
    // and a pan unit turns 17.5 degrees. The engine still applies its
    // live mouse sensitivity. Only the arrow contribution is scaled.
    constexpr float original = 120.f / 17.5f;
    const char* text = std::getenv("STAIN_ARROW_SPEED");
    if (text && *text != '0') {
        const auto* end = text + std::string_view(text).size();
        unsigned percent;
        const auto [tail, error] = std::from_chars(text, end, percent);
        if (error == std::errc{} && tail == end && percent >= 25 && percent <= 500)
            return original * (percent / 100.f);
    }
    return 2.f * original;
}

bool panning() {
    return keys[SDL_SCANCODE_LEFT].route == HeldKey::Pan ||
           keys[SDL_SCANCODE_RIGHT].route == HeldKey::Pan;
}

void stop_panning() {
    for (auto sc : {SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT})
        if (keys[sc].route == HeldKey::Pan) keys[sc].route = HeldKey::Consumed;
}

// An entire tap can arrive in the same event batch. Use SDL's original
// edge times, on the same clock as the intervening camera ticks.
Uint64 pan_time(const SDL_KeyboardEvent& e) {
    const auto now = SDL_GetTicksNS();
    return e.timestamp && e.timestamp < now ? e.timestamp : now;
}

void advance_pan(const StainDirectInput* direct, Uint64 now, bool flush) {
    const auto game = stain::join::state.load(std::memory_order_relaxed);
    if (!direct || !direct->pan || game.phase != StainFrameState::Phase::Game ||
        game.attempt != pan.attempt || stain_ime_active()) {
        stop_panning();
        return;
    }
    if (now <= pan.last) return;
    const auto elapsed = now - pan.last;
    // Batch at most half a millisecond, flushing unconditionally on edges.
    if (!flush && elapsed < 500'000) return;
    pan.last = now;
    const int direction = (keys[SDL_SCANCODE_RIGHT].route == HeldKey::Pan) -
                          (keys[SDL_SCANCODE_LEFT].route == HeldKey::Pan);
    if (!direction) return;
    // Limit the first step after a stall, independently of pixel density.
    const float delta = direction * pan.rate * (std::min<Uint64>(elapsed, 50'000'000) * 1.e-9f);
    const auto size = stain_window_size();
    if (camera.window) update_anchor(size);
    const auto scale = mouse_scale(size, true);
    const auto& p = mouse.points[0];
    const float x = mouse.count ? p.x * scale.x : size.pixel_width * .5f * size.dp_per_pixel;
    const float y = mouse.count ? p.y * scale.y : size.pixel_height * .5f * size.dp_per_pixel;
    direct->pan(stain_env(), direct->input, x, y, delta, 0.f);
}

bool start_pan(const StainDirectInput& direct, const SDL_KeyboardEvent& e) {
    if (e.scancode != SDL_SCANCODE_LEFT && e.scancode != SDL_SCANCODE_RIGHT) return false;
    // Never combine a native arrow's fixed speed with an opposite pan.
    // A modified chord belongs to the game until the keys are released.
    if (!direct.pan || (e.mod & chord)) {
        stop_panning();
        return false;
    }
    const auto opposite = e.scancode == SDL_SCANCODE_LEFT ? SDL_SCANCODE_RIGHT : SDL_SCANCODE_LEFT;
    const auto other = keys[opposite].route;
    if (other != HeldKey::Idle && other != HeldKey::Pan && other != HeldKey::Consumed) return false;
    const auto game = stain::join::state.load(std::memory_order_relaxed);
    if (game.phase != StainFrameState::Phase::Game || stain_ime_active()) return false;
    auto now = pan_time(e);
    if (panning()) {
        now = std::max(now, pan.last);
        advance_pan(&direct, now, true);
    }
    static const float rate = arrow_rate();
    pan = {now, game.attempt, rate};
    return true;
}

void keyboard(const Target& target, const SDL_KeyboardEvent& e, bool ime_consumed) {
    modifiers = e.mod;
    auto code = keycode(e.scancode);
    if (!code.scan) return;
    auto& key = keys[e.scancode];
    bool down = e.type == SDL_EVENT_KEY_DOWN;
    // An unplugged keyboard can have a final release queued after another
    // device took over the same key. SDL can also report an aggregate ID (0).
    if (!down && key.keyboard && e.which && key.keyboard != e.which) return;
    if (key.route == HeldKey::Idle) {
        if (!down || e.repeat) return;
        // Keep the original path until release. Even an unmarked duplicate
        // down after text entry ends must not begin a gameplay hold.
        auto route = HeldKey::Bootstrap;
        if (ime_consumed) route = HeldKey::Consumed;
        else if (target.direct) route = target.direct->key ? HeldKey::Direct : HeldKey::Fallback;
        if (route == HeldKey::Direct && start_pan(*target.direct, e)) route = HeldKey::Pan;
        key = {route, e.which, 0, key_modifier(e), target.ticks()};
        if (route == HeldKey::Direct && (e.scancode == SDL_SCANCODE_I || e.scancode == SDL_SCANCODE_O))
            arm_zoom(e.scancode == SDL_SCANCODE_I ? 1.f : -1.f);
    } else if (down) {
        // Gameplay needs a single press even if GameActivity handles it.
        // Bootstrap and the text editor still receive desktop repeats.
        if (ime_consumed || key.route != HeldKey::Bootstrap) return;
        ++key.repeats;
    }

    if (!down && key.route == HeldKey::Pan) advance_pan(target.direct, pan_time(e), true);
    SDL_Keycode ch = 0;
    if (!ime_consumed && (key.route == HeldKey::Bootstrap || key.route == HeldKey::Fallback)) {
        ch = SDL_GetKeyFromScancode(e.scancode, e.mod, false);
        if (ch == SDLK_UNKNOWN) ch = e.key;
        if (ch == SDLK_RETURN || ch == SDLK_KP_ENTER) ch = '\n';
        if (ch > 0x10ffff || ch == SDLK_DELETE || (ch < ' ' && ch != '\n' && ch != '\t')) ch = 0;
    }
    target.key(key, code, down, ch);
    if (!down) key = {};
}

// SDL can report keyboard removal without a final key up.
void cancel_keys(const Target& target, SDL_KeyboardID which = 0) {
    if (!which) modifiers = 0;
    else {
        SDL_Keymod removed = 0, remaining = 0;
        for (const auto& key : keys) {
            if (key.keyboard == which) removed |= key.modifier;
            else remaining |= key.modifier;
        }
        modifiers &= ~(removed & ~remaining);
    }
    for (int i = 0; i < SDL_SCANCODE_COUNT; ++i) {
        auto& key = keys[i];
        if (key.route == HeldKey::Idle || (which && key.keyboard != which)) continue;
        if (key.route == HeldKey::Pan) pan.last = SDL_GetTicksNS();
        target.key(key, keycode(SDL_Scancode(i)), false, 0, true);
        key = {};
    }
}

SDL_FPoint touch_scale() {
    const auto size = stain_window_size();
    return {float(size.pixel_width), float(size.pixel_height)};
}

void mouse_position(float x, float y, bool direct, SDL_MouseID which) {
    const auto size = stain_window_size();
    mouse.count = 1;
    mouse.scale = mouse_scale(size, direct);
    // Relative events can report a centered or clamped absolute position.
    // Queued ones retain their device ID even after restoring the cursor.
    auto& p = mouse.points[0];
    if (camera.window || (cursor_restored && which && which != SDL_PEN_MOUSEID))
        update_anchor(size);
    else {
        cursor_restored = false;
        p.x = x;
        p.y = y;
    }
    p.pressure = mouse.buttons ? 1.f : 0.f;
}

void capture_camera(SDL_Window* window, bool centered) {
    if (camera.window || !window) return;
    // A center-lock poll has no event window ID. Focus may already belong
    // to another SDL window before the game's focus loss is dispatched.
    if (centered ? !stain_display_focused() : SDL_GetKeyboardFocus() != window) return;
    if (!SDL_SetWindowRelativeMouseMode(window, true)) return;
    camera.window = SDL_GetWindowID(window);
    camera.centered = centered;
    const auto& anchor = mouse.points[0];
    if (update_anchor(stain_window_size()) && !centered)
        SDL_WarpMouseInWindow(window, anchor.x, anchor.y);
}

void resize_camera() {
    if (!camera.window) return;
    update_anchor(stain_window_size());
    const auto& anchor = mouse.points[0];
    // A release may already be queued before focus loss. Keep its
    // coordinates valid, but only warp while this window has focus.
    auto* window = SDL_GetWindowFromID(camera.window);
    if (!window || SDL_GetKeyboardFocus() != window) return;
    // SDL can discard wheel and button releases when its cached pointer
    // remains outside a shrunken window. Update it while still captured.
    SDL_WarpMouseInWindow(window, anchor.x, anchor.y);
}

void release_camera(bool restore_cursor) {
    if (!camera.window) return;
    update_anchor(stain_window_size());
    if (auto* window = SDL_GetWindowFromID(camera.window)) {
        // SDL restores the last warp position when leaving relative mode.
        // Never move the pointer after focus has passed to another window.
        if (restore_cursor && SDL_GetKeyboardFocus() == window) {
            SDL_WarpMouseInWindow(window, mouse.points[0].x, mouse.points[0].y);
            cursor_restored = true;
        }
        SDL_SetWindowRelativeMouseMode(window, false);
    }
    camera = {};
}

constexpr jint button_bits[] = {0, 1, 4, 2, 8, 16}; // SDL middle and right are reversed

void cancel_buttons(const Target& target, SDL_MouseButtonFlags held = 0) {
    jint released = mouse.buttons;
    for (unsigned i = 1; i < std::size(button_bits); ++i)
        if (held & SDL_BUTTON_MASK(i)) released &= ~button_bits[i];
    if (!released) return;
    if ((released & 2) && !camera.centered) release_camera(true);
    const auto* api = target.pointer();
    const auto size = stain_window_size();
    if (camera.window) update_anchor(size);
    mouse.scale = mouse_scale(size, api != nullptr);
    if (!api && released == mouse.buttons) {
        target.motion(mouse, Cancel);
        mouse = {};
        return;
    }
    const auto p = mouse.position(0);
    for (int button = 0; button < 5; ++button) {
        const jint bit = 1 << button;
        if (!(released & bit)) continue;
        mouse.buttons &= ~bit;
        if (api) api->button(stain_env(), api->input, p.x, p.y, JNI_FALSE, button);
        else target.motion(mouse, ButtonRelease, bit);
    }
    if (!mouse.buttons) mouse.down = 0;
}

[[gnu::noinline]] void mouse_button(const Target& target, const SDL_MouseButtonEvent& e) {
    if (e.which == SDL_TOUCH_MOUSEID) return;
    if (!e.button || e.button >= std::size(button_bits)) return;
    const jint button = button_bits[e.button];
    const auto* direct = target.pointer();
    if (direct && button > 4) return; // direct API has left, right and middle only
    bool down = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
    if (down == bool(mouse.buttons & button)) return;
    bool first = !mouse.buttons;
    if (first) {
        mouse.down = target.time();
        mouse_direct = direct != nullptr;
    }
    if (down) mouse.buttons |= button;
    else mouse.buttons &= ~button;
    mouse_position(e.x, e.y, direct != nullptr, e.which);
    if (direct) {
        if (e.button == SDL_BUTTON_RIGHT && !camera.centered) {
            if (down) capture_camera(SDL_GetWindowFromID(e.windowID), false);
            else release_camera(true);
        }
        const auto p = mouse.position(0);
        direct->button(stain_env(), direct->input, p.x, p.y, down,
                       std::countr_zero(static_cast<unsigned>(button)));
        if (!mouse.buttons) mouse.down = 0;
        return;
    }
    if (first) target.motion(mouse, Down);
    target.motion(mouse, down ? ButtonPress : ButtonRelease, button);
    if (!mouse.buttons) {
        target.motion(mouse, Up);
        mouse.down = 0;
    }
}

[[gnu::noinline]] void finger(const Target& target, const SDL_TouchFingerEvent& e) {
    if (e.touchID == SDL_MOUSE_TOUCHID) return;
    auto& points = touch.points;
    int i = 0;
    while (i < touch.count && (points[i].touch != e.touchID || points[i].finger != e.fingerID)) ++i;
    bool down = e.type == SDL_EVENT_FINGER_DOWN;
    if (down != (i == touch.count) || i == int(points.size())) return;
    touch.scale = touch_scale();
    if (e.type == SDL_EVENT_FINGER_CANCELED) {
        target.motion(touch, Cancel);
        touch = {};
        return;
    }
    if (down) {
        // Android pointer indices compact after an up, IDs stay fixed.
        jint id = 0;
        auto end = points.begin() + touch.count;
        while (std::any_of(points.begin(), end, [id](const Pointer& p) { return p.id == id; })) ++id;
        points[i] = {id, 0, 0, 0, e.touchID, e.fingerID};
        if (!touch.count) touch.down = target.time();
        ++touch.count;
    }
    auto& p = points[i];
    p.x = e.x;
    p.y = e.y;
    p.pressure = e.pressure;
    if (down) target.motion(touch, i ? PointerDown | (i << 8) : Down);
    else if (e.type == SDL_EVENT_FINGER_UP) {
        target.motion(touch, touch.count == 1 ? Up : PointerUp | (i << 8));
        std::move(points.begin() + i + 1, points.begin() + touch.count, points.begin() + i);
        points[--touch.count] = {};
    } else target.motion(touch, Move);
}

} // namespace

void stain_input_camera(bool locked_center, const StainDirectInput* direct) {
    if (panning()) advance_pan(direct, SDL_GetTicksNS(), false);
    // A native lock can outlive a rejected capture. Retry it or any unlock
    // deferred by a drag on the next poll.
    if (locked_center == bool(camera.window) && locked_center == native_centered) return;
    // The native also reports some right drags as center locks. Preserve
    // the drag's anchor until button-up and then follow the next poll.
    // Keep GameActivity gestures absolute until their final release.
    if ((mouse.buttons & 2) || (mouse.buttons && !mouse_direct)) return;
    if (locked_center != native_centered) check_zoom(locked_center);
    if (locked_center) capture_camera(SDL_GetKeyboardFocus(), true);
    else release_camera(true);
}

void stain_direct_input(const SDL_Event& event, jobject activity, jlong handle,
                        const StainDirectInput* direct, bool ime_consumed) {
    stain::profile::Scope input_time(stain::profile::Stage::Input);
    Target target{activity, handle, event.common.timestamp, direct};
    if (ime_consumed && panning()) stop_panning();
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        if (ime_consumed || event.key.scancode == SDL_SCANCODE_LSHIFT ||
            event.key.scancode == SDL_SCANCODE_RSHIFT || event.key.scancode == SDL_SCANCODE_ESCAPE)
            zoom = {};
        keyboard(target, event.key, ime_consumed);
        break;
    case SDL_EVENT_KEYBOARD_REMOVED:
        // One removal can release both direct and GameActivity keys.
        target.ticks();
        if (event.kdevice.which) cancel_keys(target, event.kdevice.which);
        break;
    case SDL_EVENT_MOUSE_REMOVED:
        target.ticks();
        // SDL drops the device without sending button ups. Absolute presses
        // use an aggregate mouse ID, so check what other devices still hold.
        if (mouse.buttons) cancel_buttons(target, SDL_GetMouseState(nullptr, nullptr));
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        zoom = {};
        mouse_button(target, event.button);
        break;
    case SDL_EVENT_MOUSE_MOTION: {
        const auto& m = event.motion;
        if (m.which == SDL_TOUCH_MOUSEID) return;
        const auto* api = target.pointer();
        mouse_position(m.x, m.y, api != nullptr, m.which);
        // Captured drags may leave the window. Preserve SDL's signed deltas
        // independently of changes to the absolute position or surface size.
        const float dx = m.xrel * mouse.scale.x, dy = m.yrel * mouse.scale.y;
        if (api) {
            auto p = mouse.position(0);
            if (camera.window) {
                // Android captured pointers have an unbounded position in
                // addition to their delta. SDL's absolute x/y stop at edges.
                camera.travel.x += dx;
                camera.travel.y += dy;
                p = {float(p.x + camera.travel.x), float(p.y + camera.travel.y)};
            }
            api->move(stain_env(), api->input, p.x, p.y, dx, dy);
            return;
        }
        target.motion(mouse, mouse.buttons ? Move : HoverMove, 0, dx, dy);
        break;
    }
    case SDL_EVENT_MOUSE_WHEEL: {
        const auto& w = event.wheel;
        if (w.which == SDL_TOUCH_MOUSEID) return;
        // SDL already applies the desktop's scroll direction. Negating
        // FLIPPED deltas here would undo natural scrolling on Wayland.
        const auto* api = target.pointer();
        // Only GameActivity accepts horizontal scrolling. Ignore empty
        // events before they can move the pointer used by a later pan.
        const float sx = !api && std::isfinite(w.x) ? w.x : 0.f;
        const float sy = std::isfinite(w.y) ? w.y : 0.f;
        if (!sx && !sy) return;
        mouse_position(w.mouse_x, w.mouse_y, api != nullptr, w.which);
        if (api) {
            const auto p = mouse.position(0);
            arm_zoom(sy);
            api->wheel(stain_env(), api->input, p.x, p.y, sy);
            return;
        }
        target.motion(mouse, Scroll, 0, 0, 0, sx, sy);
        break;
    }
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_CANCELED:
        finger(target, event.tfinger);
        break;
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        resize_camera();
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_DESTROYED:
        // Timestamp every cancellation at the same edge, before leaving
        // capture or running a direct callback that might take time.
        target.ticks();
        zoom = {};
        native_centered = false;
        release_camera(false);
        cancel_keys(target);
        cancel_buttons(target);
        if (touch.count) {
            touch.scale = touch_scale();
            target.motion(touch, Cancel);
        }
        mouse = touch = {};
        cursor_restored = false;
        break;
    }
}

bool stain_input_call(jobject receiver, const char* name, const char* signature,
                      const jvalue* args, jvalue& result) {
    if (!current || receiver != current->object) return false;
    const auto& e = *current;
    std::string_view method(name);
    result = {};
    if (e.motion && method == "getAxisValue") {
        if (!args) return false;
        const auto& m = *e.motion;
        const int index = std::strcmp(signature, "(II)F") == 0 ? args[1].i : 0;
        if (index < 0 || index >= m.count) return false;
        switch (args[0].i) {
        case 0: result.f = m.position(index).x; break;
        case 1: result.f = m.position(index).y; break;
        case 2: result.f = m.points[index].pressure; break;
        case 9: result.f = e.vscroll; break;
        case 10: result.f = e.hscroll; break;
        case 27: result.f = e.dx; break;
        case 28: result.f = e.dy; break;
        }
    } else if (method == "getAction") result.i = e.action;
    else if (method == "getEventTime") result.j = e.time;
    else if (method == "getDownTime") result.j = e.down;
    else if (method == "getSource") result.i = e.source;
    else if (method == "getDeviceId") result.i = e.device;
    else if (method == "getMetaState") result.i = e.meta;
    else if (method == "getFlags") result.i = e.flags;
    else if (!e.motion) {
        if (method == "getKeyCode") result.i = e.code;
        else if (method == "getScanCode") result.i = e.scan;
        else if (method == "getModifiers") result.i = e.meta & 0x770ff;
        else if (method == "getUnicodeChar") result.i = e.unicode;
        else if (method == "getRepeatCount") result.i = e.repeat;
        else return false;
    } else {
        const auto& m = *e.motion;
        if (method == "getActionButton") result.i = e.action_button;
        else if (method == "getButtonState") result.i = m.buttons;
        else if (method == "getActionMasked") result.i = e.action & 0xff;
        else if (method == "getActionIndex") result.i = e.action >> 8;
        else if (method == "getPointerCount") result.i = m.count;
        else if (method == "getHistorySize" || method == "getClassification" ||
                 method == "getEdgeFlags") result.i = 0;
        else if (method == "getXPrecision" || method == "getYPrecision") result.f = 1.f;
        else {
            const int index = args && std::strncmp(signature, "(I)", 3) == 0 ? args[0].i : 0;
            if (index < 0 || index >= m.count) return false;
            const auto& p = m.points[index];
            if (method == "getPointerId") result.i = p.id;
            else if (method == "getToolType") result.i = e.source == Mouse ? 3 : 1;
            else if (method == "getX" || method == "getRawX") result.f = m.position(index).x;
            else if (method == "getY" || method == "getRawY") result.f = m.position(index).y;
            else if (method == "getPressure") result.f = p.pressure;
            else return false;
        }
    }
    return true;
}
