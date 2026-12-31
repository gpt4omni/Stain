#pragma once
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <string_view>

namespace stain::framerate {
inline unsigned parse(std::string_view value, unsigned minimum = 30, unsigned maximum = 4000) {
    if (value.size() < 2 || value.size() > 4 || value.front() == '0') return 0;
    unsigned fps{};
    const auto end = value.data() + value.size();
    const auto result = std::from_chars(value.data(), end, fps);
    return result.ec == std::errc{} && result.ptr == end && fps >= minimum && fps <= maximum ? fps : 0;
}

inline unsigned parse_background(std::string_view value) {
    return parse(value, 15, 240);
}

// The launcher validates both requests and removes inherited STAIN_* values.
inline unsigned background_target() {
    static const unsigned fps = [] {
        const char* value = std::getenv("STAIN_BACKGROUND_FPS");
        return value ? parse_background(value) : 0u;
    }();
    return fps;
}

inline unsigned target() {
    static const unsigned fps = [] {
        const char* value = std::getenv("STAIN_FPS_TARGET");
        return value ? parse(value) : 0u;
    }();
    return fps;
}

// Keep high targets unlocked even if SDL has no refresh estimate. Compare
// lower requests against the monitor's nominal Hz (e.g. 59.94 counts as 60).
constexpr bool skip_egl_wait(unsigned fps, float hz) {
    return fps > 240 || (hz > 0 && fps > hz + 0.5f);
}

// At very high frame rates the avatar fade can stall at a first-person
// boundary. A wheel zoom that enters or uses center lock opens this window.
constexpr std::uint64_t zoom_duration_ns = 550'000'000;
constexpr std::uint64_t zoom_period_ns = 1'000'000'000 / 240;
constexpr std::uint64_t zoom_deadline(unsigned fps, std::uint64_t now) {
    return fps > 500 ? now + zoom_duration_ns : 0;
}

constexpr std::uint64_t zoom_wait_ns(std::uint64_t until, std::uint64_t previous, std::uint64_t now) {
    if (now >= until) return 0;
    const auto due = std::max(previous, until - zoom_duration_ns) + zoom_period_ns;
    return due > now ? std::min(due, until) - now : 0;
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
