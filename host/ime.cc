#include "ime.h"
#include "display.h"
#include "jni_vm.h"
#include "text_line.h"
#include <EGL/egl.h>
#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

namespace {
// Validate and count UTF-16 code units together. Some SDL versions
// reject valid supplementary characters in SDL_StepUTF8.
int utf16_length(const char* text, size_t size) {
    int units = 0;
    auto p = reinterpret_cast<const unsigned char*>(text);
    auto end = p + size;
    while (p != end) {
        auto lead = *p++;
        ++units;
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return -1;
        int extra = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (end - p < extra) return -1;
        // Exclude overlong sequences, surrogate halves, and values past U+10FFFF.
        if ((lead == 0xe0 && *p < 0xa0) || (lead == 0xed && *p >= 0xa0) ||
            (lead == 0xf0 && *p < 0x90) || (lead == 0xf4 && *p >= 0x90))
            return -1;
        units += extra == 3;
        while (extra--)
            if ((*p++ & 0xc0) != 0x80) return -1;
    }
    return units;
}

// SDL moves by UTF-8 bytes, Android counts UTF-16 units. Keep both
// offsets together so a single key never has to recount the prefix.
struct Offset {
    int byte{}, units{};
};

struct Editor {
    static constexpr int limit = 8192;
    char bytes[limit + 1]{};
    Offset end, cursor;
    jlong id = 0;
    bool all = false;
    std::atomic<bool> active{};
    bool composing = false;
    bool cancel_composition = false;
    bool replace_only = false;
    StainTextBox box;

    void reset(bool focused = false) {
        // Keep focus continuously published when switching fields. Keys
        // arriving during setup will wait for the new text under guard.
        active = focused;
        explicit_bzero(bytes, sizeof(bytes));
        end = cursor = {};
        all = false;
        // A blur and a new focus can arrive between two SDL ticks.
        cancel_composition |= composing;
        composing = replace_only = false;
        id = 0;
        box = {};
    }

    Offset step(Offset pos, int sign) const {
        int next = pos.byte;
        do {
            next += sign;
        } while (next > 0 && next < end.byte && (bytes[next] & 0xc0) == 0x80);
        if (next < 0 || next > end.byte) return pos;
        // Only four-byte scalars occupy two UTF-16 code units.
        return {next, pos.units + sign * (std::abs(next - pos.byte) == 4 ? 2 : 1)};
    }
    void erase(Offset from, Offset to) {
        if (replace_only && !all) return;
        std::memmove(bytes + from.byte, bytes + to.byte, end.byte - to.byte);
        end.byte -= to.byte - from.byte;
        end.units -= to.units - from.units;
        explicit_bzero(bytes + end.byte, to.byte - from.byte);
        cursor = from;
        all = replace_only = false;
    }
    bool insert(const char* input) {
        if (replace_only && !all) return false;
        int n = strnlen(input, limit + 1);
        if (!n || n > limit - (all ? 0 : end.byte)) return false;
        int units = utf16_length(input, n);
        if (units < 0) return false;
        if (all) erase({}, end);
        std::memmove(bytes + cursor.byte + n, bytes + cursor.byte, end.byte - cursor.byte);
        std::memcpy(bytes + cursor.byte, input, n);
        cursor.byte += n;
        cursor.units += units;
        end.byte += n;
        end.units += units;
        return true;
    }
};
std::atomic<bool> dirty{};
std::mutex guard;
Editor editor;

void mark_dirty() {
    // Presentation takes the editor snapshot under guard. Raising
    // the redraw flag does not need a sequentially consistent exchange.
    dirty.store(true, std::memory_order_release);
}
} // namespace
void stain_ime_focus(JNIEnv* env, jlong id, jbyteArray initial, StainTextBox box) {
    std::lock_guard lock(guard);
    editor.reset(true);
    mark_dirty();
    // IDs are opaque, including zero.
    editor.id = id;
    editor.box = box;
    if (!initial) return;
    int n = std::min(env->GetArrayLength(initial), editor.limit + 1);
    if (n <= 0) return;
    env->GetByteArrayRegion(initial, 0, n, reinterpret_cast<jbyte*>(editor.bytes));
    int length = strnlen(editor.bytes, n);
    // Never publish an empty or partial value in place of an initial
    // string we cannot represent. Ctrl+A still allows explicit replacement.
    int units = length > editor.limit ? -1 : utf16_length(editor.bytes, length);
    if (units < 0) {
        explicit_bzero(editor.bytes, n);
        editor.replace_only = true;
        return;
    }
    editor.end = editor.cursor = {length, units};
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
    mark_dirty();
}

