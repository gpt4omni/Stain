#pragma once
#include <algorithm>
#include <atomic>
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
// boundary. The input adapter requests a short window for a qualifying zoom.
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

// One deadline sequence per display, even if the renderer hands off a
// swapchain between threads. Reserve before sleeping, without holding a
// driver or meter lock. The last sleeper can account for scheduler overrun
// only if no other presenter has already reserved a later return.
class ZoomSchedule {
    std::atomic<std::uint64_t> previous{};
public:
    template<class Delay>
    void pace(std::uint64_t until, std::uint64_t now, Delay delay) {
        if (now >= until) return;
        auto prior = previous.load(std::memory_order_relaxed);
        std::uint64_t due;
        do {
            due = now + zoom_wait_ns(until, prior, now);
            // A newer zoom can reserve beyond this presenter's old cutoff.
            // Honor our cutoff without moving the shared timeline backward.
            if (due < prior) break;
        } while (!previous.compare_exchange_weak(prior, due, std::memory_order_relaxed));
        if (due == now) return;
        const auto resumed = delay(due - now);
        if (resumed > due) previous.compare_exchange_strong(due, resumed, std::memory_order_relaxed);
    }
};

// A low explicit cap needs fewer periodic activity checks. Keep four
// per requested frame below 60 FPS. Input and frame timers wake earlier.
constexpr unsigned background_tick_ns(unsigned fps) {
    return fps && fps < 60 ? 250'000'000 / fps : 4'000'000;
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

// The presenter can outrun the activity loop. Spend fewer wakeups on
// unsolicited work only after two high-throughput samples without input.
// There are no extra locks or clocks. The SDL thread owns this history.
struct GameCadence {
    std::uint64_t sample{}, frames{}, input_until{}, retry_at{};
    unsigned rate{};
    enum class Mode { Sampling, Trial, Relaxed };
    Mode mode{};

    void reset() { *this = {}; }
    void activity(std::uint64_t now) {
        // Input can speed up checks without retrying a failed slowdown.
        if (now >= retry_at) reset();
        input_until = now + 96'000'000;
    }

    template<class Counter>
    unsigned budget(std::uint64_t now, unsigned target, bool first_wait, Counter count) {
        // Following input, poll up to four times per requested frame.
        if (now < input_until) return 250'000'000 / target;
        constexpr auto normal = 125'000u;
        if (!first_wait || now < retry_at) return normal;
        const auto elapsed = now - sample;
        if (!sample || elapsed >= 64'000'000) {
            const auto total = count();
            const auto current = sample && elapsed <= 96'000'000 ?
                unsigned((total - frames) * 1'000'000'000 / elapsed) : 0;
            // A renderer waiting on activity messages can look independent
            // until we slow down. Back off retries if the first slower
            // sample loses throughput. A later dip can be a scene change.
            const bool steady = current >= 2250 && rate >= 2250 && current * 10 >= rate * 9;
            if (!steady) {
                if (mode == Mode::Trial && elapsed <= 96'000'000) retry_at = now + 4'000'000'000;
                mode = Mode::Sampling;
            } else mode = mode == Mode::Sampling ? Mode::Trial : Mode::Relaxed;
            rate = current;
            frames = total;
            sample = now;
        }
        return mode == Mode::Sampling ? normal : 500'000u;
    }
};
} // namespace stain::framerate
