#pragma once
#include "framerate.h"

#include <SDL3/SDL.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace stain::framerate {
struct BackgroundSchedule {
    using Clock = std::chrono::steady_clock;
    Clock::time_point next{};

    // Include time already spent rendering. After a slow frame, skip its
    // wait and start a new period without a burst of catch-up frames.
    constexpr Clock::time_point deadline(Clock::time_point now, std::chrono::nanoseconds period) {
        const auto due = next == Clock::time_point{} ? now + period : next;
        next = std::max(now, due) + period;
        return due;
    }
};

// One display, one schedule shared by Vulkan and EGL. Only SDL changes focus.
// Odd generations denote a background interval. A quick regain/loss pair
// must still interrupt waits from the previous interval.
class Background {
    std::atomic<unsigned> generation{};
    std::mutex mutex;
    std::condition_variable changed;
    BackgroundSchedule schedule;

    [[gnu::noinline]] void wait(unsigned observed) {
        // Present can run inside an activity callback. The SDL thread must
        // stay free to deliver the focus event that releases a renderer.
        if (SDL_IsMainThread()) return;
        const auto period = std::chrono::nanoseconds(1'000'000'000 / background_target());
        std::unique_lock lock(mutex);
        auto interrupted = [&] { return generation.load(std::memory_order_relaxed) != observed; };
        if (interrupted()) return;
        const auto now = BackgroundSchedule::Clock::now();
        const auto due = schedule.deadline(now, period);
        if (now < due) changed.wait_until(lock, due, interrupted);
    }

public:
    bool active() const { return generation.load(std::memory_order_relaxed) & 1; }

    void set(bool lost_focus) {
        if (lost_focus && !background_target()) return;
        if (active() == lost_focus) return;
        {
            std::lock_guard lock(mutex);
            schedule = {};
            generation.fetch_add(1, std::memory_order_relaxed);
        }
        changed.notify_all();
    }

    void presented() {
        const auto observed = generation.load(std::memory_order_relaxed);
        if (observed & 1) wait(observed);
    }
};
} // namespace stain::framerate
