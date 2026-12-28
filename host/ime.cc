#include "ime.h"
#include "jni_vm.h"
#include <EGL/egl.h>
#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

namespace {
struct Editor {
    static constexpr int limit = 8192;
    char bytes[limit + 1]{};
    int end = 0;
    int cursor = 0;
    jlong id = 0;
    bool all = false;
    bool active = false;

    void reset() {
        explicit_bzero(bytes, sizeof(bytes));
        end = cursor = 0;
        all = false;
        active = false;
        id = 0;
    }

    int step(int pos, int sign) const {
        do {
            pos += sign;
        } while (pos > 0 && pos < end && (bytes[pos] & 0xc0) == 0x80);
        return std::clamp(pos, 0, end);
    }
    void erase(int from, int to) {
        std::memmove(bytes + from, bytes + to, end - to);
        explicit_bzero(bytes + end - (to - from), to - from);
        end -= to - from;
        cursor = from;
        all = false;
    }
    void insert(const char* input) {
        int n = strnlen(input, limit + 1);
        if (!n || n > limit - (all ? 0 : end)) return;
        if (all) erase(0, end);
        std::memmove(bytes + cursor + n, bytes + cursor, end - cursor);
        std::memcpy(bytes + cursor, input, n);
        cursor += n;
        end += n;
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
    int n = env->GetArrayLength(initial);
    if (n > 0 && n <= editor.limit) {
        env->GetByteArrayRegion(initial, 0, n, reinterpret_cast<jbyte*>(editor.bytes));
        editor.end = editor.cursor = strnlen(editor.bytes, n);
    }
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
    if (!edit || (event.type != SDL_EVENT_TEXT_INPUT && event.type != SDL_EVENT_KEY_DOWN &&
                  event.type != SDL_EVENT_KEY_UP))
        return false;
    std::unique_lock lock(guard);
    auto& e = editor;
    if (!e.active) return false;
    dirty.store(true);
    bool submit = false;
    if (event.type == SDL_EVENT_TEXT_INPUT) {
        if (!event.text.text) return true;
        e.insert(event.text.text);
    } else {
        if (event.type == SDL_EVENT_KEY_UP) return true;
        switch (event.key.scancode) {
            case SDL_SCANCODE_A:
                if (event.key.mod & SDL_KMOD_CTRL) e.all = true;
                return true;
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
                e.cursor = e.step(e.cursor, -1);
                e.all = false;
                break;
            case SDL_SCANCODE_RIGHT:
                e.cursor = e.step(e.cursor, 1);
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
                submit = true;
                break;
            default:
                return true;
        }
    }
    const auto id = e.id;
    // SDL uses UTF-8 byte positions. Android cursors count UTF-16 code units.
    int position = 0;
    for (int i = 0; i < e.cursor; i = e.step(i, 1))
        position += static_cast<unsigned char>(e.bytes[i]) >= 240 ? 2 : 1;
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

void draw_indicator(SDL_Window* tip, Indicator state) {
    SDL_Surface* surface = nullptr;
    if (!canvas.renderer || canvas.surface) {
        surface = SDL_GetWindowSurface(tip);
        if (!surface) {
            canvas.reset();
            return;
        }
        if (canvas.surface && (canvas.surface->w != surface->w || canvas.surface->h != surface->h ||
                               canvas.surface->format != surface->format))
            canvas.reset();
    }
    // A replacement needs repainting even if the indicator is unchanged.
    auto destination = surface ? SDL_GetSurfaceProperties(surface) : SDL_GetRendererProperties(canvas.renderer);
    if (destination && destination == canvas.destination && state == canvas.displayed) return;
    canvas.destination = 0;
    if (!canvas.renderer) {
        canvas.surface = SDL_CreateSurface(surface->w, surface->h, surface->format);
        if (!canvas.surface) return;
        SDL_SetSurfaceBlendMode(canvas.surface, SDL_BLENDMODE_NONE);
        canvas.renderer = SDL_CreateSoftwareRenderer(canvas.surface);
        if (!canvas.renderer) {
            canvas.reset();
            return;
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
    if (!SDL_RenderPresent(r)) return;
    if (surface && (!SDL_BlitSurface(canvas.surface, nullptr, surface, nullptr) ||
                    !SDL_UpdateWindowSurface(tip))) return;
    canvas.destination = destination;
    canvas.displayed = state;
}
} // namespace

void stain_ime_present(bool focused) {
    static SDL_Window* tip = nullptr;
    static int anchor_height = 0;
    static bool last_focus = false;
    if (last_focus == focused && !dirty.load()) return;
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
        draw_indicator(tip, state);
    }
}

void stain_ime_shutdown() {
    if (retained_gl) SDL_GL_UnloadLibrary();
    retained_gl = false;
}
