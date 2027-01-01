// Synthetic SDL events and GameActivity receivers. No display or devices needed.
#include "input.h"
#include "ime.h"
#include "join.h"
#include "display.h"
#include "jni_vm.h"
#include <SDL3/SDL.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d failed %s\n", __FILE__, __LINE__, #expr); \
    std::abort(); \
} } while (false)

namespace {
_jobject activity, key, motion;
int objects, tick_reads;
constexpr jlong handle = 0x123456789L;
StainWindowSize window{1280, 720, 2.f, 2.f};
SDL_Window* const main_window = reinterpret_cast<SDL_Window*>(&window);
bool focused, auxiliary_focus, relative, reject_capture;
SDL_Window* const auxiliary_window = reinterpret_cast<SDL_Window*>(&auxiliary_focus);
SDL_MouseButtonFlags mouse_state;
SDL_FPoint restored;
int warps;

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
    if (calls >= 6) {
        CHECK(calls < 8 && action == calls - 6);
        CHECK(get(e, "getScanCode").i == 33 && get(e, "getKeyCode").i == 34);
        CHECK(!get(e, "getRepeatCount").i && !get(e, "getFlags").i);
        if (!action) start = time;
        CHECK(get(e, "getDownTime", "()J").j == start && time == start + 1010 * action);
        ++calls;
        return true;
    }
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
int motions, motion_meta;
void (*inspect_motion)(jobject){};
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
    motion_meta = meta;
    if (inspect_motion) inspect_motion(e);
    ++motions;
    return true;
}

void send(SDL_Event& e, SDL_EventType type, const StainDirectInput* direct = nullptr,
          bool ime_consumed = false, Uint64 timestamp = 0) {
    static Uint64 now;
    e.common.timestamp = timestamp ? timestamp : (now += 10000000);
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
    // A key pressed during bootstrap keeps its Android repeat count and
    // down time even if the direct callbacks become available mid-hold.
    StainDirectInput api{};
    api.key = [](JNIEnv*, jclass, jboolean, jint, jint, jboolean) { CHECK(false); };
    e.key.repeat = true;
    send(e, SDL_EVENT_KEY_DOWN);
    send(e, SDL_EVENT_KEY_DOWN, &api);
    e.key.mod = 0;
    e.key.repeat = false;
    send(e, SDL_EVENT_KEY_UP, &api);
    e.key.scancode = SDL_SCANCODE_ESCAPE;
    send(e, SDL_EVENT_KEY_DOWN);
    send(e, SDL_EVENT_WINDOW_FOCUS_LOST);
    send(e, SDL_EVENT_KEY_UP);
    CHECK(calls == 6);

    // GameActivity also supplies gameplay keys if the direct key callback
    // is unavailable. The entire hold gets a single down and up.
    api.key = nullptr;
    e.key.scancode = SDL_SCANCODE_F;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    for (int i = 0; i < 100; ++i) {
        e.key.repeat = i != 0;
        send(e, SDL_EVENT_KEY_DOWN, &api);
    }
    e.key.repeat = false;
    send(e, SDL_EVENT_KEY_UP, &api);
    CHECK(calls == 8);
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
    e.wheel.x = 0.25f;
    e.wheel.y = -2;
    for (auto direction : {SDL_MOUSEWHEEL_NORMAL, SDL_MOUSEWHEEL_FLIPPED}) {
        e.wheel.direction = direction;
        auto before = motions;
        send(e, SDL_EVENT_MOUSE_WHEEL);
        CHECK(motions == before + 1 && sample.action == 8 && sample.sx == .25f && sample.sy == -2);
    }
    // Ignore an invalid axis while retaining any useful scroll on the other.
    int before = motions;
    e.wheel.y = NAN;
    send(e, SDL_EVENT_MOUSE_WHEEL);
    CHECK(motions == before + 1 && sample.sx == .25f && !sample.sy);
    e.wheel.x = INFINITY;
    send(e, SDL_EVENT_MOUSE_WHEEL);
    CHECK(motions == before + 1);
    e.wheel.y = -.125f;
    send(e, SDL_EVENT_MOUSE_WHEEL);
    CHECK(motions == before + 2 && !sample.sx && sample.sy == -.125f);

    // Only losing the last button cancels the whole GameActivity gesture.
    e = {};
    e.button.button = SDL_BUTTON_X1;
    send(e, SDL_EVENT_MOUSE_BUTTON_DOWN);
    e.button.button = SDL_BUTTON_MIDDLE;
    send(e, SDL_EVENT_MOUSE_BUTTON_DOWN);
    SDL_Event unplug{};
    unplug.mdevice.which = 7;
    mouse_state = SDL_BUTTON_X1MASK;
    send(unplug, SDL_EVENT_MOUSE_REMOVED);
    CHECK(sample.action == 12 && sample.button == 4 && sample.buttons == 8);
    unplug.mdevice.which = 8;
    mouse_state = 0;
    send(unplug, SDL_EVENT_MOUSE_REMOVED);
    CHECK(sample.action == 3);
    e.button.button = SDL_BUTTON_X1;
    send(e, SDL_EVENT_MOUSE_BUTTON_UP);
    CHECK(sample.action == 3);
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
    // A fixed render target may be stretched to a different aspect ratio.
    // Touch coordinates are already normalized on each axis.
    window = {1280, 720, .5f, .75f};
    send(e, SDL_EVENT_FINGER_MOTION);
    CHECK(sample.x == 640 && sample.y == 180);
    window = {1100, 716, 1, 1};
    e.tfinger.fingerID = 5;
    send(e, SDL_EVENT_FINGER_UP);
    CHECK(sample.action == 6 && sample.count == 2);
    e.tfinger.fingerID = 9;
    send(e, SDL_EVENT_FINGER_MOTION);
    CHECK(sample.first_id == 1 && sample.action == 2 && sample.down == sample.time - 50);
    CHECK(sample.x == 825 && sample.y == 358);
    for (int i = 0; i < 10; ++i) {
        e.tfinger.fingerID = i + 10;
        send(e, SDL_EVENT_FINGER_DOWN);
    }
    CHECK(motions == 13 && sample.count == 8);
    window = {1280, 720, 2, 2};
    send(e, SDL_EVENT_WINDOW_FOCUS_LOST);
    CHECK(sample.action == 3 && sample.x == 960 && sample.y == 360);
    e.tfinger.touchID = SDL_MOUSE_TOUCHID;
    send(e, SDL_EVENT_FINGER_DOWN);
    CHECK(motions == 14);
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

        // The same fixed target covers a wide desktop window and then a
        // narrow one. A change to just the window size remaps both axes.
        window = {1280, 720, .5f, .75f};
        e = {};
        e.button.button = SDL_BUTTON_LEFT;
        e.button.x = 1920;
        e.button.y = 240;
        send(e, SDL_EVENT_MOUSE_BUTTON_DOWN, path);
        CHECK(sample.x == 960 && sample.y == 180 && sample.buttons);
        window = {1280, 720, 2.f, 1.5f};
        e = {};
        e.motion.x = 480;
        e.motion.y = 120;
        e.motion.xrel = -3.25f;
        e.motion.yrel = 2.5f;
        send(e, SDL_EVENT_MOUSE_MOTION, path);
        CHECK(sample.x == 960 && sample.y == 180 && sample.dx == -6.5f && sample.dy == 3.75f);
        e = {};
        e.wheel.mouse_x = 480;
        e.wheel.mouse_y = 120;
        e.wheel.y = -.25f;
        send(e, SDL_EVENT_MOUSE_WHEEL, path);
        CHECK(sample.x == 960 && sample.y == 180 && sample.sy == -.25f);
        e = {};
        e.button.button = SDL_BUTTON_LEFT;
        e.button.x = 480;
        e.button.y = 120;
        send(e, SDL_EVENT_MOUSE_BUTTON_UP, path);
        CHECK(sample.x == 960 && sample.y == 180 && !sample.buttons);
    }
    window = {1280, 720, 2, 2};
}

