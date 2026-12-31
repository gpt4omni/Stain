// Use a real SDL software surface, with no connection to a display server.
#include "ime.h"
#include "jni_vm.h"
#include <SDL3/SDL.h>
#include <cassert>
#include <cstring>
#include <initializer_list>
#include <string>

namespace {
SDL_Surface* surface;
int updates, edits, position, length, renderer_attempts, borrowed;
bool direct;
bool text_active;
bool fail_update, fail_move;
int logical_w = 1280, logical_h = 720, popup_y, moves;

void edit(JNIEnv* env, jclass, jlong, jstring value, jboolean, jint cursor) {
    ++edits;
    position = cursor;
    length = env->GetStringLength(value);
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
bool SDL_StartTextInput(SDL_Window* win) {
    assert(!text_active && win == SDL_GetKeyboardFocus());
    text_active = true;
    return true;
}
bool SDL_StopTextInput(SDL_Window* win) {
    assert(text_active && win == SDL_GetKeyboardFocus());
    text_active = false;
    return true;
}
bool SDL_GetWindowSizeInPixels(SDL_Window*, int* w, int* h) {
    *w = logical_w * 2;
    *h = logical_h * 2;
    return true;
}
bool SDL_SetTextInputArea(SDL_Window*, const SDL_Rect* area, int) {
    assert(area->x == 39 && area->w == 174 && area->y == 144);
    return true;
}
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
SDL_Window* SDL_CreatePopupWindow(SDL_Window*, int x, int y, int w, int h, SDL_WindowFlags flags) {
    if (flags & SDL_WINDOW_TRANSPARENT)
        assert(x == 39 && w == 174 && h == 14 && y == 144);
    else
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
    SDL_UnsetEnvironmentVariable(SDL_GetEnvironment(), "STAIN_IME_INDICATOR");
    SDL_UnsetEnvironmentVariable(SDL_GetEnvironment(), SDL_HINT_RENDER_DRIVER);
    SDL_UnsetEnvironmentVariable(SDL_GetEnvironment(), SDL_HINT_FRAMEBUFFER_ACCELERATION);
    assert(!stain_ime_active());
    stain_ime_focus(stain_env(), 0, nullptr);
    assert(stain_ime_active());
    stain_ime_present(true);
    assert(!surface && text_active);
    insert("abcdefghijklmno\U0001F311");
    // A commit updates the engine once, with no second window by default.
    assert(!surface && !renderer_attempts && !updates && edits == 1 && position == 17);

    assert(SDL_SetHint("STAIN_IME_INDICATOR", "1"));
    key(SDL_SCANCODE_B);
    assert(surface && updates == 1 && edits == 1 && position == 17);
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
    assert(!surface && !text_active);
    fail_update = true;
    stain_ime_present(true);
    assert(surface && updates == 5);
    fail_update = false;
    key(SDL_SCANCODE_B, false);
    assert(updates == 6);

    // A transient failure after the final edit should recover on the
    // next tick, even if there are no more keyboard events.
    int start = updates;
    fail_update = true;
    insert("x");
    fail_update = false;
    stain_ime_present(true);
    assert(updates == start + 2);
    // A persistent failure must not turn into work on every idle tick.
    fail_update = true;
    key(SDL_SCANCODE_BACKSPACE);
    for (int i = 0; i < 10; ++i) stain_ime_present(true);
    assert(updates == start + 4);
    fail_update = false;
    key(SDL_SCANCODE_B, false);
    assert(updates == start + 5);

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
    assert(surface && edits == 7 && position == 1);
    stain_ime_blur();
    stain_ime_present(true);
    assert(!surface && renderer_attempts > 0 && !stain_ime_active());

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
    assert(SDL_ResetHint("STAIN_IME_INDICATOR"));
    // Padding in an initial byte array must not reappear after replacing
    // its NUL terminator with the first character typed.
    auto env = stain_env();
    constexpr jbyte bytes[] = {'a', 0, 'b', 'c'};
    auto initial = env->NewByteArray(sizeof(bytes));
    env->SetByteArrayRegion(initial, 0, sizeof(bytes), bytes);
    stain_ime_focus(env, 0, initial);
    insert("x");
    assert(position == 2 && length == 2);

    // A plain arrow collapses a selection to its edge, regardless of where
    // the caret was when the user selected all.
    insert("\U0001F311");
    key(SDL_SCANCODE_A);
    key(SDL_SCANCODE_LEFT);
    assert(position == 0 && length == 4);
    key(SDL_SCANCODE_A);
    key(SDL_SCANCODE_RIGHT);
    assert(position == 4 && length == 4);

    // AZERTY swaps the physical A and Q positions. Ctrl+Alt can be AltGr.
    SDL_Event chord{};
    chord.type = SDL_EVENT_KEY_DOWN;
    chord.key.mod = SDL_KMOD_CTRL;
    chord.key.scancode = SDL_SCANCODE_A;
    chord.key.key = SDLK_Q;
    send(chord);
    insert("b");
    assert(position == 5 && length == 5);
    chord.key.scancode = SDL_SCANCODE_Q;
    chord.key.key = SDLK_A;
    send(chord);
    insert("c");
    assert(position == 1 && length == 1);
    chord.key.scancode = SDL_SCANCODE_A;
    chord.key.mod |= SDL_KMOD_ALT;
    send(chord);
    insert("d");
    assert(position == 2 && length == 2);

    // Some backends still send key-down events for an active composition.
    SDL_Event preedit{};
    preedit.type = SDL_EVENT_TEXT_EDITING;
    preedit.edit.text = "ni";
    send(preedit);
    before = edits;
    for (auto code : {SDL_SCANCODE_BACKSPACE, SDL_SCANCODE_LEFT, SDL_SCANCODE_A,
                      SDL_SCANCODE_ESCAPE, SDL_SCANCODE_RETURN})
        key(code);
    assert(edits == before);
    insert("\u4f60");
    assert(!surface && edits == before + 1 && position == 3 && length == 3);
    key(SDL_SCANCODE_RETURN);
    assert(!stain_ime_active() && edits == before + 2);
    // Enter repeats must not submit a newly focused editor.
    stain_ime_focus(env, 0, nullptr);
    insert("abc");
    SDL_Event held{};
    held.type = SDL_EVENT_KEY_DOWN;
    held.key.scancode = SDL_SCANCODE_RETURN;
    held.key.repeat = true;
    send(held);
    assert(edits == before + 3 && stain_ime_active());

    // Cancellation and a lost focus both end pre-edit without a commit.
    send(preedit);
    preedit.edit.text = "";
    send(preedit);
    key(SDL_SCANCODE_LEFT);
    assert(position == 2);
    preedit.edit.text = "ni";
    send(preedit);
    assert(!stain_ime_event(SDL_Event{.type = SDL_EVENT_WINDOW_FOCUS_LOST}, env, nullptr, edit));
    key(SDL_SCANCODE_RIGHT);
    assert(position == 3);

    // Rejected edits are atomic, including when text is selected.
    key(SDL_SCANCODE_A);
    before = edits;
    for (auto text : {"", "\xf0\x9f", "\xc0\x80", "\xed\xa0\x80", "\xf4\x90\x80\x80"})
        insert(text);
    insert(std::string(8193, 'x').c_str());
    assert(edits == before);
    insert("\ufffd\U00020000\U0010ffff");
    assert(edits == before + 1 && length == 5 && position == 5);

    auto focus = [env](const std::string& s) {
        auto a = env->NewByteArray(s.size());
        env->SetByteArrayRegion(a, 0, s.size(), reinterpret_cast<const jbyte*>(s.data()));
        stain_ime_focus(env, 0, a);
    };
    focus(std::string(8192, 'x') + '\0');
    before = edits;
    insert("x");
    assert(edits == before);
    key(SDL_SCANCODE_BACKSPACE);
    assert(position == 8191 && length == 8191);

    // Walk across all UTF-8 widths at the end of a full buffer. Only the
    // four-byte character uses two UTF-16 positions.
    focus(std::string(8182, 'x') + "a\u00a2\u20ac\U0001F311");
    for (int expected : {8185, 8184, 8183, 8182}) {
        key(SDL_SCANCODE_LEFT);
        assert(position == expected && length == 8187);
    }
    for (int expected : {8183, 8184, 8185, 8187}) {
        key(SDL_SCANCODE_RIGHT);
        assert(position == expected && length == 8187);
    }

    // A field that cannot fit must survive navigation and Enter. Allow
    // a replacement only after an explicit select-all.
    for (auto& s : {std::string(8193, 'x'), std::string("a\xf0\x9f")}) {
        focus(s);
        before = edits;
        insert("x");
        key(SDL_SCANCODE_BACKSPACE);
        key(SDL_SCANCODE_HOME);
        key(SDL_SCANCODE_RETURN);
        key(SDL_SCANCODE_A);
        key(SDL_SCANCODE_LEFT);
        insert("x");
        assert(edits == before);
        key(SDL_SCANCODE_A);
        insert("x");
        assert(edits == before + 1 && position == 1 && length == 1);
    }
    stain_ime_blur();
    stain_ime_present(false);
    assert(!text_active);
    // A renderer can only tell two equal-length values apart in a known
    // plain field. The surface remains correctly positioned at 2x density.
    auto paint = [](const char* value, bool plain) {
        stain_ime_focus(stain_env(), 1, nullptr, {78, 294.5f, 347, 14, 14, plain});
        insert(value);
        assert(surface && text_active);
        std::string pixels(static_cast<const char*>(surface->pixels), surface->pitch * surface->h);
        stain_ime_blur();
        stain_ime_present(true);
        assert(!surface && !text_active);
        return pixels;
    };
    for (bool gpu : {true, false}) {
        direct = gpu;
        auto masked = paint("test", false);
        assert(masked == paint("else", false));
        auto plain = paint("test", true);
        assert(plain != masked && plain != paint("else", true));
    }
    stain_ime_shutdown();
}
