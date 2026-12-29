#include "ime.h"
#include "jni_vm.h"
#include <EGL/egl.h>
#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

namespace {
// Keep cursor steps and UTF-16 conversion in agreement. Some SDL versions
// reject valid supplementary characters in SDL_StepUTF8.
bool valid_utf8(const char* text, size_t size) {
    auto p = reinterpret_cast<const unsigned char*>(text);
    auto end = p + size;
    while (p != end) {
        auto lead = *p++;
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return false;
        int extra = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (end - p < extra) return false;
        // Exclude overlong sequences, surrogate halves, and values past U+10FFFF.
        if ((lead == 0xe0 && *p < 0xa0) || (lead == 0xed && *p >= 0xa0) ||
            (lead == 0xf0 && *p < 0x90) || (lead == 0xf4 && *p >= 0x90))
            return false;
        while (extra--)
            if ((*p++ & 0xc0) != 0x80) return false;
    }
    return true;
}

struct Editor {
    static constexpr int limit = 8192;
    char bytes[limit + 1]{};
    int end = 0;
    int cursor = 0;
    jlong id = 0;
    bool all = false;
    std::atomic<bool> active{};
    bool composing = false;
    bool replace_only = false;

    void reset() {
        explicit_bzero(bytes, sizeof(bytes));
        end = cursor = 0;
        all = false;
        active = composing = replace_only = false;
        id = 0;
    }

    int step(int pos, int sign) const {
        do {
            pos += sign;
        } while (pos > 0 && pos < end && (bytes[pos] & 0xc0) == 0x80);
        return std::clamp(pos, 0, end);
    }
    void erase(int from, int to) {
        if (replace_only && !all) return;
        std::memmove(bytes + from, bytes + to, end - to);
        explicit_bzero(bytes + end - (to - from), to - from);
        end -= to - from;
        cursor = from;
        all = replace_only = false;
    }
    bool insert(const char* input) {
        if (replace_only && !all) return false;
        int n = strnlen(input, limit + 1);
        if (!n || n > limit - (all ? 0 : end) || !valid_utf8(input, n)) return false;
        if (all) erase(0, end);
        std::memmove(bytes + cursor + n, bytes + cursor, end - cursor);
        std::memcpy(bytes + cursor, input, n);
        cursor += n;
        end += n;
        return true;
    }
};
std::atomic<bool> dirty{};
std::mutex guard;
Editor editor;
} // namespace
void stain_ime_focus(JNIEnv* env, jlong id, jbyteArray initial) {
    std::lock_guard lock(guard);
    editor.reset();
    dirty.store(true);
    // IDs are opaque, including zero. Only a hide notification ends focus.
    editor.id = id;
    editor.active = true;
    if (!initial) return;
    int n = std::min(env->GetArrayLength(initial), editor.limit + 1);
    if (n <= 0) return;
    env->GetByteArrayRegion(initial, 0, n, reinterpret_cast<jbyte*>(editor.bytes));
    int length = strnlen(editor.bytes, n);
    // Never publish an empty or partial value in place of an initial
    // string we cannot represent. Ctrl+A still allows explicit replacement.
    if (length > editor.limit || !valid_utf8(editor.bytes, length)) {
        explicit_bzero(editor.bytes, n);
        editor.replace_only = true;
        return;
    }
    editor.end = editor.cursor = length;
    // Insert relies on a zero-filled tail. Discard bytes after the
    // terminator so the next edit cannot bring them back.
    if (length < n) explicit_bzero(editor.bytes + length, n - length);
}

bool stain_ime_active() {
    return editor.active.load(std::memory_order_relaxed);
}

void stain_ime_blur() {
    std::lock_guard lock(guard);
    editor.reset();
    dirty.store(true);
}

