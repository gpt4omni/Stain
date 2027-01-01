// Use a real SDL software surface, with no connection to a display server.
#include "display.h"
#include "ime.h"
#include "jni_vm.h"
#include <SDL3/SDL.h>
#include <cassert>
#include <cstring>
#include <initializer_list>
#include <string>
#include <thread>

namespace {
SDL_Surface* surface;
int updates, edits, position, length, renderer_attempts, borrowed;
bool direct;
bool text_active;
bool fail_update, fail_move, fail_start;
int starts, composition_cancels;
const char* video_driver = "wayland";
int logical_w = 1280, logical_h = 720, popup_y, moves;
int render_w, render_h, area_changes;
SDL_Rect input_area{};

void check_area(int x, int y, int w, int h) {
    assert(input_area.x == x && input_area.y == y && input_area.w == w && input_area.h == h);
    assert(surface && surface->w == w && surface->h == h && popup_y == y);
}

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

const char* SDL_GetCurrentVideoDriver() { return video_driver; }
SDL_Window* SDL_GetKeyboardFocus() { return reinterpret_cast<SDL_Window*>(&surface); }
bool SDL_StartTextInput(SDL_Window* win) {
    assert(!text_active && win == SDL_GetKeyboardFocus());
    ++starts;
    if (fail_start) return false;
    text_active = true;
    return true;
}
bool SDL_ClearComposition(SDL_Window* win) {
    assert(text_active && win == SDL_GetKeyboardFocus());
    ++composition_cancels;
    return true;
}
bool SDL_StopTextInput(SDL_Window* win) {
    assert(text_active && win == SDL_GetKeyboardFocus() && !input_area.w);
    text_active = false;
    return true;
}
void stain_display_pixels(int* w, int* h) {
    *w = render_w;
    *h = render_h;
}
void stain_display_logical_size(int* w, int* h) {
    *w = logical_w;
    *h = logical_h;
}
bool SDL_SetTextInputArea(SDL_Window* window, const SDL_Rect* area, int) {
    assert(window == SDL_GetKeyboardFocus());
    ++area_changes;
    input_area = area ? *area : SDL_Rect{};
    return true;
}
bool SDL_GL_LoadLibrary(const char*) { return true; }
void SDL_GL_UnloadLibrary() {}

SDL_Window* SDL_GetWindowParent(SDL_Window*) { return SDL_GetKeyboardFocus(); }
bool SDL_SetWindowPosition(SDL_Window*, int x, int y) {
    assert(x == (input_area.w ? input_area.x : 12));
    ++moves;
    if (fail_move) return false;
    popup_y = y;
    return true;
}
SDL_Window* SDL_CreatePopupWindow(SDL_Window*, int x, int y, int w, int h, SDL_WindowFlags flags) {
    if (flags & SDL_WINDOW_TRANSPARENT)
        assert(x == input_area.x && w == input_area.w && h == input_area.h && y == input_area.y);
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

    // Keep the UTF-16 cursor and end in sync when both sides of a
    // supplementary scalar change, including edits away from the end.
    focus("a\U0001F311\u00a2\u4f60");
    key(SDL_SCANCODE_HOME);
    key(SDL_SCANCODE_RIGHT);
    assert(position == 1 && length == 5);
    key(SDL_SCANCODE_DELETE);
    assert(position == 1 && length == 3);
    insert("\U0001F311\u20ac");
    assert(position == 4 && length == 6);
    key(SDL_SCANCODE_LEFT);
    assert(position == 3 && length == 6);
    key(SDL_SCANCODE_BACKSPACE);
    assert(position == 1 && length == 4);
    key(SDL_SCANCODE_END);
    assert(position == 4 && length == 4);
    key(SDL_SCANCODE_A);
    insert("\U0001F311");
    assert(position == 2 && length == 2);
    key(SDL_SCANCODE_A);
    key(SDL_SCANCODE_DELETE);
    assert(position == 0 && length == 0);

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
    render_w = logical_w * 2;
    render_h = logical_h * 2;
    auto paint = [](const char* value, bool plain) {
        stain_ime_focus(stain_env(), 1, nullptr, {78, 294.5f, 347, 14, 14, plain});
        insert(value);
        assert(surface && text_active);
        check_area(39, 144, 174, 14);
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

    // A 4:3 Android render target stretched across an ultrawide window
    // uses a different factor on each axis. SDL's output density is unrelated.
    logical_w = 1920;
    logical_h = 720;
    render_w = 1280;
    render_h = 960;
    stain_ime_focus(env, 1, nullptr, {80, 400, 300, 24, 16, true});
    insert("x\U0001F311");
    check_area(120, 300, 450, 18);
    assert(position == 3 && length == 3);
    before = updates;
    int old_areas = area_changes;
    key(SDL_SCANCODE_B);
    key(SDL_SCANCODE_B, false);
    insert("\xf0\x9f");
    assert(updates == before && area_changes == old_areas);
    key(SDL_SCANCODE_HOME);
    insert("a");
    key(SDL_SCANCODE_END);
    assert(position == 4 && length == 4 && updates == before + 3);
    int old_edits = edits;
    key(SDL_SCANCODE_END);
    key(SDL_SCANCODE_DELETE);
    assert(edits == old_edits && updates == before + 3 && area_changes == old_areas);
    // A new Android extent can arrive with unchanged desktop dimensions.
    render_w = 771;
    render_h = 603;
    assert(!stain_ime_event(SDL_Event{.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED}, env, nullptr, edit));
    stain_ime_present(true);
    check_area(199, 479, 747, 25);
    // At 1920x1200 output a 125% to 150% scale change can update just the
    // logical window, even if the last configure has no SDL resize event.
    logical_w = 1536;
    logical_h = 960;
    assert(!stain_ime_event(SDL_Event{.type = SDL_EVENT_WINDOW_RESIZED}, env, nullptr, edit));
    stain_ime_present(true);
    check_area(159, 640, 598, 31);
    logical_w = 1280;
    logical_h = 800;
    stain_ime_present(true);
    check_area(133, 533, 498, 27);

    // At half render scale the chat line can touch the bottom-right edge.
    // Keep the caret visible by fitting its padding inside the window.
    logical_w = 1280;
    logical_h = 720;
    render_w = 640;
    render_h = 360;
    stain_ime_focus(env, 2, nullptr, {570, 344, 120, 16, 16, true});
    insert("z");
    check_area(1140, 682, 140, 38);
    // Home can focus an unplaced field before the next frame. Discard the
    // previous chat area and composition while SDL text input remains active.
    send(preedit);
    before = composition_cancels;
    stain_ime_blur();
    stain_ime_focus(env, 3, nullptr);
    stain_ime_present(true);
    assert(text_active && !surface && !input_area.w);
    assert(composition_cancels == before + 1);
    insert("a");
    assert(position == 1 && length == 1);
    key(SDL_SCANCODE_RETURN);
    assert(!text_active && !stain_ime_active());
    // Retry a failed start once even if no more key events arrive. X11
    // can still accept Unicode input without creating a focus-stealing tip.
    video_driver = "x11";
    fail_start = true;
    before = starts;
    stain_ime_focus(env, 4, nullptr, {80, 90, 120, 16, 16, false});
    stain_ime_present(true);
    assert(!text_active);
    fail_start = false;
    stain_ime_present(true);
    assert(text_active && starts == before + 2);
    insert("\u4f60");
    assert(!surface && !input_area.w && position == 1 && length == 1);
    key(SDL_SCANCODE_KP_ENTER);
    assert(!text_active && !stain_ime_active());
    fail_start = true;
    before = starts;
    stain_ime_focus(env, 5, nullptr);
    for (int i = 0; i < 10; ++i) stain_ime_present(true);
    assert(!text_active && starts == before + 2);
    stain_ime_blur();
    stain_ime_present(false);
    // An engine worker switching fields without a blur must never
    // release gameplay keys, even in the middle of a replacement.
    SDL_Event movement{};
    movement.type = SDL_EVENT_KEY_DOWN;
    movement.key.scancode = SDL_SCANCODE_W;
    assert(!stain_ime_event(movement, env, nullptr, edit));
    stain_ime_focus(env, 6, nullptr);
    std::thread transfer([] {
        for (int i = 0; i < 512; ++i) stain_ime_focus(stain_env(), i, nullptr);
    });
    for (int i = 0; i < 512; ++i) {
        assert(stain_ime_active());
        assert(stain_ime_event(movement, env, nullptr, edit));
    }
    transfer.join();
    stain_ime_blur();
    for (auto type : {SDL_EVENT_KEY_DOWN, SDL_EVENT_KEY_UP, SDL_EVENT_TEXT_INPUT, SDL_EVENT_TEXT_EDITING}) {
        SDL_Event e{};
        e.type = type;
        assert(!stain_ime_event(e, env, nullptr, edit));
    }
    stain_ime_present(false);
    stain_ime_shutdown();
}
