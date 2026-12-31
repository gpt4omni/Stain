#pragma once

#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <dlfcn.h>

namespace stain::text {
// PangoCairo is already provided by the desktop GTK installation. Look it
// up on the first visible edit so headless clients and minimal installations
// do not need a new dynamic dependency. Never give it a password.
struct Fonts {
    struct Rect { int x, y, width, height; };
    void* library = dlopen("libpangocairo-1.0.so.0", RTLD_NOW | RTLD_LOCAL);

    template<class F> F load(const char* name) {
        return library ? reinterpret_cast<F>(dlsym(library, name)) : nullptr;
    }
    using P = void*;
    P (*image)(unsigned char*, int, int, int, int) =
        load<decltype(image)>("cairo_image_surface_create_for_data");
    void (*release)(P) = load<decltype(release)>("cairo_surface_destroy");
    P (*create)(P) = load<decltype(create)>("cairo_create");
    void (*destroy)(P) = load<decltype(destroy)>("cairo_destroy");
    void (*color)(P, double, double, double, double) = load<decltype(color)>("cairo_set_source_rgba");
    void (*move)(P, double, double) = load<decltype(move)>("cairo_move_to");
    void (*rect)(P, double, double, double, double) = load<decltype(rect)>("cairo_rectangle");
    void (*fill)(P) = load<decltype(fill)>("cairo_fill");
    P (*layout)(P) = load<decltype(layout)>("pango_cairo_create_layout");
    P (*font)(const char*) = load<decltype(font)>("pango_font_description_from_string");
    void (*free_font)(P) = load<decltype(free_font)>("pango_font_description_free");
    void (*size)(P, double) = load<decltype(size)>("pango_font_description_set_absolute_size");
    void (*apply)(P, P) = load<decltype(apply)>("pango_layout_set_font_description");
    void (*line)(P, int) = load<decltype(line)>("pango_layout_set_single_paragraph_mode");
    void (*text)(P, const char*, int) = load<decltype(text)>("pango_layout_set_text");
    void (*measure)(P, int*, int*) = load<decltype(measure)>("pango_layout_get_pixel_size");
    void (*caret)(P, int, Rect*, Rect*) = load<decltype(caret)>("pango_layout_get_cursor_pos");
    void (*paint)(P, P) = load<decltype(paint)>("pango_cairo_show_layout");
    void (*unref)(P) = load<decltype(unref)>("g_object_unref");

    bool available() const {
        return image && release && create && destroy && color && move && rect && fill && layout && font &&
               free_font && size && apply && line && text && measure && caret && paint && unref;
    }

    bool draw(SDL_Renderer* renderer, const char* bytes, int cursor, int height, bool selected) const {
        int w, h;
        if (!available() || !SDL_GetRenderOutputSize(renderer, &w, &h) ||
            w < 2 || h < 2 || w > 8192 || h > 512) return false;
        auto buffer = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_ARGB8888);
        if (!buffer) return false;
        // Cairo's native-endian premultiplied ARGB32 matches the Wayland buffer.
        SDL_FillSurfaceRect(buffer, nullptr, 0);
        auto surface = image(static_cast<unsigned char*>(buffer->pixels), 0, w, h, buffer->pitch);
        auto ctx = create(surface);
        auto field = layout(ctx);
        auto face = font("Sans");
        size(face, 1024. * std::clamp(height, 1, h));
        apply(field, face);
        free_font(face);
        line(field, true);
        text(field, bytes, -1);
        int width, line_height;
        measure(field, &width, &line_height);
        Rect pos{};
        caret(field, cursor, &pos, nullptr);
        int x = pos.x / 1024;
        int offset = std::max(0, x - w + 3);
        if (selected) {
            color(ctx, .16, .35, .59, 1.);
            rect(ctx, -offset, 1, width, h - 2);
        } else {
            color(ctx, .93, .93, .94, 1.);
            rect(ctx, x - offset, 1, std::max(1, height / 12), h - 2);
        }
        fill(ctx);
        move(ctx, -offset, std::floor((h - line_height) * .5));
        color(ctx, .965, .965, .98, 1.);
        paint(ctx, field);
        unref(field);
        destroy(ctx);
        release(surface);
        SDL_SetSurfaceBlendMode(buffer, SDL_BLENDMODE_NONE);
        auto texture = SDL_CreateTextureFromSurface(renderer, buffer);
        SDL_DestroySurface(buffer);
        if (!texture) return false;
        auto ok = SDL_RenderTexture(renderer, texture, nullptr, nullptr);
        SDL_DestroyTexture(texture);
        return ok;
    }
};
} // namespace stain::text