void camera() {
    StainDirectInput api{};
    api.move = [](JNIEnv*, jclass, float x, float y, float dx, float dy) {
        sample.x = x;
        sample.y = y;
        sample.dx = dx;
        sample.dy = dy;
    };
    api.button = [](JNIEnv*, jclass, float x, float y, jboolean down, jint button) {
        sample.x = x;
        sample.y = y;
        sample.buttons = down;
        sample.button = button;
    };
    api.wheel = [](JNIEnv*, jclass, float x, float y, float) {
        sample.x = x;
        sample.y = y;
    };
    SDL_Event button{}, motion{}, wheel{};
    button.button.windowID = motion.motion.windowID = wheel.wheel.windowID = 1;
    button.button.button = SDL_BUTTON_RIGHT;
    button.button.x = 639;
    button.button.y = 20;
    focused = true;
    send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    CHECK(relative && sample.buttons && sample.button == 1);
    stain_input_camera(true); // a transient native lock during a right drag
    stain_input_camera(false);
    CHECK(relative);
    motion.motion.x = 639;
    motion.motion.y = 20;
    motion.motion.xrel = 401;
    motion.motion.yrel = 1.5f;
    send(motion, SDL_EVENT_MOUSE_MOTION, &api);
    CHECK(sample.x == 2080 && sample.y == 43 && sample.dx == 802 && sample.dy == 3);
    send(motion, SDL_EVENT_MOUSE_MOTION, &api);
    CHECK(sample.x == 2882 && sample.y == 46);
    motion.motion.xrel = -1500;
    send(motion, SDL_EVENT_MOUSE_MOTION, &api);
    CHECK(sample.x == -118 && sample.dx == -3000);
    wheel.wheel.y = 1;
    send(wheel, SDL_EVENT_MOUSE_WHEEL, &api);
    CHECK(sample.x == 1278 && sample.y == 40);
    button.button.x = 320;
    send(button, SDL_EVENT_MOUSE_BUTTON_UP, &api);
    CHECK(!relative && !sample.buttons && sample.x == 1278 && sample.y == 40);
    CHECK(warps == 1 && restored.x == 639 && restored.y == 20);
    send(motion, SDL_EVENT_MOUSE_MOTION, &api);
    CHECK(sample.x == 1278 && sample.y == 40);

    // The same request must retry after a failed capture, and after a
    // held right button deferred an unlock.
    reject_capture = true;
    stain_input_camera(true);
    CHECK(!relative);
    reject_capture = false;
    stain_input_camera(true);
    send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    stain_input_camera(false);
    CHECK(relative);
    send(button, SDL_EVENT_MOUSE_BUTTON_UP, &api);
    CHECK(relative && warps == 1 && sample.x == 640 && sample.y == 360);
    stain_input_camera(false);
    CHECK(!relative && warps == 2 && restored.x == 320 && restored.y == 180);

    for (auto type : {SDL_EVENT_WINDOW_FOCUS_LOST, SDL_EVENT_WINDOW_MINIMIZED,
                      SDL_EVENT_WINDOW_HIDDEN, SDL_EVENT_WINDOW_DESTROYED}) {
        send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
        CHECK(relative);
        SDL_Event e{};
        send(e, type, &api);
        CHECK(!relative && !sample.buttons && warps == 2);
    }
    // A backend without relative motion still gets the original absolute drag.
    reject_capture = true;
    send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    send(motion, SDL_EVENT_MOUSE_MOTION, &api);
    CHECK(!relative && sample.x == 1278 && sample.y == 40);
    send(button, SDL_EVENT_MOUSE_BUTTON_UP, &api);
    reject_capture = false;

    // Keep accumulated motion relative to the new center, even if the
    // display size changed before SDL delivered its resize notification.
    stain_input_camera(true);
    motion.motion.xrel = 401;
    motion.motion.yrel = -3.5f;
    send(motion, SDL_EVENT_MOUSE_MOTION, &api);
    CHECK(sample.x == 1442 && sample.y == 353);
    window = {640, 360, 2, 2};
    motion.motion.xrel = -1.5f;
    motion.motion.yrel = 0;
    send(motion, SDL_EVENT_MOUSE_MOTION, &api);
    CHECK(sample.x == 1119 && sample.y == 173 && sample.dx == -3 && sample.dy == 0);
    send(wheel, SDL_EVENT_MOUSE_WHEEL, &api);
    CHECK(sample.x == 320 && sample.y == 180);
    send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    CHECK(sample.x == 320 && sample.y == 180);
    send(button, SDL_EVENT_MOUSE_BUTTON_UP, &api);
    // Unlock without another pointer event after a second resize.
    window = {825, 537, .75f, .75f, 1.f / .75f};
    stain_input_camera(false);
    CHECK(!relative && warps == 3 && restored.x == 550 && restored.y == 358);
    stain_input_camera(true);
    send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    window = {1280, 720, 2, 2};
    SDL_Event lost{};
    send(lost, SDL_EVENT_WINDOW_FOCUS_LOST, &api);
    CHECK(!relative && !sample.buttons && sample.x == 640 && sample.y == 360 && warps == 3);

    // SDL itself needs an in-bounds pointer after a shrink so that
    // further button and wheel events reach the input adapter.
    SDL_Event resized{};
    for (bool center : {false, true}) {
        button.button.x = 630;
        button.button.y = 20;
        stain_input_camera(center);
        send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
        window = {240, 135, .75f, .75f, 1.f / .75f};
        const int before = warps;
        send(resized, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, &api);
        CHECK(relative && warps == before + 1);
        CHECK(restored.x == (center ? 160 : 319) && restored.y == (center ? 90 : 20));
        send(wheel, SDL_EVENT_MOUSE_WHEEL, &api);
        CHECK(sample.x == restored.x && sample.y == restored.y);
        focused = false;
        window = {1280, 720, 2, 2};
        send(resized, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, &api);
        send(lost, SDL_EVENT_WINDOW_FOCUS_LOST, &api);
        CHECK(!relative && !sample.buttons && warps == before + 1);
        focused = true;
    }

    // A one-unit logical shrink may keep the 25% render target. A
    // click already in SDL's queue may also arrive after this notification.
    for (bool queued : {false, true}) {
        const int before = warps;
        window = {320, 180, 320.f / 1281, 180.f / 721, 4.f};
        button.button.x = 1280;
        button.button.y = 720;
        if (!queued) send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
        window = {320, 180, .25f, .25f, 4.f};
        send(resized, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, &api);
        if (queued) send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
        CHECK(relative && warps == before + 1 && restored.x == 1279 && restored.y == 719);
        send(wheel, SDL_EVENT_MOUSE_WHEEL, &api);
        CHECK(sample.x == 1279 && sample.y == 719);
        send(button, SDL_EVENT_MOUSE_BUTTON_UP, &api);
        CHECK(!relative && restored.x == 1279 && restored.y == 719);
    }
    // Keep a valid subpixel click at the edge. Losing focus during
    // a further shrink releases the button without moving the pointer.
    button.button.x = 1279.75f;
    button.button.y = 719.5f;
    const int before = warps;
    for (bool queued_release : {false, true}) {
        focused = true;
        window = {320, 180, .25f, .25f, 4.f};
        send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
        CHECK(sample.x == 1279.75f && sample.y == 719.5f && warps == before);
        window = {160, 90, .25f, .25f, 4.f};
        focused = false;
        send(resized, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, &api);
        // Wayland can queue a release before SDL dispatches the focus loss.
        if (queued_release) send(button, SDL_EVENT_MOUSE_BUTTON_UP, &api);
        send(lost, SDL_EVENT_WINDOW_FOCUS_LOST, &api);
        CHECK(!relative && !sample.buttons && sample.x == 639 && sample.y == 359 && warps == before);
    }
    // The virtual pointer retains past travel in engine units. Resizing a
    // stretched window moves only its anchor, even before SDL's size event.
    for (bool center : {false, true}) {
        focused = true;
        window = {1280, 720, .5f, .75f};
        button.button.x = 300;
        button.button.y = 200;
        stain_input_camera(center);
        send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
        CHECK(relative && sample.x == (center ? 640 : 150) && sample.y == (center ? 360 : 150));
        motion.motion.xrel = 200.5f;
        motion.motion.yrel = -99;
        send(motion, SDL_EVENT_MOUSE_MOTION, &api);
        CHECK(sample.dx == 100.25f && sample.dy == -74.25f);
        CHECK(sample.x == (center ? 640 : 150) + 100.25f && sample.y == (center ? 360 : 150) - 74.25f);

        window = {1280, 720, 2.f, 1.5f};
        const float x = center ? 640 : 600, y = center ? 360 : 300;
        motion.motion.xrel = motion.motion.yrel = 0;
        send(motion, SDL_EVENT_MOUSE_MOTION, &api);
        CHECK(sample.x == x + 100.25f && sample.y == y - 74.25f && !sample.dx && !sample.dy);
        send(resized, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, &api);
        send(wheel, SDL_EVENT_MOUSE_WHEEL, &api);
        CHECK(sample.x == x && sample.y == y);
        motion.motion.xrel = -50.125f;
        motion.motion.yrel = 49.5f;
        send(motion, SDL_EVENT_MOUSE_MOTION, &api);
        CHECK(sample.x == x && sample.y == y && sample.dx == -100.25f && sample.dy == 74.25f);
        send(button, SDL_EVENT_MOUSE_BUTTON_UP, &api);
        stain_input_camera(false);
        CHECK(!relative && restored.x == (center ? 320 : 300) && restored.y == (center ? 240 : 200));
    }

    // A wheel or release can be the first event after a logical shrink.
    for (bool scroll : {false, true}) {
        window = {1280, 720, .5f, .75f};
        button.button.x = 2400;
        button.button.y = 900;
        send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
        window = {1280, 720, 2.f, 1.5f};
        if (scroll) {
            send(wheel, SDL_EVENT_MOUSE_WHEEL, &api);
            CHECK(sample.x == 1278 && sample.y == 718.5f);
        }
        send(button, SDL_EVENT_MOUSE_BUTTON_UP, &api);
        CHECK(!relative && restored.x == 639 && restored.y == 479);
        CHECK(!sample.buttons && sample.x == 1278 && sample.y == 718.5f);
    }
    window = {1280, 720, 2, 2};

    // Keep small increments after a long turn, even when a single
    // Wayland fixed-point step is smaller than one float ULP.
    focused = true;
    stain_input_camera(true);
    motion.motion.xrel = 65;
    motion.motion.yrel = -65;
    for (int i = 0; i < 1024; ++i) send(motion, SDL_EVENT_MOUSE_MOTION, &api);
    motion.motion.xrel = 1.f / 256;
    motion.motion.yrel = -1.f / 256;
    for (int i = 0; i < 256; ++i) send(motion, SDL_EVENT_MOUSE_MOTION, &api);
    CHECK(sample.x == 640 + 2 * 66561 && sample.y == 360 - 2 * 66561);
    CHECK(sample.dx == 1.f / 128 && sample.dy == -1.f / 128);
    stain_input_camera(false);

    // A center-lock request can arrive during an existing GameActivity
    // drag. Its motion and release still need absolute coordinates.
    for (int held : {SDL_BUTTON_LEFT, SDL_BUTTON_MIDDLE, SDL_BUTTON_X1, SDL_BUTTON_X2}) {
        button.button.button = held;
        button.button.x = 10;
        button.button.y = 20;
        send(button, SDL_EVENT_MOUSE_BUTTON_DOWN);
        CHECK(sample.action == 11 && sample.x == 20 && sample.y == 40);
        stain_input_camera(true);
        CHECK(!relative);
        motion.motion.x = 11;
        motion.motion.y = 22;
        send(motion, SDL_EVENT_MOUSE_MOTION, &api);
        CHECK(sample.action == 2 && sample.x == 22 && sample.y == 44);
        button.button.x = 12;
        button.button.y = 24;
        send(button, SDL_EVENT_MOUSE_BUTTON_UP, &api);
        CHECK(sample.action == 1 && sample.x == 24 && sample.y == 48);
        stain_input_camera(true);
        CHECK(relative);
        stain_input_camera(false);
        CHECK(!relative);
    }

    // Events queued in relative mode keep their mouse ID and SDL's
    // clamped x/y even after the right release restores the pointer.
    focused = true;
    button.button.button = SDL_BUTTON_RIGHT;
    button.button.x = 18;
    button.button.y = 27;
    send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    motion.motion.which = wheel.wheel.which = button.button.which = 7;
    motion.motion.x = wheel.wheel.mouse_x = button.button.x = 639;
    motion.motion.y = wheel.wheel.mouse_y = button.button.y = 359;
    motion.motion.xrel = 2.5f;
    motion.motion.yrel = -3.f;
    send(button, SDL_EVENT_MOUSE_BUTTON_UP, &api);
    send(motion, SDL_EVENT_MOUSE_MOTION, &api);
    CHECK(sample.x == 36 && sample.y == 54 && sample.dx == 5 && sample.dy == -6);
    send(wheel, SDL_EVENT_MOUSE_WHEEL, &api);
    CHECK(sample.x == 36 && sample.y == 54);
    button.button.button = SDL_BUTTON_LEFT;
    send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    CHECK(sample.x == 36 && sample.y == 54);
    window = {20, 30, 2, 2};
    send(wheel, SDL_EVENT_MOUSE_WHEEL, &api);
    CHECK(sample.x == 18 && sample.y == 28);
    window = {1280, 720, 2, 2};
    button.button.which = 0;
    send(button, SDL_EVENT_MOUSE_BUTTON_UP, &api);
    CHECK(sample.x == 1278 && sample.y == 718);

    // Absolute presses can have an aggregate ID. Unplugging the dragging
    // mouse releases capture but leaves a second mouse's middle hold intact.
    button.button.button = SDL_BUTTON_RIGHT;
    send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    button.button.button = SDL_BUTTON_MIDDLE;
    button.button.which = 8;
    send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    SDL_Event unplug{};
    unplug.mdevice.which = 7;
    mouse_state = SDL_BUTTON_MMASK;
    send(unplug, SDL_EVENT_MOUSE_REMOVED, &api);
    CHECK(!relative && !sample.buttons && sample.button == 1);
    mouse_state = 0;
    send(button, SDL_EVENT_MOUSE_BUTTON_UP, &api);
    CHECK(!sample.buttons && sample.button == 2);

    focused = false;
    stain_input_camera(true);
    CHECK(!relative);
    // A queued center-lock request must never capture another SDL window.
    auxiliary_focus = true;
    stain_input_camera(true);
    CHECK(!relative);
    auxiliary_focus = false;
}