bool stain_ime_event(const SDL_Event& event, JNIEnv* env, jclass cls, StainEdit edit) {
    if (event.type == SDL_EVENT_WINDOW_RESIZED || event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
        event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED || event.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
        mark_dirty();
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
    // Gameplay keys normally have no editor. A worker may blur an
    // active field while we wait, so check again under the lock.
    if (!editor.active) return false;
    std::unique_lock lock(guard);
    auto& e = editor;
    if (!e.active) return false;
    if (event.type == SDL_EVENT_TEXT_EDITING) {
        // The IME owns navigation and confirmation while pre-edit text is
        // active. Only committed text belongs in the editor.
        e.composing = event.edit.text && *event.edit.text;
        return true;
    }
    // The optional unplaced indicator may have gained a new surface or
    // been enabled since the last event. A placed line only needs a paint
    // when the text, selection, cursor or layout actually changes.
    if (e.box.width <= 0) mark_dirty();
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
            if (!e.all && (e.replace_only || e.end.byte != 0)) {
                e.all = true;
                mark_dirty();
            }
            return true;
        }
        const int cursor = e.cursor.byte, end = e.end.byte;
        const bool selected = e.all;
        switch (key.scancode) {
            case SDL_SCANCODE_BACKSPACE:
                if (e.all)
                    e.erase({}, e.end);
                else
                    e.erase(e.step(e.cursor, -1), e.cursor);
                break;
            case SDL_SCANCODE_DELETE:
                if (e.all)
                    e.erase({}, e.end);
                else
                    e.erase(e.cursor, e.step(e.cursor, 1));
                break;
            case SDL_SCANCODE_LEFT:
                e.cursor = e.all ? Offset{} : e.step(e.cursor, -1);
                e.all = false;
                break;
            case SDL_SCANCODE_RIGHT:
                e.cursor = e.all ? e.end : e.step(e.cursor, 1);
                e.all = false;
                break;
            case SDL_SCANCODE_HOME:
                e.cursor = {};
                e.all = false;
                break;
            case SDL_SCANCODE_END:
                e.cursor = e.end;
                e.all = false;
                break;
            case SDL_SCANCODE_ESCAPE:
                e.reset();
                mark_dirty();
                return false;
            case SDL_SCANCODE_RETURN:
            case SDL_SCANCODE_KP_ENTER:
                if (key.repeat) return true;
                submit = true;
                break;
            default:
                return true;
        }
        if (!submit && cursor == e.cursor.byte && end == e.end.byte && selected == e.all) return true;
    }
    mark_dirty();
    if (e.replace_only) return true;
    const auto id = e.id;
    const int position = e.cursor.units;
    auto value = env->NewStringUTF(e.bytes);
    // A hide callback can arrive after the next batch of gameplay keys.
    // Release this field under the lock, before the callback can focus another.
    if (submit && value) e.reset();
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

struct Line {
    StainTextBox box;
    std::string value;
    int cursor = 0;
    int height = 0;
    ~Line() { explicit_bzero(value.data(), value.size()); }
};

bool place_line(Line& line, SDL_Rect& area, int w, int h) {
    // Android supplies render pixels. The SDL output can have a different
    // size and aspect ratio, so invert each pointer scale independently.
    int pw, ph;
    stain_display_pixels(&pw, &ph);
    const auto& b = line.box;
    if (w <= 0 || h <= 0 || pw <= 0 || ph <= 0 || b.x >= pw || b.y >= ph) return false;
    const float sx = float(w) / pw, sy = float(h) / ph;
    line.height = int(std::round(std::clamp(b.font * sy, 8.f, 72.f)));
    area.x = int(std::round(b.x * sx));
    area.w = std::min(int(std::round(std::min(b.width * sx, 4096.f))), w - area.x);
    area.h = line.height + 6;
    if (area.w <= 1 || area.h > h) return false;
    const float top = (b.y + b.height * .5f) * sy - area.h * .5f;
    area.y = int(std::round(std::clamp(top, 0.f, float(h - area.h))));
    return true;
}

