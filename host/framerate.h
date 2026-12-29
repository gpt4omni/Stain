#pragma once
#include <charconv>
#include <cstdlib>
#include <string_view>

namespace stain::framerate {
inline unsigned parse(std::string_view value) {
    if (value.size() < 2 || value.size() > 4 || value.front() == '0') return 0;
    unsigned fps{};
    const auto end = value.data() + value.size();
    const auto result = std::from_chars(value.data(), end, fps);
    return result.ec == std::errc{} && result.ptr == end && fps >= 30 && fps <= 4000 ? fps : 0;
}

// The launcher validates the request and removes any inherited STAIN_* values.
inline unsigned target() {
    static const unsigned fps = [] {
        const char* value = std::getenv("STAIN_FPS_TARGET");
        return value ? parse(value) : 0u;
    }();
    return fps;
}

// The renderer can queue main-thread work without a wake. Check four
// times per requested frame in a loaded game, down to 125 us at 2000 FPS and above.
// Menus retain the 500 us floor. Input and frame callbacks can wake early.
constexpr unsigned tick_ns(unsigned fps, bool ready, bool background, bool in_game) {
    if (!ready) return 1'000'000;
    if (background) return 4'000'000;
    if (fps <= 250) return 1'000'000;
    if (!in_game && fps >= 500) return 500'000;
    if (fps >= 2000) return 125'000;
    return 250'000'000 / fps;
}
} // namespace stain::framerate
