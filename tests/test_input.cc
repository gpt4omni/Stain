// Synthetic SDL events and GameActivity receivers. No display or devices needed.
#include "input.h"
#include "display.h"
#include "jni_vm.h"
#include <SDL3/SDL.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string_view>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d failed %s\n", __FILE__, __LINE__, #expr); \
    std::abort(); \
} } while (false)

namespace {
_jobject activity, key, motion;
int objects;
constexpr jlong handle = 0x123456789L;
StainWindowSize window{1280, 720, 2.f, 2.f};

jvalue get(jobject obj, const char* name, const char* signature = "()I", int a = 0, int b = 0) {
    jvalue value{}, args[] = {{.i = a}, {.i = b}};
    CHECK(stain_input_call(obj, name, signature, args, value));
    return value;
}

int calls;
jlong start;
template<int action>
jboolean on_key(JNIEnv*, jobject obj, jlong code, jobject e) {
    CHECK(obj == &activity && code == handle && e == &key);
    CHECK(get(e, "getDeviceId").i == 1 && get(e, "getSource").i == 0x101);
    CHECK(get(e, "getAction").i == action);
    auto time = get(e, "getEventTime", "()J").j;
    if (!calls) {
        start = time;
        CHECK(get(e, "getMetaState").i == 0x200041 && get(e, "getModifiers").i == 0x41);
        CHECK(get(e, "getUnicodeChar").i == 'W' && get(e, "getScanCode").i == 17);
    }
    CHECK(time == start + 10 * calls);
    CHECK(get(e, "getDownTime", "()J").j == start + (calls < 4 ? 0 : 40));
    CHECK(get(e, "getKeyCode").i == (calls < 4 ? 51 : 111));
    CHECK(get(e, "getRepeatCount").i == (calls < 3 ? calls : 0));
    CHECK(get(e, "getFlags").i == (calls == 5 ? 0x20 : 0));
    CHECK(action == (calls == 3 || calls == 5));
    ++calls;
    return true;
}

struct Sample {
    int source, action, button, buttons, count, first_id, tool;
    jlong time, down;
    float x, y, dx, dy, sx, sy, pressure;
} sample;
int motions;
jboolean on_motion(JNIEnv*, jobject obj, jlong code, jobject e, jint count, jint history,
                    jint device, jint source, jint action, jlong time, jlong down, jint flags,
                    jint meta, jint button, jint buttons, jint classification, jint edges,
                    jfloat px, jfloat py) {
    CHECK(obj == &activity && code == handle && e == &motion);
    CHECK(history == 0 && flags == 0 && classification == 0 && edges == 0 && px == 1 && py == 1);
    CHECK(device == get(e, "getDeviceId").i && source == get(e, "getSource").i);
    CHECK(count == get(e, "getPointerCount").i && count >= 1 && count <= 8);
    CHECK(meta == get(e, "getMetaState").i && action == get(e, "getAction").i);
    CHECK(button == get(e, "getActionButton").i && buttons == get(e, "getButtonState").i);
    CHECK(time == get(e, "getEventTime", "()J").j && down == get(e, "getDownTime", "()J").j);
    auto axis = [e](int n, int i = 0) { return get(e, "getAxisValue", "(II)F", n, i).f; };
    unsigned ids = 0;
    for (int i = 0; i < count; ++i) {
        int id = get(e, "getPointerId", "(I)I", i).i;
        CHECK(id >= 0 && id < 8 && !(ids & (1u << id)));
        ids |= 1u << id;
        CHECK(axis(0, i) == get(e, "getRawX", "(I)F", i).f);
        CHECK(axis(1, i) == get(e, "getRawY", "(I)F", i).f);
        CHECK(axis(0, i) == get(e, "getX", "(I)F", i).f);
        CHECK(axis(1, i) == get(e, "getY", "(I)F", i).f);
    }
    sample = {source, action, button, buttons, count, get(e, "getPointerId", "(I)I").i,
        get(e, "getToolType", "(I)I").i, time, down,
        axis(0), axis(1), axis(27), axis(28), axis(10), axis(9), axis(2)};
    ++motions;
    return true;
}

void send(SDL_Event& e, SDL_EventType type, const StainDirectInput* direct = nullptr,
          bool ime_consumed = false) {
    static Uint64 now;
    e.common.timestamp = now += 10000000;
    e.type = type;
    stain_direct_input(e, &activity, handle, direct, ime_consumed);
    jvalue v{};
    CHECK(!stain_input_call(&key, "getKeyCode", "()I", nullptr, v));
    CHECK(!stain_input_call(&motion, "getAction", "()I", nullptr, v));
}

void keyboard() {
    SDL_Event e{};
    e.key.scancode = SDL_SCANCODE_W;
    e.key.raw = 17;
    e.key.mod = SDL_KMOD_LSHIFT | SDL_KMOD_NUM;
    send(e, SDL_EVENT_KEY_DOWN);
    e.key.repeat = true;
    send(e, SDL_EVENT_KEY_DOWN);
    send(e, SDL_EVENT_KEY_DOWN);
    e.key.mod = 0;
    e.key.repeat = false;
    send(e, SDL_EVENT_KEY_UP);
    e.key.scancode = SDL_SCANCODE_ESCAPE;
    send(e, SDL_EVENT_KEY_DOWN);
    send(e, SDL_EVENT_WINDOW_FOCUS_LOST);
    send(e, SDL_EVENT_KEY_UP);
    CHECK(calls == 6);
}

void mouse() {
    SDL_Event e{};
    e.motion.windowID = 1;
    e.motion.x = 12.5f;
    e.motion.y = 24.f;
    e.motion.xrel = 1.5f;
    e.motion.yrel = -2;
    send(e, SDL_EVENT_MOUSE_MOTION);
    CHECK(motions == 1 && sample.action == 7 && sample.source == 0x2002);
    CHECK(sample.x == 25 && sample.y == 48 && sample.tool == 3);
    CHECK(sample.dx == 3 && sample.dy == -4);
    e.motion.which = SDL_TOUCH_MOUSEID;
    send(e, SDL_EVENT_MOUSE_MOTION);
    CHECK(motions == 1);
    e = {};
    e.button.button = SDL_BUTTON_RIGHT;
    send(e, SDL_EVENT_MOUSE_BUTTON_DOWN);
    CHECK(motions == 3 && sample.pressure == 1);
    CHECK(sample.action == 11 && sample.button == 2 && sample.buttons == 2);
    e.button.button = SDL_BUTTON_MIDDLE;
    send(e, SDL_EVENT_MOUSE_BUTTON_DOWN);
    CHECK(sample.button == 4 && sample.buttons == 6);
    send(e, SDL_EVENT_MOUSE_BUTTON_UP);
    CHECK(sample.action == 12 && sample.buttons == 2);
    e.button.button = SDL_BUTTON_RIGHT;
    send(e, SDL_EVENT_MOUSE_BUTTON_UP);
    CHECK(motions == 7 && sample.action == 1 && !sample.buttons);
    CHECK(sample.time == sample.down + 30);
    e = {};
    e.wheel.direction = SDL_MOUSEWHEEL_FLIPPED;
    e.wheel.x = 0.25f;
    e.wheel.y = -2;
    send(e, SDL_EVENT_MOUSE_WHEEL);
    CHECK(sample.action == 8 && sample.sx == -0.25f && sample.sy == 2);
}

void fingers() {
    motions = 0;
    SDL_Event e{};
    e.tfinger.windowID = 1;
    e.tfinger.touchID = 123;
    e.tfinger.fingerID = 5;
    e.tfinger.x = .5f;
    e.tfinger.y = .25f;
    e.tfinger.pressure = .75f;
    send(e, SDL_EVENT_FINGER_DOWN);
    CHECK(sample.source == 0x1002 && sample.tool == 1 && sample.action == 0);
    CHECK(sample.x == 640 && sample.y == 180 && sample.pressure == .75f);
    e.tfinger.fingerID = 9;
    e.tfinger.x = .75f;
    e.tfinger.y = .5f;
    // The MotionEvent path stays in pixels, even with a non-unit density.
    window = {637, 496, 1, 1, 1.f / .75f};
    send(e, SDL_EVENT_FINGER_DOWN);
    CHECK(sample.count == 2 && sample.action == 0x105);
    CHECK(sample.x == 318.5f && sample.y == 124); // stationary finger
    window = {1100, 716, 1, 1};
    send(e, SDL_EVENT_FINGER_MOTION);
    CHECK(sample.x == 550 && sample.y == 179);
    e.tfinger.fingerID = 5;
    send(e, SDL_EVENT_FINGER_UP);
    CHECK(sample.action == 6 && sample.count == 2);
    e.tfinger.fingerID = 9;
    send(e, SDL_EVENT_FINGER_MOTION);
    CHECK(sample.first_id == 1 && sample.action == 2 && sample.down == sample.time - 40);
    CHECK(sample.x == 825 && sample.y == 358);
    for (int i = 0; i < 10; ++i) {
        e.tfinger.fingerID = i + 10;
        send(e, SDL_EVENT_FINGER_DOWN);
    }
    CHECK(motions == 12 && sample.count == 8);
    window = {1280, 720, 2, 2};
    send(e, SDL_EVENT_WINDOW_FOCUS_LOST);
    CHECK(sample.action == 3 && sample.x == 960 && sample.y == 360);
    e.tfinger.touchID = SDL_MOUSE_TOUCHID;
    send(e, SDL_EVENT_FINGER_DOWN);
    CHECK(motions == 13);
}

void pointer_resize() {
    // Rounded drawable sizes on a fractional scale display. SDL can deliver
    // a drag before the raw resize event, with the new transform available.
    const StainWindowSize tiled{637, 496, 637.f / 510, 496.f / 397};
    const StainWindowSize floating{1100, 716, 1100.f / 880, 716.f / 573};
    const StainDirectInput api{
        nullptr, nullptr,
        [](JNIEnv*, jclass, float x, float y, float dx, float dy) {
            sample.x = x;
            sample.y = y;
            sample.dx = dx;
            sample.dy = dy;
        },
        [](JNIEnv*, jclass, float x, float y, jboolean down, jint button) {
            CHECK(button == 0);
            sample.x = x;
            sample.y = y;
            sample.buttons = down;
        },
        [](JNIEnv*, jclass, float x, float y, float distance) {
            sample.x = x;
            sample.y = y;
            sample.sy = distance;
        },
        nullptr
    };
    auto near = [](float value, float expected) { return std::abs(value - expected) < .0002f; };
    for (bool direct : {false, true}) {
        const auto* path = direct ? &api : nullptr;
        window = tiled;
        SDL_Event e{};
        e.button.windowID = 1;
        e.button.button = SDL_BUTTON_LEFT;
        e.button.x = 255;
        e.button.y = 198.5f;
        send(e, SDL_EVENT_MOUSE_BUTTON_DOWN, path);
        CHECK(sample.buttons == 1 && near(sample.x, 318.5f) && near(sample.y, 248));

        // With native density, each axis maps directly to render pixels.
        window = {478, 372, 478.f / 637, 372.f / 496};
        e = {};
        e.motion.windowID = 1;
        e.motion.x = 636.5f;
        e.motion.y = 495.5f;
        send(e, SDL_EVENT_MOUSE_MOTION, path);
        CHECK(near(sample.x, 478 - 239.f / 637) && sample.y == 371.625f);
        CHECK(sample.dx == 0 && sample.dy == 0);

        window = floating;
        e.motion.x = -4;
        e.motion.y = 574;
        e.motion.xrel = 2.5f;
        e.motion.yrel = -14.25f;
        send(e, SDL_EVENT_MOUSE_MOTION, path);
        CHECK(sample.x == -5 && near(sample.y, 716 + 716.f / 573));
        CHECK(sample.dx == 3.125f && near(sample.dy, -14.25f * 716 / 573));
        e = {};
        e.wheel.windowID = 1;
        e.wheel.mouse_x = 440;
        e.wheel.mouse_y = 286.5f;
        e.wheel.y = .25f;
        send(e, SDL_EVENT_MOUSE_WHEEL, path);
        CHECK(sample.x == 550 && near(sample.y, 358) && sample.sy == .25f);

        window = tiled;
        send(e, SDL_EVENT_WINDOW_HIDDEN, path);
        CHECK(direct ? !sample.buttons : sample.action == 3);
        CHECK(near(sample.x, 440.f * 637 / 510) && near(sample.y, 286.5f * 496 / 397));

        // At 75% render scale the engine expects dp while GameActivity's
        // MotionEvent uses render pixels. A held gesture stays on its path.
        window = {478, 372, 478.f / 637, 372.f / 496, 1.f / .75f};
        const float units = direct ? .75f : 1.f;
        const float x = 318.f * 478 / 637 / units;
        const float y = 381.f * 372 / 496 / units;
        e = {};
        e.button.windowID = 1;
        e.button.button = SDL_BUTTON_LEFT;
        e.button.x = 318;
        e.button.y = 381;
        send(e, SDL_EVENT_MOUSE_BUTTON_DOWN, path);
        CHECK(sample.buttons && near(sample.x, x) && near(sample.y, y));
        e = {};
        e.motion.windowID = 1;
        e.motion.x = 318;
        e.motion.y = 381;
        e.motion.xrel = -1.25f;
        e.motion.yrel = 3.75f;
        send(e, SDL_EVENT_MOUSE_MOTION, &api);
        CHECK(near(sample.x, x) && near(sample.y, y));
        CHECK(near(sample.dx, -1.25f * 478 / 637 / units));
        CHECK(near(sample.dy, 3.75f * 372 / 496 / units));
        e = {};
        e.wheel.windowID = 1;
        e.wheel.mouse_x = 318;
        e.wheel.mouse_y = 381;
        e.wheel.y = .125f;
        send(e, SDL_EVENT_MOUSE_WHEEL, &api);
        CHECK(near(sample.x, x) && near(sample.y, y) && sample.sy == .125f);
        window = {825, 537, .75f, .75f, 1.f / .75f};
        send(e, SDL_EVENT_WINDOW_FOCUS_LOST, &api);
        CHECK(near(sample.x, 238.5f / units) && near(sample.y, 285.75f / units));
        CHECK(direct ? !sample.buttons : sample.action == 3);
    }
    window = {1280, 720, 2, 2};
}

void direct_events() {
    static _jclass graphics, input;
    static int keys, moves, wheels, buttons;
    static bool pressed, repeated;
    static int unicode, index;
    const StainDirectInput api{
        &graphics, &input,
        [](JNIEnv*, jclass cls, float x, float y, float dx, float dy) {
            CHECK(cls == &input && x == 22 && y == 44 && dx == -3 && dy == 0.5f);
            ++moves;
        },
        [](JNIEnv*, jclass cls, float x, float y, jboolean down, jint button) {
            CHECK(cls == &input && x == 22 && y == 44);
            ++buttons;
            pressed = down;
            index = button;
        },
        [](JNIEnv*, jclass cls, float x, float y, float distance) {
            CHECK(cls == &input && x == 22 && y == 44 && distance == -2);
            ++wheels;
        },
        [](JNIEnv*, jclass cls, jboolean down, jint code, jint ch, jboolean repeat) {
            CHECK(cls == &graphics && code == 51);
            ++keys;
            pressed = down;
            repeated = repeat;
            unicode = ch;
        }
    };
    SDL_Event e{};
    e.key.scancode = SDL_SCANCODE_W;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    CHECK(keys == 1 && pressed && !repeated && unicode == 'w');
    e.key.repeat = true;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    CHECK(keys == 2 && pressed && repeated);
    send(e, SDL_EVENT_KEY_DOWN, &api, true);
    send(e, SDL_EVENT_KEY_UP, &api, true);
    CHECK(keys == 3 && !pressed && !repeated && !unicode);

    // A key pressed while editing must not leak to gameplay after blur.
    e.key.repeat = false;
    send(e, SDL_EVENT_KEY_DOWN, &api, true);
    e.key.repeat = true;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    send(e, SDL_EVENT_KEY_UP, &api);
    CHECK(keys == 3);
    e.key.repeat = false;
    send(e, SDL_EVENT_KEY_DOWN, &api);

    e = {};
    e.motion.windowID = 1;
    e.motion.x = 11;
    e.motion.y = 22;
    e.motion.xrel = -1.5f;
    e.motion.yrel = .25f;
    send(e, SDL_EVENT_MOUSE_MOTION, &api);
    CHECK(moves == 1);
    e = {};
    e.wheel.windowID = 1;
    e.wheel.mouse_x = 11;
    e.wheel.mouse_y = 22;
    e.wheel.direction = SDL_MOUSEWHEEL_FLIPPED;
    e.wheel.y = 2;
    send(e, SDL_EVENT_MOUSE_WHEEL, &api);
    CHECK(wheels == 1);
    e = {};
    e.button.windowID = 1;
    e.button.x = 11;
    e.button.y = 22;
    e.button.button = SDL_BUTTON_X1;
    send(e, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    CHECK(buttons == 0);
    e.button.button = SDL_BUTTON_LEFT;
    send(e, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    CHECK(buttons == 1 && pressed && index == 0);
    e.button.button = SDL_BUTTON_RIGHT;
    send(e, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    CHECK(buttons == 2 && pressed && index == 1);
    e.button.button = SDL_BUTTON_MIDDLE;
    send(e, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    CHECK(buttons == 3 && pressed && index == 2);
    send(e, SDL_EVENT_WINDOW_FOCUS_LOST, &api);
    CHECK(buttons == 6 && !pressed && keys == 5 && !unicode);
    send(e, SDL_EVENT_MOUSE_BUTTON_UP, &api);
    CHECK(buttons == 6);

    // A gesture started on GameActivity finishes there after engine startup.
    send(e, SDL_EVENT_MOUSE_BUTTON_DOWN);
    send(e, SDL_EVENT_MOUSE_BUTTON_UP, &api);
    CHECK(buttons == 6 && sample.action == 1 && !sample.buttons);
}
} // namespace

JNIEnv* stain_env() { return nullptr; }
jobject stain_object(const char* cls) {
    ++objects;
    if (std::string_view(cls) == "android/view/KeyEvent") return &key;
    CHECK(std::string_view(cls) == "android/view/MotionEvent");
    return &motion;
}
void* stain_native(const char* cls, const char* name, const char* sig) {
    bool base = std::string_view(cls) == "com/google/androidgamesdk/GameActivity";
    if (std::string_view(name) == "onTouchEventNative") {
        if (base) return nullptr;
        CHECK(std::string_view(cls) == "com/roblox/client/startup/MainGameActivity");
        CHECK(std::string_view(sig) == "(JLandroid/view/MotionEvent;IIIIIJJIIIIIIFF)Z");
        return reinterpret_cast<void*>(on_motion);
    }
    CHECK(base);
    CHECK(std::string_view(sig) == "(JLandroid/view/KeyEvent;)Z");
    if (std::string_view(name) == "onKeyDownNative") return reinterpret_cast<void*>(on_key<0>);
    CHECK(std::string_view(name) == "onKeyUpNative");
    return reinterpret_cast<void*>(on_key<1>);
}

StainWindowSize stain_window_size() { return window; }
SDL_Keycode SDL_GetKeyFromScancode(SDL_Scancode sc, SDL_Keymod mod, bool) {
    return sc == SDL_SCANCODE_W ? ((mod & SDL_KMOD_SHIFT) ? 'W' : 'w') : SDLK_ESCAPE;
}

int main() {
    keyboard();
    mouse();
    fingers();
    pointer_resize();
    direct_events();
    CHECK(objects == 2);
}