// Camera arrows use elapsed time and the player's own mouse response.
// Keep the nanosecond clock independent of SDL key repeat and frame rate.
Uint64 ticks = 10000000000;
bool editing;
void zero_timestamp_drag() {
    // One SDL edge can emit two GameActivity callbacks. Even without a
    // timestamp, do not sample a different uptime after the first callback.
    SDL_Event e{};
    e.button.button = SDL_BUTTON_LEFT;
    e.button.x = 7;
    e.button.y = 12;
    e.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    const auto press = ticks;
    static jlong down;
    static int checked;
    inspect_motion = [](jobject object) {
        if (!checked) {
            down = sample.time;
            // The event can only be inspected by the dispatch thread.
            std::thread([object] {
                jvalue value{};
                CHECK(!stain_input_call(object, "getAction", "()I", nullptr, value));
            }).join();
        }
        const int actions[] = {0, 11, 2, 12, 1};
        const int elapsed[] = {0, 0, 17, 43, 43};
        CHECK(checked < 5 && sample.action == actions[checked]);
        CHECK(sample.time == down + elapsed[checked] && sample.down == down);
        CHECK(get(object, "getAxisValue", "(I)F", 0).f == sample.x);
        CHECK(get(object, "getAxisValue", "(II)F", 85, 0).f == 0.f);
        jvalue value{}, args[] = {{.i = 0}, {.i = sample.count}};
        CHECK(!stain_input_call(object, "getAxisValue", "(II)F", args, value));
        CHECK(!stain_input_call(object, "getAxisValue", "(I)F", nullptr, value));
        ticks += 4'000'000;
        ++checked;
    };
    stain_direct_input(e, &activity, handle, nullptr, false);
    // The direct engine arrived mid-drag. This hold must stay on GameActivity.
    StainDirectInput api{};
    api.move = [](JNIEnv*, jclass, float, float, float, float) { CHECK(false); };
    api.button = [](JNIEnv*, jclass, float, float, jboolean, jint) { CHECK(false); };
    api.wheel = [](JNIEnv*, jclass, float, float, float) { CHECK(false); };
    SDL_Event move{};
    move.motion.x = 11;
    move.motion.y = 17;
    send(move, SDL_EVENT_MOUSE_MOTION, &api, false, press + 17'000'000);
    e.type = SDL_EVENT_MOUSE_BUTTON_UP;
    ticks = press + 43'000'000;
    stain_direct_input(e, &activity, handle, &api, false);
    inspect_motion = nullptr;
    CHECK(checked == 5);
}