bool stain_ime_event(const SDL_Event& event, JNIEnv* env, jclass cls, StainEdit edit) {
    if (event.type == SDL_EVENT_WINDOW_RESIZED || event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
        event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED || event.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
        dirty.store(true);
        return false;
    }
    if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST || event.type == SDL_EVENT_WINDOW_MINIMIZED ||
        event.type == SDL_EVENT_WINDOW_HIDDEN) {
        std::lock_guard lock(guard);
        editor.composing = false;
        return false;
    }
    if (!edit || (event.type != SDL_EVENT_TEXT_INPUT && event.type != SDL_EVENT_TEXT_EDITING &&
                  event.type != SDL_EVENT_KEY_DOWN && event.type != SDL_EVENT_KEY_UP))
        return false;
    std::unique_lock lock(guard);
    auto& e = editor;
    if (!e.active) return false;
    if (event.type == SDL_EVENT_TEXT_EDITING) {
        // The IME owns navigation and confirmation while pre-edit text is
        // active. Only committed text belongs in the editor.
        e.composing = event.edit.text && *event.edit.text;
        return true;
    }
    dirty.store(true);
    bool submit = false;
    if (event.type == SDL_EVENT_TEXT_INPUT) {
        if (!event.text.text) return true;
        e.composing = false;
        if (!e.insert(event.text.text)) return true;
    } else {
        if (event.type == SDL_EVENT_KEY_UP || e.composing) return true;
        // Shortcuts follow the text layout, unlike physical gameplay keys.
        // A Ctrl+Alt chord may be AltGr on international layouts.
        const auto& key = event.key;
        if ((key.mod & SDL_KMOD_CTRL) && !(key.mod & (SDL_KMOD_ALT | SDL_KMOD_MODE | SDL_KMOD_GUI)) &&
            (key.key == SDLK_A || (key.key == SDLK_UNKNOWN && key.scancode == SDL_SCANCODE_A))) {
            e.all = e.replace_only || e.end != 0;
            return true;
        }
        switch (key.scancode) {
            case SDL_SCANCODE_BACKSPACE:
                if (e.all)
                    e.erase(0, e.end);
                else
                    e.erase(e.step(e.cursor, -1), e.cursor);
                break;
            case SDL_SCANCODE_DELETE:
                if (e.all)
                    e.erase(0, e.end);
                else
                    e.erase(e.cursor, e.step(e.cursor, 1));
                break;
            case SDL_SCANCODE_LEFT:
                e.cursor = e.all ? 0 : e.step(e.cursor, -1);
                e.all = false;
                break;
            case SDL_SCANCODE_RIGHT:
                e.cursor = e.all ? e.end : e.step(e.cursor, 1);
                e.all = false;
                break;
            case SDL_SCANCODE_HOME:
                e.cursor = 0;
                e.all = false;
                break;
            case SDL_SCANCODE_END:
                e.cursor = e.end;
                e.all = false;
                break;
            case SDL_SCANCODE_ESCAPE:
                e.reset();
                return false;
            case SDL_SCANCODE_RETURN:
            case SDL_SCANCODE_KP_ENTER:
                if (key.repeat) return true;
                submit = true;
                break;
            default:
                return true;
        }
    }
    if (e.replace_only) return true;
    const auto id = e.id;
    // SDL uses UTF-8 byte positions. Android cursors count UTF-16 code units.
    int position = 0;
    // Validated UTF-8 has one lead byte per scalar. Supplementary
    // scalars occupy an additional UTF-16 code unit.
    for (int i = 0; i < e.cursor; ++i) {
        const auto c = static_cast<unsigned char>(e.bytes[i]);
        position += ((c & 0xc0) != 0x80) + (c >= 0xf0);
    }
    auto value = env->NewStringUTF(e.bytes);
    // The callback may synchronously focus a different editor.
    lock.unlock();
    edit(env, cls, id, value, submit, position);
    stain_release_string(value);
    return true;
}

namespace {
// The tooltip and the renderer share the Wayland EGL display. Letting SDL
// unload its GL library when the tooltip closes can terminate that display.
bool retained_gl = false;

// SDL can use EGL to present a software surface on Wayland. Restore any
// application context after creating, updating or closing the tooltip.
struct PreserveContext {
    EGLenum api = eglQueryAPI();
    EGLContext context = eglGetCurrentContext();
    EGLDisplay display = eglGetCurrentDisplay();
    EGLSurface draw = eglGetCurrentSurface(EGL_DRAW);
    EGLSurface read = eglGetCurrentSurface(EGL_READ);

    ~PreserveContext() {
        if (context != eglGetCurrentContext()) {
            SDL_GL_MakeCurrent(nullptr, nullptr);
            eglBindAPI(api);
            if (context != EGL_NO_CONTEXT) eglMakeCurrent(display, draw, read, context);
        } else if (api != eglQueryAPI()) {
            eglBindAPI(api);
        }
    }
};

// Only the visible geometry leaves the editor. Once the caret scrolls
// past the last dot, the masked strip looks the same at every offset.
struct Indicator {
    int dots = 0;
    int caret = 0;
    bool selected = false;
    bool operator==(const Indicator&) const = default;
};

// A tooltip owns its renderer. If GLES is unavailable, keep a private
// software canvas since SDL may replace its window surface.
struct Canvas {
    SDL_Surface* surface{};
    SDL_Renderer* renderer{};
    SDL_PropertiesID destination{};
    Indicator displayed{};

