#pragma once
#include <algorithm>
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
}
