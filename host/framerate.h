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
    return result.ec == std::errc{} && result.ptr == end && fps >= 30 && fps <= 2000 ? fps : 0;
}

// The launcher validates the request and removes any inherited STAIN_* values.
inline unsigned target() {
    static const unsigned fps = [] {
        const char* value = std::getenv("STAIN_FPS_TARGET");
        return value ? parse(value) : 0u;
    }();
    return fps;
}

// Keep the default 1 ms activity cadence. At high requested rates, allow
// up to four message checks per frame, with a 500 us minimum tick budget.
// Input and Android frame callbacks can wake the host between these ticks.
constexpr unsigned tick_ns(unsigned fps, bool ready, bool background) {
    if (!ready) return 1'000'000;
    if (background) return 4'000'000;
    if (fps <= 250) return 1'000'000;
    if (fps >= 500) return 500'000;
    return 250'000'000 / fps;
}
} // namespace stain::framerate
