#pragma once

#include "display.h"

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

// At the host's density of 1, dp and framebuffer pixels coincide. Freeze the
// pair in each NDK snapshot so a resize between the two getters can't mix sizes.
struct Configuration {
    int width_dp, height_dp;

    static Configuration* create() {
        auto* config = new Configuration{};
        refresh(config, nullptr);
        return config;
    }
    static void refresh(Configuration* config, void*) {
        if (config) stain_display_pixels(&config->width_dp, &config->height_dp);
    }
    static int width(Configuration* config) { return config->width_dp; }
    static int height(Configuration* config) { return config->height_dp; }
    static int size_class(Configuration* config) {
        return screen_size_class(config->width_dp, config->height_dp);
    }
    static void destroy(Configuration* config) { delete config; }
};
}  // namespace stain::android
