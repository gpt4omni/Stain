#pragma once
#include <EGL/egl.h>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <string_view>

namespace stain {
struct Extent {
    uint32_t width, height;
    bool operator==(const Extent&) const = default;
};

// Match the launcher's canonical WIDTHxHEIGHT syntax. An empty extent
// leaves the render target tied to the SDL drawable (logical or native).
inline Extent fixed_resolution(std::string_view value) {
    if (value.size() < 7 || value.size() > 9 || value.front() == '0') return {};
    const auto end = value.data() + value.size();
    Extent size{};
    auto w = std::from_chars(value.data(), end, size.width);
    if (w.ec != std::errc{} || size.width < 320 || size.width > 7680 ||
        end - w.ptr < 2 || *w.ptr != 'x' || w.ptr[1] == '0') return {};
    auto h = std::from_chars(w.ptr + 1, end, size.height);
    if (h.ec != std::errc{} || h.ptr != end || size.height < 180 || size.height > 4320) return {};
    return size; // At most 7680 * 4320 = 33,177,600 pixels.
}

struct SurfaceCapabilities {
    uint32_t min_images, max_images;
    Extent current, minimum, maximum;
    uint32_t max_layers, transforms, transform, alpha, usage;
};
static_assert(sizeof(SurfaceCapabilities) == 52);

// Wayland lets the application choose its swapchain extent. Android clients
// expect the surface to report its current pixel size, including HiDPI scale.
inline void resolve_extent(SurfaceCapabilities& caps, Extent pixels) {
    if (caps.current.width != UINT32_MAX || caps.current.height != UINT32_MAX) return;
    caps.current.width = std::clamp(pixels.width, caps.minimum.width, caps.maximum.width);
    caps.current.height = std::clamp(pixels.height, caps.minimum.height, caps.maximum.height);
}

// EGL can report the previous Wayland buffer size until the first swap.
// Clients caching that result in the resize callback draw only a corner.
// Limit corrections to the active window, leaving offscreen surfaces alone.
class EglWindow {
    std::atomic<EGLSurface> active{};
    std::atomic<EGLSurface> unbound{};
public:
    void created(EGLSurface surface) {
        if (surface) {
            active = surface;
            unbound = surface;
        }
    }
    void destroyed(EGLSurface surface) {
        active.compare_exchange_strong(surface, EGL_NO_SURFACE);
    }
    void clear() { active = EGL_NO_SURFACE; }
    bool current(EGLSurface surface) const { return surface && surface == active.load(); }
    // A failed bind, a pbuffer, or a retired window cannot claim the first bind.
    bool first_bind(EGLSurface surface) {
        return current(surface) && unbound.compare_exchange_strong(surface, EGL_NO_SURFACE);
    }
    EGLBoolean resolve(EGLBoolean success, EGLSurface surface, EGLint attribute,
                       EGLint* value, Extent pixels) const {
        if (success && (attribute == EGL_WIDTH || attribute == EGL_HEIGHT) && current(surface))
            *value = EGLint(attribute == EGL_WIDTH ? pixels.width : pixels.height);
        return success;
    }
};
}