bool draw_indicator(SDL_Window* tip, Indicator state, const Line& line) {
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
    if (!line.height && destination && destination == canvas.destination && state == canvas.displayed)
        return true;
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
    if (line.height) {
        static const stain::text::Fonts fonts;
        SDL_SetRenderDrawColor(r, 0, 0, 0, 0);
        SDL_RenderClear(r);
        if (!fonts.draw(r, line.value.c_str(), line.cursor, line.height, state.selected)) {
            // SDL's built-in ASCII font is a last resort on minimal desktops.
            SDL_SetRenderDrawColor(r, 242, 242, 244, 255);
            SDL_RenderDebugText(r, 0, 1, line.value.c_str());
        }
    } else {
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
    }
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
    static SDL_Window* input = nullptr;
    static SDL_Rect anchor{};
    static SDL_Rect input_area{};
    static int w = 0, h = 0;
    static bool last_focus = false;
    static bool retry = false;
    bool changed = last_focus != focused || dirty.load();
    // A late Wayland configure can resize the logical parent without a
    // new Android buffer size or another SDL resize event.
    if (focused && (input || changed)) {
        int width, height;
        stain_display_logical_size(&width, &height);
        changed |= width != w || height != h;
        w = width;
        h = height;
    }
    if (!changed && !retry) return;
    retry = false;
    dirty.store(false);
    last_focus = focused;
    Indicator state;
    Line line;
    bool cancel_composition = false;
    if (focused) {
        std::lock_guard lock(guard);
        focused = editor.active;
        cancel_composition = std::exchange(editor.cancel_composition, false);
        state.selected = editor.all;
        line.box = editor.box;
        if (line.box.plain) {
            line.value.assign(editor.bytes, editor.end.byte);
            line.cursor = editor.cursor.byte;
        } else {
            // Never copy an unknown field or credential out of the editor.
            const int visible = line.box.width > 0 ? 128 : 16;
            for (Offset i{}; i.byte < editor.end.byte && state.dots < visible; i = editor.step(i, 1)) {
                if (i.byte < editor.cursor.byte) ++state.caret;
                ++state.dots;
            }
            if (line.box.width > 0) {
                line.value.assign(state.dots, '*');
                line.cursor = state.caret;
            }
        }
    }
    // Keep input methods out of gameplay. SDL's text input state belongs
    // to this thread, even if showKeyboard arrived on an engine worker.
    auto parent = focused ? SDL_GetKeyboardFocus() : nullptr;
    if (input && input != parent) {
        if (input_area.w) SDL_SetTextInputArea(input, nullptr, 0);
        input_area = {};
        SDL_StopTextInput(input);
        input = nullptr;
    } else if (input && cancel_composition) SDL_ClearComposition(input);
    if (parent && !input) {
        if (SDL_StartTextInput(parent)) input = parent;
        else retry = changed;
    }

    bool placed = line.box.width > 0;
    bool show = focused && (placed || (state.dots && SDL_GetHintBoolean("STAIN_IME_INDICATOR", false)));
    if (!tip && !show && !input_area.w) return;

    // X11 can drop keyboard focus even for an unfocusable tooltip.
    const char* driver = SDL_GetCurrentVideoDriver();
    if (!driver || strcmp(driver, "wayland") != 0) return;
    SDL_Rect area{12, h - 44, 232, 32};
    bool fits = show && parent && (placed ? place_line(line, area, w, h) : w >= 256 && h >= 64);
    // A new field can replace chat in one tick, without stopping SDL input.
    SDL_Rect next = fits && placed ? area : SDL_Rect{};
    if (input && !SDL_RectsEqual(&input_area, &next) &&
        SDL_SetTextInputArea(input, next.w ? &next : nullptr, 0)) {
        input_area = next;
    }
    if (!tip && !fits) return;
    PreserveContext previous;
    if (tip && (!fits || anchor.w != area.w || anchor.h != area.h ||
                SDL_GetWindowParent(tip) != parent ||
                ((anchor.x != area.x || anchor.y != area.y) && !SDL_SetWindowPosition(tip, area.x, area.y)))) {
        canvas.reset();
        SDL_DestroyWindow(tip);
        tip = nullptr;
    }
    if (!fits) return;
    if (!tip) {
        if (!retained_gl) retained_gl = SDL_GL_LoadLibrary(nullptr);
        if (!retained_gl) return;
        tip = SDL_CreatePopupWindow(parent, area.x, area.y, area.w, area.h,
                                    SDL_WINDOW_TOOLTIP | SDL_WINDOW_NOT_FOCUSABLE |
                                    (placed ? SDL_WINDOW_TRANSPARENT : 0));
        // Prefer a dedicated GLES renderer to avoid initializing a desktop
        // GL framebuffer on every open. Respect SDL overrides and fall back
        // to the window surface if this driver cannot create it.
        if (tip && !SDL_GetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION) && !SDL_GetHint(SDL_HINT_RENDER_DRIVER))
            canvas.renderer = SDL_CreateRenderer(tip, "opengles2");
    }
    if (tip) {
        anchor = area;
        // Retry a failed presentation once on the next tick. Avoid a
        // permanent redraw loop if the backend stays unavailable.
        retry |= !draw_indicator(tip, state, line) && changed;
    }
}

void stain_ime_shutdown() {
    if (retained_gl) SDL_GL_UnloadLibrary();
    retained_gl = false;
}
