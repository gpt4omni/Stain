// Use a real SDL software surface, with no connection to a display server.
#include "ime.h"
#include "jni_vm.h"
#include <SDL3/SDL.h>
#include <cassert>
#include <cstring>
#include <initializer_list>

namespace {
SDL_Surface* surface;
int updates, edits, position, renderer_attempts, borrowed;
bool direct;
bool fail_update, fail_move;
int logical_w = 1280, logical_h = 720, popup_y, moves;

void edit(JNIEnv*, jclass, jlong, jstring, jboolean, jint cursor) {
    ++edits;
    position = cursor;
}

void send(SDL_Event e) {
    assert(stain_ime_event(e, stain_env(), nullptr, edit));
    stain_ime_present(true);
}

void key(SDL_Scancode code, bool down = true) {
    SDL_Event e{};
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.scancode = code;
    if (code == SDL_SCANCODE_A) e.key.mod = SDL_KMOD_CTRL;
    send(e);
}

void insert(const char* text) {
    SDL_Event e{};
    e.type = SDL_EVENT_TEXT_INPUT;
    e.text.text = text;
    send(e);
}
} // namespace

jvalue stain_call(JNIEnv*, jobject, const char*, const char*, const char*, const jvalue*) {
    return {};
}

const char* SDL_GetCurrentVideoDriver() { return "wayland"; }
SDL_Window* SDL_GetKeyboardFocus() { return reinterpret_cast<SDL_Window*>(&surface); }
bool SDL_GetWindowSize(SDL_Window*, int* w, int* h) {
    *w = logical_w;
    *h = logical_h;
    return true;
}
bool SDL_GL_LoadLibrary(const char*) { return true; }
void SDL_GL_UnloadLibrary() {}

SDL_Window* SDL_GetWindowParent(SDL_Window*) { return SDL_GetKeyboardFocus(); }
bool SDL_SetWindowPosition(SDL_Window*, int x, int y) {
    assert(x == 12);
    ++moves;
    if (fail_move) return false;
    popup_y = y;
    return true;
}
SDL_Window* SDL_CreatePopupWindow(SDL_Window*, int x, int y, int w, int h, SDL_WindowFlags) {
    assert(x == 12 && w == 232 && h == 32);
    popup_y = y;
    assert(!surface);
    surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_ARGB8888);
    assert(surface);
    return reinterpret_cast<SDL_Window*>(surface);
}
void SDL_DestroyWindow(SDL_Window*) {
    SDL_DestroySurface(surface);
    surface = nullptr;
}
// Use a real software renderer to stand in for the tooltip's GLES context.
// The first group exercises the fallback when this renderer is unavailable.
SDL_Renderer* SDL_CreateRenderer(SDL_Window* window, const char* name) {
    assert(window == reinterpret_cast<SDL_Window*>(surface));
    assert(name && !std::strcmp(name, "opengles2"));
    ++renderer_attempts;
    return direct ? SDL_CreateSoftwareRenderer(surface) : nullptr;
}
SDL_Surface* SDL_GetWindowSurface(SDL_Window*) {
    ++borrowed;
    return surface;
}
bool SDL_UpdateWindowSurface(SDL_Window*) {
    ++updates;
    return !fail_update;
}

int main() {
    SDL_UnsetEnvironmentVariable(SDL_GetEnvironment(), SDL_HINT_RENDER_DRIVER);
    SDL_UnsetEnvironmentVariable(SDL_GetEnvironment(), SDL_HINT_FRAMEBUFFER_ACCELERATION);
    stain_ime_focus(stain_env(), 0, nullptr);
    stain_ime_present(true);
    assert(!surface);
    insert("abcdefghijklmno\U0001F311");
    assert(surface && updates == 1 && edits == 1 && position == 17);
    key(SDL_SCANCODE_B);
    key(SDL_SCANCODE_B, false);
    assert(updates == 1 && edits == 1);

    // A full indicator masks additional edits but the callback still sees them.
    insert("b");
    assert(updates == 1 && edits == 2 && position == 18);
    key(SDL_SCANCODE_LEFT);
    assert(updates == 1 && edits == 3 && position == 17);
    key(SDL_SCANCODE_LEFT);
    assert(updates == 2 && edits == 4 && position == 15);
    key(SDL_SCANCODE_A);
    assert(updates == 3 && edits == 4);
    insert("b");
    assert(updates == 4 && edits == 5 && position == 1);

    stain_ime_present(false);
    assert(!surface);
    fail_update = true;
    stain_ime_present(true);
    assert(surface && updates == 5);
    fail_update = false;
    key(SDL_SCANCODE_B, false);
    assert(updates == 6);

    // A configure may replace the target even when the indicator did not
    // change. The old surface must never be used for the next paint.
    for (auto width : {464, 232, 232}) {
        auto replacement = SDL_CreateSurface(width, 32, SDL_PIXELFORMAT_ARGB8888);
        assert(replacement);
        SDL_DestroySurface(surface);
        surface = replacement;
        int before = updates;
        key(SDL_SCANCODE_B, false);
        assert(updates == before + 1);
        key(SDL_SCANCODE_B, false);
        assert(updates == before + 1);
    }
    // Keep focus while moving between tiled and floating workspaces. The
    // render target can be smaller than the popup's logical parent.
    auto resize = [](int w, int h, int scale) {
        logical_w = w;
        logical_h = h;
        SDL_Event e{};
        e.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
        e.window.data1 = (w * scale + 50) / 100;
        e.window.data2 = (h * scale + 50) / 100;
        assert(!stain_ime_event(e, stain_env(), nullptr, edit));
        stain_ime_present(true);
        if (surface) assert(popup_y == h - 44);
    };
    for (int scale : {100, 75}) {
        int before = moves;
        resize(637, 496, scale);
        resize(637, 496, scale);
        resize(1100, 716, scale);
        assert(surface && moves == before + 2);
    }
    fail_move = true;
    resize(637, 496, 75);
    assert(surface);
    resize(200, 496, 75);
    assert(!surface);
    resize(637, 496, 75);
    assert(surface && edits == 5 && position == 1);
    stain_ime_blur();
    stain_ime_present(true);
    assert(!surface && renderer_attempts > 0);

    direct = true;
    int before = renderer_attempts, old_surfaces = borrowed, old_updates = updates;
    stain_ime_focus(stain_env(), 0, nullptr);
    insert("a");
    insert("b");
    assert(surface && renderer_attempts == before + 1);
    assert(borrowed == old_surfaces && updates == old_updates);
    Uint8 r, g, b, a;
    assert(SDL_ReadSurfacePixel(surface, 88, 15, &r, &g, &b, &a));
    assert(r == 222 && g == 230 && b == 243 && a == 255);
    stain_ime_blur();
    stain_ime_present(true);
    assert(!surface && !SDL_GetHint(SDL_HINT_RENDER_DRIVER) && !SDL_GetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION));

    // Explicit driver preferences retain SDL's normal window surface path.
    for (auto hint : {SDL_HINT_RENDER_DRIVER, SDL_HINT_FRAMEBUFFER_ACCELERATION}) {
        assert(SDL_SetHint(hint, "opengl"));
        stain_ime_focus(stain_env(), 0, nullptr);
        insert("x");
        assert(surface && renderer_attempts == before + 1 && !std::strcmp(SDL_GetHint(hint), "opengl"));
        stain_ime_blur();
        stain_ime_present(true);
        assert(SDL_ResetHint(hint));
    }
    assert(updates == old_updates + 2);
    stain_ime_shutdown();
}
