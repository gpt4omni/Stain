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
        if (context != EGL_NO_CONTEXT && context != eglGetCurrentContext()) {
            SDL_GL_MakeCurrent(nullptr, nullptr);
            eglBindAPI(api);
            eglMakeCurrent(display, draw, read, context);
        } else if (api != eglQueryAPI()) {
            eglBindAPI(api);
        }
    }
};

// No text is sent to the tooltip. Only the number of dots and the cursor
// offset leave the editor.
void draw_indicator(SDL_Window* tip, int count, int caret, bool selected) {
    SDL_Surface* surface = SDL_GetWindowSurface(tip);
    if (!surface) return;
    SDL_Renderer* r = SDL_CreateSoftwareRenderer(surface);
    if (!r) return;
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
    constexpr int visible = 16;
    int first = std::max(0, caret - visible);
    int dots = std::min(visible, count - first);
    if (selected) rectangle(74, 6, 9 * dots + 2, 20);
    SDL_SetRenderDrawColor(r, 222, 230, 243, 255);
    for (int i = 0; i < dots; i++) {
        int x = 78 + 9 * i;
        rectangle(x, 15, 5, 3);
        rectangle(x + 1, 14, 3, 5);
    }
    SDL_SetRenderDrawColor(r, 130, 222, 207, 255);
    rectangle(75 + 9 * (caret - first), 9, 2, 15);
    SDL_RenderPresent(r);
    SDL_DestroyRenderer(r);
    SDL_UpdateWindowSurface(tip);
}
} // namespace

void stain_ime_present(bool focused) {
    static SDL_Window* tip = nullptr;
    static bool last_focus = false;
    if (!dirty.exchange(false) && last_focus == focused) return;
    last_focus = focused;
    int count = 0, caret = 0;
    bool selected = false;
    if (focused) {
        std::lock_guard lock(guard);
        focused = editor.active;
        selected = editor.all;
        for (int i = 0; i < editor.end; i = editor.step(i, 1)) {
            if (i < editor.cursor) ++caret;
            ++count;
        }
    }
    if (!focused) {
        if (tip) {
            PreserveContext previous;
            SDL_DestroyWindow(tip);
            tip = nullptr;
        }
        return;
    }

    // X11 can drop keyboard focus even for an unfocusable tooltip.
    const char* driver = SDL_GetCurrentVideoDriver();
    if (!driver || strcmp(driver, "wayland") != 0) return;
    PreserveContext previous;
    if (!tip && count) {
        auto parent = SDL_GetKeyboardFocus();
        if (!parent) return;
        int w, h;
        if (!SDL_GetWindowSize(parent, &w, &h) || w < 256 || h < 64) return;
        if (!retained_gl) retained_gl = SDL_GL_LoadLibrary(nullptr);
        if (!retained_gl) return;
        tip = SDL_CreatePopupWindow(parent, 12, h - 44, 232, 32,
                                    SDL_WINDOW_TOOLTIP | SDL_WINDOW_NOT_FOCUSABLE);
    }
    if (tip) draw_indicator(tip, count, caret, selected);
}

void stain_ime_shutdown() {
    if (retained_gl) SDL_GL_UnloadLibrary();
    retained_gl = false;
}
