#pragma once
#include <EGL/egl.h>
#include <algorithm>
#include <atomic>
#include <cstdint>

namespace stain {
struct Extent {
    uint32_t width, height;
    bool operator==(const Extent&) const = default;
};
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