void arrow_camera(unsigned percent) {
    using Phase = StainFrameState::Phase;
    auto& state = stain::join::state;
    const double degrees_per_second = 120. * percent / 100.;
    static double distance;
    static int pans, presses, releases;
    StainDirectInput api{};
    api.key = [](JNIEnv*, jclass, jboolean down, jint scan, jint android, jboolean repeat) {
        CHECK(!repeat);
        CHECK((scan == 105 && android == 21) || (scan == 106 && android == 22) ||
              (scan == 103 && android == 19) || (scan == 108 && android == 20) ||
              (scan == 75 && android == 148));
        if (down) ++presses;
        else ++releases;
    };
    api.pan = [](JNIEnv*, jclass, float x, float y, float dx, float dy) {
        CHECK(std::isfinite(x) && std::isfinite(y) && dx != 0 && !dy);
        sample.x = x;
        sample.y = y;
        ++pans;
        distance += dx;
    };
    const auto left = SDL_SCANCODE_LEFT, right = SDL_SCANCODE_RIGHT;
    auto key = [&](SDL_Scancode sc, bool down, SDL_Keymod mod = 0, bool repeat = false, Uint64 lag = 0) {
        SDL_Event e{};
        e.key.which = sc == left ? 1 : 2;
        e.key.scancode = sc;
        e.key.mod = mod;
        e.key.repeat = repeat;
        send(e, down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP, &api, editing, ticks - lag);
    };
    auto tick = [&](Uint64 elapsed) {
        ticks += elapsed;
        stain_input_camera(false, &api);
    };
    auto raw = [&](SDL_Scancode sc, SDL_Keymod mod = 0) {
        int count = presses;
        key(sc, true, mod);
        tick(10000000);
        key(sc, false);
        CHECK(presses == count + 1 && releases == presses && !pans);
    };
    SDL_Event event{};
    send(event, SDL_EVENT_WINDOW_FOCUS_LOST, &api);
    for (auto phase : {Phase::Startup, Phase::Menu, Phase::Joining, Phase::Left, Phase::Failed}) {
        state.store({phase});
        raw(left);
    }
    key(right, true);
    state.store({Phase::Game, 0, 1});
    key(right, false);
    CHECK(presses == releases);
    for (auto mod : {SDL_KMOD_LCTRL, SDL_KMOD_RALT, SDL_KMOD_LGUI, SDL_KMOD_RSHIFT, SDL_KMOD_MODE})
        raw(right, mod);
    for (auto sc : {SDL_SCANCODE_UP, SDL_SCANCODE_DOWN, SDL_SCANCODE_KP_4}) raw(sc);
    auto pan = api.pan;
    api.pan = nullptr;
    raw(right);
    api.pan = pan;
    // Modifier changes between opposing presses must never mix key turns
    // and pan turns. Keep each game key paired through its own release.
    const int before = presses;
    key(left, true, SDL_KMOD_LSHIFT);
    key(right, true);
    tick(10000000);
    key(left, false);
    key(right, false);
    key(right, true);
    key(left, true, SDL_KMOD_LCTRL);
    tick(10000000);
    key(left, false);
    key(right, false);
    CHECK(!pans && presses == before + 3 && releases == presses);
    const int count = presses;
    editing = true;
    key(left, true);
    editing = false;
    key(left, true);
    tick(10000000);
    key(left, false);
    CHECK(!pans);

    // Half a second at 50–8000 polls/sec. End midway between polls.
    for (auto sc : {left, right}) {
        for (int polls : {25, 120, 1000, 4000}) {
            distance = 0;
            key(sc, true, SDL_KMOD_NUM);
            Uint64 interval = 500000000 / polls;
            for (int i = 1; i < polls; ++i) {
                if (i % 20 == 0) key(sc, true, 0, true);
                tick(interval);
            }
            ticks += interval;
            key(sc, false);
            CHECK(std::abs(distance * 17.5 - (sc == right ? .5 : -.5) * degrees_per_second) < .001);
            const int sent = pans;
            tick(10000000);
            CHECK(pans == sent);
        }
    }
    // Once loaded, changing the environment cannot alter subsequent holds.
    CHECK(!setenv("STAIN_ARROW_SPEED", "31", 1));
    // Opposing arrows pause the turn. Removing just one resumes the other.
    distance = 0;
    key(right, true);
    ticks += 10000000;
    key(left, true);
    CHECK(std::abs(distance * 17.5 - .01 * degrees_per_second) < .001);
    tick(500000000);
    event.kdevice.which = 2;
    send(event, SDL_EVENT_KEYBOARD_REMOVED, &api);
    tick(10000000);
    key(left, false);
    key(right, false);
    CHECK(std::abs(distance) < .001);

    // A stall cannot produce a giant turn. Short taps still flush on key-up.
    key(right, true);
    tick(2000000000);
    key(right, false);
    CHECK(std::abs(distance * 17.5 - .05 * degrees_per_second) < .001);
    distance = 0;
    key(left, true);
    ticks += 125000;
    key(left, false);
    CHECK(std::abs(distance * 17.5 + .000125 * degrees_per_second) < .00001);

    // A short tap queued in one SDL batch still pans for its actual hold.
    distance = 0;
    key(right, true, 0, false, 12000000);
    key(right, false, 0, false, 2000000);
    CHECK(std::abs(distance * 17.5 - .01 * degrees_per_second) < .001);
    // A stale timestamp must not underflow into a large camera jump.
    key(left, true);
    tick(10000000);
    key(left, false, 0, false, 1000000);
    CHECK(std::abs(distance) < .001);
    key(left, true);
    key(right, true);
    tick(10000000);
    key(left, false);
    tick(10000000);
    key(right, false);
    CHECK(std::abs(distance * 17.5 - .01 * degrees_per_second) < .001);

    // A held turn must never resume in chat or a new game, or after focus
    // loss even when SDL repeats the old press after restoring the window.
    pans = 0;
    key(left, true);
    stain_input_camera(false, nullptr);
    tick(10000000);
    key(left, false);
    key(right, true);
    editing = true;
    tick(10000000);
    editing = false;
    tick(10000000);
    key(right, false);
    key(left, true);
    state.store({Phase::Game, 0, 2});
    tick(10000000);
    key(left, false);
    for (auto type : {SDL_EVENT_WINDOW_HIDDEN, SDL_EVENT_WINDOW_MINIMIZED,
                      SDL_EVENT_WINDOW_FOCUS_LOST, SDL_EVENT_WINDOW_DESTROYED}) {
        key(right, true);
        ticks += 10000000;
        send(event, type, &api);
        send(event, SDL_EVENT_WINDOW_FOCUS_GAINED, &api);
        key(right, true, 0, true);
        tick(10000000);
        key(right, false);
    }
    CHECK(!pans && count == presses && count == releases);

    // A locked arrow turn uses the current game center even if the
    // published window size changes before the next mouse or resize event.
    focused = true;
    window = {1280, 720, .5f, .75f};
    event = {};
    event.motion.windowID = 1;
    send(event, SDL_EVENT_MOUSE_MOTION);
    stain_input_camera(true, &api);
    key(right, true);
    window = {1280, 720, 2.f, 1.5f};
    ticks += 10000000;
    stain_input_camera(true, &api);
    CHECK(pans == 1 && sample.x == 640 && sample.y == 360);
    key(right, false);
    stain_input_camera(false, &api);
    send(event, SDL_EVENT_WINDOW_FOCUS_LOST, &api);
    window = {1280, 720, 2, 2};
    state.store({});
}

