#pragma once

#include "display.h"
#include "runtime.h"

#include <algorithm>

namespace stain::android {
// Android Configuration.reduceScreenLayout uses the longer and shorter dp
// dimensions, so rotating the same screen doesn't change its size class.
constexpr int screen_size_class(int width_dp, int height_dp) {
    auto [shorter, longer] = std::minmax(width_dp, height_dp);
    if (shorter <= 0) return 0;
    if (shorter >= 720 && longer >= 960) return 4;
    if (shorter >= 480 && longer >= 640) return 3;
    return longer >= 470 ? 2 : 1;
}

// The effective factor already accounts for a native fallback. A scalar
// density query needs no dimensions. Never publish a zero density on failure.
inline surface_Metrics surface_metrics(int width = 0, int height = 0) {
    auto m = stain_surface_metrics(width, height, stain_render_percent());
    return m.density ? m : surface_Metrics{width, height, 160, 1.f, 1.f};
}

// Freeze dp dimensions and density in each NDK configuration snapshot.
struct Configuration {
    int width_dp, height_dp, density_dpi;

    static Configuration* create() {
        auto* config = new Configuration{};
        refresh(config, nullptr);
        return config;
    }
    static void refresh(Configuration* config, void*) {
        if (!config) return;
        int w, h;
        stain_display_pixels(&w, &h);
        auto m = surface_metrics(w, h);
        *config = {m.width_dp, m.height_dp, w && h ? m.density_dpi : 0};
    }
    static int width(Configuration* config) { return config->width_dp; }
    static int height(Configuration* config) { return config->height_dp; }
    static int density(Configuration* config) { return config->density_dpi; }
    static int size_class(Configuration* config) {
        return screen_size_class(config->width_dp, config->height_dp);
    }
    static void destroy(Configuration* config) { delete config; }
};
}  // namespace stain::android