    void reset() {
        if (renderer) SDL_DestroyRenderer(renderer);
        if (surface) SDL_DestroySurface(surface);
        *this = {};
    }
} canvas;

bool draw_indicator(SDL_Window* tip, Indicator state) {
    SDL_Surface* surface = nullptr;
    if (!canvas.renderer || canvas.surface) {
        surface = SDL_GetWindowSurface(tip);
        if (!surface) {
            canvas.reset();
            return false;
        }
        if (canvas.surface && (canvas.surface->w != surface->w || canvas.surface->h != surface->h ||
                               canvas.surface->format != surface->format))
            canvas.reset();
    }
    // A replacement needs repainting even if the indicator is unchanged.
    auto destination = surface ? SDL_GetSurfaceProperties(surface) : SDL_GetRendererProperties(canvas.renderer);
    if (destination && destination == canvas.destination && state == canvas.displayed) return true;
    canvas.destination = 0;
    if (!canvas.renderer) {
        canvas.surface = SDL_CreateSurface(surface->w, surface->h, surface->format);
        if (!canvas.surface) return false;
        SDL_SetSurfaceBlendMode(canvas.surface, SDL_BLENDMODE_NONE);
        canvas.renderer = SDL_CreateSoftwareRenderer(canvas.surface);
        if (!canvas.renderer) {
            canvas.reset();
            return false;
        }
    }
    SDL_Renderer* r = canvas.renderer;
    auto rectangle = [r](float x, float y, float w, float h) {
        SDL_FRect area{x, y, w, h};
        SDL_RenderFillRect(r, &area);
    };
    SDL_SetRenderDrawColor(r, 20, 24, 32, 255);
    SDL_RenderClear(r);
    SDL_SetRenderDrawColor(r, 130, 222, 207, 255);
    SDL_RenderDebugText(r, 12, 12, "STAIN");
    SDL_SetRenderDrawColor(r, 69, 78, 87, 255);
    rectangle(64, 7, 1, 18);
    if (state.selected) rectangle(74, 6, 9 * state.dots + 2, 20);
    SDL_SetRenderDrawColor(r, 222, 230, 243, 255);
    for (int i = 0; i < state.dots; i++) {
        int x = 78 + 9 * i;
        rectangle(x, 15, 5, 3);
        rectangle(x + 1, 14, 3, 5);
    }
    SDL_SetRenderDrawColor(r, 130, 222, 207, 255);
    rectangle(75 + 9 * state.caret, 9, 2, 15);
    if (!SDL_RenderPresent(r)) return false;
    if (surface && (!SDL_BlitSurface(canvas.surface, nullptr, surface, nullptr) ||
                    !SDL_UpdateWindowSurface(tip))) return false;
    canvas.destination = destination;
    canvas.displayed = state;
    return true;
}
} // namespace

void stain_ime_present(bool focused) {
    static SDL_Window* tip = nullptr;
    static int anchor_height = 0;
    static bool last_focus = false;
    static bool retry = false;
    bool changed = last_focus != focused || dirty.load();
    if (!changed && !retry) return;
    retry = false;
    dirty.store(false);
    last_focus = focused;
    Indicator state;
    if (focused) {
        std::lock_guard lock(guard);
        focused = editor.active;
        state.selected = editor.all;
        constexpr int visible = 16;
        for (int i = 0; i < editor.end && state.dots < visible; i = editor.step(i, 1)) {
            if (i < editor.cursor) ++state.caret;
            ++state.dots;
        }
    }
    if (!tip && (!focused || !state.dots)) return;

    // X11 can drop keyboard focus even for an unfocusable tooltip.
    const char* driver = SDL_GetCurrentVideoDriver();
    if (!driver || strcmp(driver, "wayland") != 0) return;
    PreserveContext previous;
    // Tooltip offsets use parent window units, even on scaled render targets.
    auto parent = tip ? SDL_GetWindowParent(tip) : SDL_GetKeyboardFocus();
    int w, h;
    bool fits = focused && parent && SDL_GetWindowSize(parent, &w, &h) && w >= 256 && h >= 64;
    if (tip && (!fits || (h != anchor_height && !SDL_SetWindowPosition(tip, 12, h - 44)))) {
        canvas.reset();
        SDL_DestroyWindow(tip);
        tip = nullptr;
    }
    if (!fits) return;
    if (!tip && state.dots) {
        if (!retained_gl) retained_gl = SDL_GL_LoadLibrary(nullptr);
        if (!retained_gl) return;
        tip = SDL_CreatePopupWindow(parent, 12, h - 44, 232, 32,
                                    SDL_WINDOW_TOOLTIP | SDL_WINDOW_NOT_FOCUSABLE);
        // Prefer a dedicated GLES renderer to avoid initializing a desktop
        // GL framebuffer on every open. Respect SDL overrides and fall back
        // to the window surface if this driver cannot create it.
        if (tip && !SDL_GetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION) && !SDL_GetHint(SDL_HINT_RENDER_DRIVER))
            canvas.renderer = SDL_CreateRenderer(tip, "opengles2");
    }
    if (tip) {
        anchor_height = h;
        // Retry a failed presentation once on the next tick. Avoid a
        // permanent redraw loop if the backend stays unavailable.
        retry = !draw_indicator(tip, state) && changed;
    }
}

void stain_ime_shutdown() {
    if (retained_gl) SDL_GL_UnloadLibrary();
    retained_gl = false;
}