void arrow_speeds() {
    // Each launch reads its speed once. Exercise the actual callback path
    // at both limits, at the old rate and with rejected launcher values.
    constexpr struct { const char* text; unsigned percent; } settings[] = {
        {"25", 25}, {"100", 100}, {"175", 175}, {"500", 500},
        {"", 200}, {"24", 200}, {"501", 200}, {"025", 200}, {"+25", 200},
        {" 25", 200}, {"25%", 200}, {"99.5", 200}, {"4294967321", 200},
    };
    for (auto [text, percent] : settings) {
        auto child = fork();
        CHECK(child >= 0);
        if (!child) {
            CHECK(!setenv("STAIN_ARROW_SPEED", text, 1));
            arrow_camera(percent);
            _exit(0);
        }
        int status{};
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    }
    CHECK(!unsetenv("STAIN_ARROW_SPEED"));
    arrow_camera(200);
    CHECK(!unsetenv("STAIN_ARROW_SPEED"));
}

int transitions;
void zoom_edges() {
    using Phase = StainFrameState::Phase;
    auto& state = stain::join::state;
    StainDirectInput api{};
    api.key = [](JNIEnv*, jclass, jboolean, jint, jint, jboolean) {};
    api.move = [](JNIEnv*, jclass, float, float, float, float) {};
    api.button = [](JNIEnv*, jclass, float, float, jboolean, jint) {};
    api.wheel = [](JNIEnv*, jclass, float, float, float dy) { CHECK(std::isfinite(dy)); };
    focused = true;
    auto wheel = [&](float dy, bool flipped = false) {
        SDL_Event e{};
        e.wheel.windowID = 1;
        e.wheel.y = dy;
        if (flipped) e.wheel.direction = SDL_MOUSEWHEEL_FLIPPED;
        send(e, SDL_EVENT_MOUSE_WHEEL, &api);
    };
    auto lock = [&](bool center, int ms = 1) {
        ticks += ms * 1000000ull;
        stain_input_camera(center, &api);
    };

    // Neither home scrolling nor ordinary free-pointer zoom counts.
    state.store({Phase::Menu});
    wheel(1);
    lock(true);
    wheel(-1);
    lock(false);
    state.store({Phase::Game, 0, 1});
    wheel(1);
    lock(false);
    wheel(-1);
    lock(true, 300); // A reversal must not extend the original 300 ms deadline.
    lock(false);
    CHECK(!transitions);

    // SDL's keyboard focus can leave the game before the loss notification.
    // Neither a wheel before relock nor one during a lock should change pacing.
    auxiliary_focus = true;
    wheel(1);
    auxiliary_focus = false;
    lock(true);
    auxiliary_focus = true;
    wheel(1);
    auxiliary_focus = false;
    lock(false);
    CHECK(!transitions);

    // Natural scrolling must arm a free-pointer zoom on the same positive
    // delta delivered to the camera. Shift Lock stays centered.
    wheel(-.25f, true);
    lock(true);
    lock(false);
    CHECK(!transitions);
    wheel(.25f, true);
    lock(false);
    lock(true);
    lock(true);
    CHECK(transitions == 1);
    wheel(-1);
    wheel(1);
    lock(true);
    SDL_Event e{};
    e.key.scancode = SDL_SCANCODE_LSHIFT;
    e.key.mod = SDL_KMOD_LSHIFT;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    wheel(1);
    e.key.mod = 0;
    send(e, SDL_EVENT_KEY_UP, &api);
    editing = true;
    wheel(-1);
    editing = false;
    wheel(NAN);
    CHECK(transitions == 3);
    wheel(.5f, true);
    CHECK(transitions == 4);
    lock(false);
    CHECK(transitions == 5);
    lock(false, 1001);

    // A delayed or unrelated relock must not inherit a pending wheel.
    wheel(1);
    lock(true, 301);
    lock(false);
    wheel(1);
    state.store({Phase::Game, 0, 2});
    lock(true);
    lock(false);
    wheel(1);
    send(e, SDL_EVENT_KEY_DOWN, &api);
    send(e, SDL_EVENT_KEY_UP, &api);
    lock(true);
    lock(false);
    wheel(1);
    send(e, SDL_EVENT_WINDOW_FOCUS_LOST, &api);
    lock(true);
    lock(false);
    CHECK(transitions == 5);

    // A fast reversal can precede the first lock report in one SDL batch
    // or arrive between two polls. Protect both confirmed edges exactly once.
    for (bool poll : {false, true}) {
        const int before = transitions;
        wheel(1);
        if (poll) lock(false);
        wheel(-1);
        CHECK(transitions == before);
        lock(true);
        lock(true);
        CHECK(transitions == before + 1);
        lock(false);
        lock(false);
        CHECK(transitions == before + 2);
        lock(false, 1001);
    }

    // Shift Lock can stay set indefinitely. Every centered wheel qualifies.
    // When the lock finally drops, the first free steps still affect opacity.
    const int before = transitions;
    lock(true);
    wheel(1);
    lock(true, 2000);
    wheel(-1);
    CHECK(transitions == before + 2);
    lock(false, 300);
    CHECK(transitions == before + 3);
    lock(false, 600);
    wheel(-1);
    lock(false, 400);
    wheel(-.25f, true);
    CHECK(transitions == before + 5);
    lock(false);
    wheel(-1); // Free scrolling cannot slide the follow-up deadline.
    CHECK(transitions == before + 5);

    // Relative mode can fail even though the engine has already locked.
    reject_capture = true;
    wheel(1);
    lock(true);
    lock(true);
    CHECK(!relative && transitions == before + 6);
    lock(true, 500);
    wheel(-1);
    lock(false);
    reject_capture = false;
    CHECK(!relative && transitions == before + 8);
    state.store({Phase::Game, 0, 3});
    wheel(-1);
    CHECK(transitions == before + 8);

    // A right drag defers lock reports. A wheel step inside it must still
    // pace the fade, without transferring that zoom to the next gesture.
    lock(true);
    wheel(-1);
    lock(false);
    send(e, SDL_EVENT_WINDOW_FOCUS_LOST, &api);
    wheel(-1);
    SDL_Event button{};
    button.button.windowID = 1;
    button.button.button = SDL_BUTTON_RIGHT;
    send(button, SDL_EVENT_MOUSE_BUTTON_DOWN, &api);
    lock(true);
    wheel(-1);
    send(button, SDL_EVENT_MOUSE_BUTTON_UP, &api);
    wheel(-1);
    lock(false);
    CHECK(transitions == before + 11);

    auto zoom_key = [&](SDL_Scancode key, bool down, bool repeat = false) {
        SDL_Event press{};
        press.key.scancode = key;
        press.key.repeat = repeat;
        send(press, down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP, &api);
    };
    const int after_drag = transitions;
    zoom_key(SDL_SCANCODE_I, true);
    lock(true, 850);
    zoom_key(SDL_SCANCODE_I, false);
    CHECK(transitions == after_drag + 1);
    zoom_key(SDL_SCANCODE_O, true);
    zoom_key(SDL_SCANCODE_O, true, true);
    lock(false, 350);
    zoom_key(SDL_SCANCODE_O, false);
    CHECK(transitions == after_drag + 3);
    lock(false, 1001);
    zoom_key(SDL_SCANCODE_I, true);
    zoom_key(SDL_SCANCODE_I, false);
    lock(true, 301); // A released key cannot keep a zoom pending.
    editing = true;
    zoom_key(SDL_SCANCODE_O, true);
    zoom_key(SDL_SCANCODE_O, false);
    editing = false;
    lock(false);
    CHECK(transitions == after_drag + 3);
    state.store({});
}

