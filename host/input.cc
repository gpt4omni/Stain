#include "input.h"
#include "display.h"
#include "jni_vm.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <bit>
#include <ctime>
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
    return (origin + jlong(timestamp ? timestamp : SDL_GetTicksNS())) / 1000000;
}

// Physical positions for game controls. Printable characters are resolved
// separately through the active SDL keyboard layout.
jint keycode(SDL_Scancode sc) {
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) return 29 + (sc - SDL_SCANCODE_A);
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return 8 + (sc - SDL_SCANCODE_1);
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) return 131 + (sc - SDL_SCANCODE_F1);
    if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_9) return 145 + (sc - SDL_SCANCODE_KP_1);
    switch (sc) {
    case SDL_SCANCODE_AC_BACK: return 4;
    case SDL_SCANCODE_0: return 7;
    case SDL_SCANCODE_UP: return 19;
    case SDL_SCANCODE_DOWN: return 20;
    case SDL_SCANCODE_LEFT: return 21;
    case SDL_SCANCODE_RIGHT: return 22;
    case SDL_SCANCODE_COMMA: return 55;
    case SDL_SCANCODE_PERIOD: return 56;
    case SDL_SCANCODE_LALT: return 57;
    case SDL_SCANCODE_RALT: return 58;
    case SDL_SCANCODE_LSHIFT: return 59;
    case SDL_SCANCODE_RSHIFT: return 60;
    case SDL_SCANCODE_TAB: return 61;
    case SDL_SCANCODE_SPACE: return 62;
    case SDL_SCANCODE_RETURN: return 66;
    case SDL_SCANCODE_BACKSPACE: return 67;
    case SDL_SCANCODE_GRAVE: return 68;
    case SDL_SCANCODE_MINUS: return 69;
    case SDL_SCANCODE_EQUALS: return 70;
    case SDL_SCANCODE_LEFTBRACKET: return 71;
    case SDL_SCANCODE_RIGHTBRACKET: return 72;
    case SDL_SCANCODE_NONUSBACKSLASH:
    case SDL_SCANCODE_BACKSLASH: return 73;
    case SDL_SCANCODE_SEMICOLON: return 74;
    case SDL_SCANCODE_APOSTROPHE: return 75;
    case SDL_SCANCODE_SLASH: return 76;
    case SDL_SCANCODE_APPLICATION: return 82;
    case SDL_SCANCODE_PAGEUP: return 92;
    case SDL_SCANCODE_PAGEDOWN: return 93;
    case SDL_SCANCODE_ESCAPE: return 111;
    case SDL_SCANCODE_DELETE: return 112;
    case SDL_SCANCODE_LCTRL: return 113;
    case SDL_SCANCODE_RCTRL: return 114;
    case SDL_SCANCODE_CAPSLOCK: return 115;
    case SDL_SCANCODE_SCROLLLOCK: return 116;
    case SDL_SCANCODE_LGUI: return 117;
    case SDL_SCANCODE_RGUI: return 118;
    case SDL_SCANCODE_PRINTSCREEN: return 120;
    case SDL_SCANCODE_PAUSE: return 121;
    case SDL_SCANCODE_HOME: return 122;
    case SDL_SCANCODE_END: return 123;
    case SDL_SCANCODE_INSERT: return 124;
    case SDL_SCANCODE_NUMLOCKCLEAR: return 143;
    case SDL_SCANCODE_KP_0: return 144;
    case SDL_SCANCODE_KP_DIVIDE: return 154;
    case SDL_SCANCODE_KP_MULTIPLY: return 155;
    case SDL_SCANCODE_KP_MINUS: return 156;
    case SDL_SCANCODE_KP_PLUS: return 157;
    case SDL_SCANCODE_KP_PERIOD: return 158;
    case SDL_SCANCODE_KP_ENTER: return 160;
    case SDL_SCANCODE_KP_EQUALS: return 161;
    default: return 0;
    }
}

jint meta_state(SDL_Keymod mod) {
    jint meta = 0;
    if (mod & SDL_KMOD_LSHIFT) meta |= 0x41;
    if (mod & SDL_KMOD_RSHIFT) meta |= 0x81;
    if (mod & SDL_KMOD_LALT) meta |= 0x12;
    if (mod & SDL_KMOD_RALT) meta |= 0x22;
    if (mod & SDL_KMOD_LCTRL) meta |= 0x3000;
    if (mod & SDL_KMOD_RCTRL) meta |= 0x5000;
    if (mod & SDL_KMOD_LGUI) meta |= 0x30000;
    if (mod & SDL_KMOD_RGUI) meta |= 0x50000;
    if (mod & SDL_KMOD_CAPS) meta |= 0x100000;
    if (mod & SDL_KMOD_NUM) meta |= 0x200000;
    if (mod & SDL_KMOD_SCROLL) meta |= 0x400000;
    return meta;
}