void game_keys() {
    struct Key { SDL_Scancode sc; int scan, android; };
    static constexpr Key checks[] = {
        {SDL_SCANCODE_W, 17, 51}, {SDL_SCANCODE_A, 30, 29},
        {SDL_SCANCODE_S, 31, 47}, {SDL_SCANCODE_D, 32, 32},
        {SDL_SCANCODE_E, 18, 33}, {SDL_SCANCODE_F, 33, 34},
        {SDL_SCANCODE_SPACE, 57, 62}, {SDL_SCANCODE_LALT, 56, 57},
        {SDL_SCANCODE_LSHIFT, 42, 59}, {SDL_SCANCODE_RCTRL, 97, 114},
        {SDL_SCANCODE_ESCAPE, 1, 111}, {SDL_SCANCODE_UP, 103, 19},
        {SDL_SCANCODE_SLASH, 53, 76}, {SDL_SCANCODE_0, 11, 7},
        {SDL_SCANCODE_F11, 87, 141}, {SDL_SCANCODE_KP_1, 79, 145},
        {SDL_SCANCODE_KP_COMMA, 121, 159}, {SDL_SCANCODE_KP_LEFTPAREN, 179, 162},
        {SDL_SCANCODE_KP_RIGHTPAREN, 180, 163}
    };
    static bool held[SDL_SCANCODE_COUNT];
    static int events;
    StainDirectInput api{};
    api.key = [](JNIEnv*, jclass, jboolean down, jint scan, jint android, jboolean repeat) {
        for (auto k : checks) {
            if (k.scan != scan) continue;
            CHECK(k.android == android && !repeat && held[k.sc] != bool(down));
            held[k.sc] = down;
            ++events;
            return;
        }
        CHECK(false);
    };
    // Wayland, X11 and synthetic input can report different raw codes
    // for one physical key. Layout changes must not alter game controls.
    SDL_Event e{};
    for (auto k : checks) {
        e.key.scancode = k.sc;
        e.key.raw = k.scan + 8;
        e.key.key = SDLK_Z;
        send(e, SDL_EVENT_KEY_DOWN, &api);
        CHECK(held[k.sc]);
        e.key.raw = 0;
        send(e, SDL_EVENT_KEY_UP, &api);
        CHECK(!held[k.sc]);
    }
    for (auto sc : {SDL_SCANCODE_W, SDL_SCANCODE_A, SDL_SCANCODE_SPACE}) {
        e.key.scancode = sc;
        send(e, SDL_EVENT_KEY_DOWN, &api);
    }
    send(e, SDL_EVENT_KEY_UP, &api, true);
    CHECK(held[SDL_SCANCODE_W] && held[SDL_SCANCODE_A] && !held[SDL_SCANCODE_SPACE]);
    send(e, SDL_EVENT_WINDOW_FOCUS_LOST, &api);
    CHECK(!held[SDL_SCANCODE_W] && !held[SDL_SCANCODE_A]);
    CHECK(events == 2 * int(std::size(checks)) + 6);

    // Exercise each movement key without W as a prerequisite, then roll
    // from each direction into every other one on the same keyboard.
    stain::join::state.store({StainFrameState::Phase::Game, 0, 1});
    focused = true;
    constexpr SDL_Scancode wasd[] = {SDL_SCANCODE_W, SDL_SCANCODE_A, SDL_SCANCODE_S, SDL_SCANCODE_D};
    auto movement = [&](SDL_Scancode sc, bool down, bool repeat = false) {
        SDL_Event event{};
        event.key.windowID = 1;
        event.key.which = 1;
        event.key.scancode = sc;
        event.key.key = SDLK_A + (sc - SDL_SCANCODE_A);
        event.key.down = down;
        event.key.repeat = repeat;
        send(event, down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP, &api, editing);
    };
    for (auto first : wasd) {
        for (auto next : wasd) {
            if (first == next) continue;
            const int start = events;
            movement(first, true);
            CHECK(held[first] && !held[next] && events == start + 1);
            movement(next, true);
            movement(first, true, true);
            CHECK(held[first] && held[next] && events == start + 2);
            movement(first, false);
            CHECK(!held[first] && held[next] && events == start + 3);
            movement(next, false);
            CHECK(!held[next] && events == start + 4);
        }

        // A gameplay press still needs its release during or after chat.
        // A press that began in chat stays there until its physical release.
        for (bool release_in_chat : {true, false}) {
            const int start = events;
            movement(first, true);
            CHECK(held[first] && events == start + 1);
            editing = true;
            movement(first, true, true);
            CHECK(held[first] && events == start + 1);
            editing = release_in_chat;
            movement(first, false);
            CHECK(!held[first] && events == start + 2);
            editing = true;
            movement(first, true);
            editing = false;
            movement(first, true, true);
            movement(first, false);
            CHECK(!held[first] && events == start + 2);
            movement(first, true);
            CHECK(held[first] && events == start + 3);
            movement(first, false);
            CHECK(!held[first] && events == start + 4);
        }
    }
    focused = false;
    stain::join::state.store({});

    // Disconnect one keyboard mid-chord. Keep the other keyboard's hold
    // and modifier state, even when a later key up has an aggregate ID.
    e = {};
    e.key.which = 1;
    e.key.scancode = SDL_SCANCODE_LSHIFT;
    e.key.mod = SDL_KMOD_LSHIFT | SDL_KMOD_NUM;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    e.key.scancode = SDL_SCANCODE_E;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    e.key.which = 2;
    e.key.scancode = SDL_SCANCODE_RCTRL;
    e.key.mod |= SDL_KMOD_RCTRL;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    SDL_Event unplug{};
    unplug.kdevice.which = 1;
    send(unplug, SDL_EVENT_KEYBOARD_REMOVED, &api);
    CHECK(!held[SDL_SCANCODE_E] && !held[SDL_SCANCODE_LSHIFT] && held[SDL_SCANCODE_RCTRL]);
    SDL_Event move{};
    send(move, SDL_EVENT_MOUSE_MOTION, &api);
    CHECK(motion_meta == 0x205000);
    e.key.which = 0;
    e.key.mod = 0;
    send(e, SDL_EVENT_KEY_UP, &api);
    CHECK(!held[SDL_SCANCODE_RCTRL]);

    // Caps remapped to Ctrl and the real Ctrl can assert the same side.
    // Their keyboard IDs still matter while editing consumes both keys.
    e.key.which = 1;
    e.key.scancode = SDL_SCANCODE_CAPSLOCK;
    e.key.key = SDLK_LCTRL;
    e.key.mod = SDL_KMOD_LCTRL | SDL_KMOD_NUM;
    send(e, SDL_EVENT_KEY_DOWN, &api, true);
    e.key.which = 2;
    e.key.scancode = SDL_SCANCODE_LCTRL;
    send(e, SDL_EVENT_KEY_DOWN, &api, true);
    unplug.kdevice.which = 2;
    send(unplug, SDL_EVENT_KEYBOARD_REMOVED, &api);
    send(move, SDL_EVENT_MOUSE_MOTION, &api);
    CHECK(motion_meta == 0x203000);
    unplug.kdevice.which = 1;
    send(unplug, SDL_EVENT_KEYBOARD_REMOVED, &api);
    send(move, SDL_EVENT_MOUSE_MOTION, &api);
    CHECK(motion_meta == 0x200000);
    e = {};

    // A new device can use the key immediately after an editor's keyboard
    // disconnects without delivering its final up.
    e.key.scancode = SDL_SCANCODE_F;
    e.key.which = 1;
    send(e, SDL_EVENT_KEY_DOWN, &api, true);
    send(unplug, SDL_EVENT_KEYBOARD_REMOVED, &api);
    e.key.which = 2;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    CHECK(held[SDL_SCANCODE_F]);
    // A late release from the old keyboard cannot end its replacement's
    // hold. An aggregate release still counts.
    e.key.which = 1;
    send(e, SDL_EVENT_KEY_UP, &api);
    CHECK(held[SDL_SCANCODE_F]);
    e.key.which = 0;
    send(e, SDL_EVENT_KEY_UP, &api);
    CHECK(!held[SDL_SCANCODE_F]);
    e.key.which = 2;

    // Hold E while moving. Each send advances the clock by 10 ms. Two
    // seconds of desktop key repeat and text must leave the hold intact.
    const int before = events;
    e.key.scancode = SDL_SCANCODE_W;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    e.key.scancode = SDL_SCANCODE_E;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    SDL_Event text{};
    text.text.text = "e";
    for (int i = 0; i < 100; ++i) {
        e.key.repeat = i != 0; // also ignore a duplicate unmarked down
        send(e, SDL_EVENT_KEY_DOWN, &api);
        send(text, SDL_EVENT_TEXT_INPUT, &api);
        CHECK(held[SDL_SCANCODE_W] && held[SDL_SCANCODE_E] && events == before + 2);
    }
    e.key.repeat = false;
    send(e, SDL_EVENT_KEY_UP, &api, true); // editor opened during the hold
    CHECK(held[SDL_SCANCODE_W] && !held[SDL_SCANCODE_E]);
    e.key.scancode = SDL_SCANCODE_W;
    send(e, SDL_EVENT_KEY_UP, &api);
    CHECK(events == before + 4);

    for (auto type : {SDL_EVENT_WINDOW_FOCUS_LOST, SDL_EVENT_WINDOW_MINIMIZED,
                      SDL_EVENT_WINDOW_HIDDEN, SDL_EVENT_WINDOW_DESTROYED}) {
        const int start = events;
        e.key.scancode = SDL_SCANCODE_E;
        send(e, SDL_EVENT_KEY_DOWN, &api);
        send(e, type, &api);
        CHECK(!held[SDL_SCANCODE_E] && events == start + 2);
        e.key.repeat = true;
        send(e, SDL_EVENT_KEY_DOWN, &api);
        e.key.repeat = false;
        send(e, SDL_EVENT_KEY_UP, &api);
        CHECK(events == start + 2);
    }
}

void direct_events() {
    static _jclass graphics, input;
    static int keys, moves, wheels, buttons;
    static bool pressed, repeated;
    static int index;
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
            CHECK(cls == &input && x == 22 && y == 44);
            sample.sy = distance;
            ++wheels;
        },
        [](JNIEnv*, jclass cls, jboolean down, jint scan, jint code, jboolean repeat) {
            CHECK(cls == &graphics && scan == 17 && code == 51);
            ++keys;
            pressed = down;
            repeated = repeat;
        }
    };
    SDL_Event e{};
    e.key.scancode = SDL_SCANCODE_W;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    CHECK(keys == 1 && pressed && !repeated);
    e.key.repeat = true;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    CHECK(keys == 1 && pressed && !repeated);
    const int repeat_reads = tick_reads;
    e.common.timestamp = 0;
    stain_direct_input(e, &activity, handle, &api, false);
    CHECK(keys == 1 && pressed && !repeated && tick_reads == repeat_reads);
    send(e, SDL_EVENT_KEY_DOWN, &api, true);
    send(e, SDL_EVENT_KEY_UP, &api, true);
    CHECK(keys == 2 && !pressed && !repeated);

    // A key pressed while editing must not leak to gameplay after blur.
    e.key.repeat = false;
    send(e, SDL_EVENT_KEY_DOWN, &api, true);
    send(e, SDL_EVENT_KEY_DOWN, &api); // duplicate without the repeat flag
    e.key.repeat = true;
    send(e, SDL_EVENT_KEY_DOWN, &api);
    send(e, SDL_EVENT_KEY_UP, &api);
    CHECK(keys == 2);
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
    // An 8 kHz burst, including unstamped events, must reach the callback
    // synchronously even for identical samples. No Android clock is needed.
    const int reads = tick_reads;
    for (int i = 0; i < 8'000; ++i) {
        e.motion.timestamp = i % 2 ? i * 125'000ull : 0;
        stain_direct_input(e, &activity, handle, &api, false);
        CHECK(moves == i + 2);
    }
    CHECK(tick_reads == reads);
    e = {};
    e.wheel.windowID = 1;
    e.wheel.mouse_x = 11;
    e.wheel.mouse_y = 22;
    for (auto direction : {SDL_MOUSEWHEEL_NORMAL, SDL_MOUSEWHEEL_FLIPPED}) {
        e.wheel.direction = direction;
        // Preserve high-resolution and multi-step zooms in either direction.
        for (float dy : {2.f, -.125f, 1.f / 120.f, -3.5f}) {
            e.wheel.x = -dy;
            e.wheel.y = dy;
            auto before = wheels;
            send(e, SDL_EVENT_MOUSE_WHEEL, &api);
            CHECK(wheels == before + 1 && sample.sy == dy);
        }
    }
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
    // A horizontal-only or invalid wheel has no direct callback. It must
    // not reset the position used when releasing the held mouse buttons.
    SDL_Event ignored{};
    ignored.wheel.x = 1;
    send(ignored, SDL_EVENT_MOUSE_WHEEL, &api);
    ignored.wheel.y = INFINITY;
    send(ignored, SDL_EVENT_MOUSE_WHEEL, &api);
    send(e, SDL_EVENT_WINDOW_FOCUS_LOST, &api);
    CHECK(buttons == 6 && !pressed && keys == 4);
    send(e, SDL_EVENT_MOUSE_BUTTON_UP, &api);
    CHECK(buttons == 6);

    // A gesture started on GameActivity finishes there after engine startup.
    send(e, SDL_EVENT_MOUSE_BUTTON_DOWN);
    send(e, SDL_EVENT_MOUSE_BUTTON_UP, &api);
    CHECK(buttons == 6 && sample.action == 1 && !sample.buttons);

    // An unstamped focus loss cancels keys before touches. Time spent in
    // a direct key release must not shift the Android cancellation edge.
    StainDirectInput delayed = api;
    delayed.key = [](JNIEnv*, jclass, jboolean down, jint, jint, jboolean) {
        if (!down) ticks += 4'000'000;
    };
    e = {};
    e.key.scancode = SDL_SCANCODE_W;
    send(e, SDL_EVENT_KEY_DOWN, &delayed);
    e = {};
    e.tfinger.touchID = e.tfinger.fingerID = 1;
    send(e, SDL_EVENT_FINGER_DOWN, &delayed, false, ticks);
    const auto down = sample.time;
    ticks += 7'000'000;
    e = {};
    e.type = SDL_EVENT_WINDOW_FOCUS_LOST;
    stain_direct_input(e, &activity, handle, &delayed, false);
    CHECK(sample.source == 0x1002 && sample.action == 3 && sample.time == down + 7);
}
} // namespace