struct HeldKey {
    bool held, direct;
    jint scan, repeats;
    jlong down;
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
    std::array<Pointer, 8> points; // GameActivity's default pointer limit
    SDL_FPoint scale;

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

// No JNI allocation per event. An event is readable only during its callback.
thread_local const Event* current;
thread_local HeldKey keys[SDL_SCANCODE_COUNT];
thread_local jint modifiers;
thread_local Motion mouse, touch;
thread_local bool mouse_direct;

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
    jlong time;
    const StainDirectInput* direct;

    // A gesture that began before engine initialization finishes on its
    // original path, including the last button release.
    const StainDirectInput* pointer() const {
        if (mouse.buttons && !mouse_direct) return nullptr;
        return direct && direct->move && direct->button && direct->wheel ? direct : nullptr;
    }

    void key(SDL_Scancode sc, bool down, jint unicode, bool canceled = false) const {
        auto& k = keys[sc];
        if (k.direct && direct && direct->key) {
            direct->key(stain_env(), direct->graphics, down, keycode(sc), unicode,
                        down && k.repeats != 0);
            return;
        }
        static auto press = reinterpret_cast<KeyCallback>(
            native("onKeyDownNative", key_signature));
        static auto release = reinterpret_cast<KeyCallback>(
            native("onKeyUpNative", key_signature));
        static jobject object = stain_object("android/view/KeyEvent");
        auto callback = down ? press : release;
        if (!callback) return;
        Event e{object, Keyboard, 1, down ? Down : Up, modifiers, time, k.down,
                keycode(sc), k.scan, down ? k.repeats : 0, unicode, canceled ? 0x20 : 0};
        current = &e;
        callback(stain_env(), activity, handle, object);
        current = nullptr;
    }

    void motion(const Motion& state, jint action, jint button = 0,
                float dx = 0, float dy = 0, float sx = 0, float sy = 0) const {
        static auto callback = reinterpret_cast<MotionCallback>(
            native("onTouchEventNative", motion_signature));
        static jobject object = stain_object("android/view/MotionEvent");
        if (!callback) return;
        bool is_mouse = &state == &mouse;
        Event e{object, is_mouse ? Mouse : Touchscreen, is_mouse ? 2 : 3,
                action, modifiers, time, state.down};
        e.motion = &state;
        e.action_button = button;
        e.dx = dx;
        e.dy = dy;
        e.hscroll = sx;
        e.vscroll = sy;
        current = &e;
        callback(stain_env(), activity, handle, object, state.count, 0,
                 e.device, e.source, action, time, e.down, 0, modifiers,
                 button, state.buttons, 0, 0, 1.f, 1.f);
        current = nullptr;
    }
};

void keyboard(const Target& target, const SDL_KeyboardEvent& e, bool ime_consumed) {
    modifiers = meta_state(e.mod);
    if (!keycode(e.scancode)) return;
    auto& key = keys[e.scancode];
    bool down = e.type == SDL_EVENT_KEY_DOWN;
    if (!down && !key.held) return;
    if (down) {
        if (ime_consumed || (e.repeat && !key.held)) return;
        if (key.held) ++key.repeats;
        else key = {true, target.direct && target.direct->key, e.raw, 0, target.time};
    }

    SDL_Keycode ch = SDL_GetKeyFromScancode(e.scancode, e.mod, false);
    if (ch == SDLK_UNKNOWN) ch = e.key;
    if (ch == SDLK_RETURN || ch == SDLK_KP_ENTER) ch = '\n';
    if (ch > 0x10ffff || ch == SDLK_DELETE || (ch < ' ' && ch != '\n' && ch != '\t')) ch = 0;
    target.key(e.scancode, down, ime_consumed ? 0 : ch);
    if (!down) key = {};
}

SDL_FPoint mouse_scale(bool direct) {
    const auto size = stain_window_size();
    // Direct engine callbacks use density-independent units. Android
    // MotionEvent coordinates (including touch) remain surface pixels.
    const float factor = direct ? size.dp_per_pixel : 1.f;
    return {size.scale_x * factor, size.scale_y * factor};
}

SDL_FPoint touch_scale() {
    const auto size = stain_window_size();
    return {float(size.pixel_width), float(size.pixel_height)};
}

void mouse_position(float x, float y, bool direct) {
    mouse.count = 1;
    mouse.scale = mouse_scale(direct);
    mouse.points[0] = {0, x, y, mouse.buttons ? 1.f : 0.f, 0, 0};
}