void stain_zoom_transition() { ++transitions; }
Uint64 SDL_GetTicksNS() { ++tick_reads; return ticks; }
bool stain_ime_active() { return editing; }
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
SDL_Window* SDL_GetWindowFromID(SDL_WindowID id) { return id == 1 ? main_window : nullptr; }
SDL_WindowID SDL_GetWindowID(SDL_Window* w) { CHECK(w == main_window); return 1; }
SDL_Window* SDL_GetKeyboardFocus() {
    return auxiliary_focus ? auxiliary_window : focused ? main_window : nullptr;
}
bool stain_display_focused() { return SDL_GetKeyboardFocus() == main_window; }
SDL_MouseButtonFlags SDL_GetMouseState(float*, float*) { return mouse_state; }
bool SDL_SetWindowRelativeMouseMode(SDL_Window* w, bool enabled) {
    CHECK(w == main_window && enabled != relative);
    if (enabled && reject_capture) return false;
    relative = enabled;
    return true;
}
void SDL_WarpMouseInWindow(SDL_Window* w, float x, float y) {
    CHECK(w == main_window && relative && focused);
    restored = {x, y};
    ++warps;
}
SDL_Keycode SDL_GetKeyFromScancode(SDL_Scancode sc, SDL_Keymod mod, bool) {
    return sc == SDL_SCANCODE_W ? ((mod & SDL_KMOD_SHIFT) ? 'W' : 'w') : SDLK_ESCAPE;
}

int main() {
    keyboard();
    mouse();
    fingers();
    pointer_resize();
    camera();
    game_keys();
    direct_events();
    arrow_speeds();
    zoom_edges();
    zero_timestamp_drag();
    CHECK(objects == 2);
}