void mouse_button(const Target& target, const SDL_MouseButtonEvent& e) {
    if (e.which == SDL_TOUCH_MOUSEID) return;
    constexpr jint bits[] = {0, 1, 4, 2, 8, 16}; // SDL middle and right are reversed
    if (!e.button || e.button >= std::size(bits)) return;
    const jint button = bits[e.button];
    const auto* direct = target.pointer();
    if (direct && button > 4) return; // direct API has left, right and middle only
    bool down = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
    if (down == bool(mouse.buttons & button)) return;
    bool first = !mouse.buttons;
    if (first) {
        mouse.down = target.time;
        mouse_direct = direct != nullptr;
    }
    if (down) mouse.buttons |= button;
    else mouse.buttons &= ~button;
    mouse_position(e.x, e.y, direct != nullptr);
    if (direct) {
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

void finger(const Target& target, const SDL_TouchFingerEvent& e) {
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
        if (!touch.count) touch.down = target.time;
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

void stain_direct_input(const SDL_Event& event, jobject activity, jlong handle,
                        const StainDirectInput* direct, bool ime_consumed) {
    Target target{activity, handle, uptime(event.common.timestamp), direct};
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        keyboard(target, event.key, ime_consumed);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        mouse_button(target, event.button);
        break;
    case SDL_EVENT_MOUSE_MOTION: {
        const auto& m = event.motion;
        if (m.which == SDL_TOUCH_MOUSEID) return;
        const auto* api = target.pointer();
        mouse_position(m.x, m.y, api != nullptr);
        // Captured drags may leave the window. Preserve SDL's signed deltas
        // independently of changes to the absolute position or surface size.
        const float dx = m.xrel * mouse.scale.x, dy = m.yrel * mouse.scale.y;
        if (api) {
            const auto p = mouse.position(0);
            api->move(stain_env(), api->input, p.x, p.y, dx, dy);
            return;
        }
        target.motion(mouse, mouse.buttons ? Move : HoverMove, 0, dx, dy);
        break;
    }
    case SDL_EVENT_MOUSE_WHEEL: {
        const auto& w = event.wheel;
        if (w.which == SDL_TOUCH_MOUSEID) return;
        float sign = w.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.f : 1.f;
        const auto* api = target.pointer();
        mouse_position(w.mouse_x, w.mouse_y, api != nullptr);
        if (api) {
            const auto p = mouse.position(0);
            if (w.y) api->wheel(stain_env(), api->input, p.x, p.y, w.y * sign);
            return;
        }
        target.motion(mouse, Scroll, 0, 0, 0, w.x * sign, w.y * sign);
        break;
    }
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_CANCELED:
        finger(target, event.tfinger);
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_DESTROYED:
        modifiers = 0;
        for (int i = 0; i < SDL_SCANCODE_COUNT; ++i) {
            if (keys[i].held) target.key(SDL_Scancode(i), false, 0, true);
            keys[i] = {};
        }
        if (mouse.buttons) {
            const auto* api = target.pointer();
            mouse.scale = mouse_scale(api != nullptr);
            if (api) {
                const auto p = mouse.position(0);
                for (int button = 0; button < 3; ++button)
                    if (mouse.buttons & (1 << button))
                        api->button(stain_env(), api->input, p.x, p.y, JNI_FALSE, button);
            } else target.motion(mouse, Cancel);
        }
        if (touch.count) {
            touch.scale = touch_scale();
            target.motion(touch, Cancel);
        }
        mouse = touch = {};
        break;
    }
}

bool stain_input_call(jobject receiver, const char* name, const char* signature,
                      const jvalue* args, jvalue& result) {
    if (!current || receiver != current->object) return false;
    const auto& e = *current;
    std::string_view method(name), sig(signature);
    result = {};
    if (method == "getAction") result.i = e.action;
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
            bool axis = method == "getAxisValue";
            int index = 0;
            if (args && axis && sig == "(II)F") index = args[1].i;
            if (args && !axis && sig.starts_with("(I)")) index = args[0].i;
            if (index < 0 || index >= m.count) return false;
            const auto& p = m.points[index];
            if (method == "getPointerId") result.i = p.id;
            else if (method == "getToolType") result.i = e.source == Mouse ? 3 : 1;
            else if (method == "getX" || method == "getRawX") result.f = m.position(index).x;
            else if (method == "getY" || method == "getRawY") result.f = m.position(index).y;
            else if (method == "getPressure") result.f = p.pressure;
            else if (axis && args) {
                switch (args[0].i) {
                case 0: result.f = m.position(index).x; break;
                case 1: result.f = m.position(index).y; break;
                case 2: result.f = p.pressure; break;
                case 9: result.f = e.vscroll; break;
                case 10: result.f = e.hscroll; break;
                case 27: result.f = e.dx; break;
                case 28: result.f = e.dy; break;
                }
            } else return false;
        }
    }
    return true;
}
