// Explicit offscreen comparison of the two host event-loop wait strategies.
#include "display.h"
#include "looper.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <time.h>
#include <vector>

void stain_present() {} // No rendering in this benchmark.

namespace {
using namespace std::chrono_literals;
constexpr int events = 200, callbacks = 100, pairs = 4;

[[noreturn]] void fail(const char* message) {
    std::fprintf(stderr, "stain-latency: %s\n", message);
    std::exit(1);
}

int64_t ns(clockid_t clock = CLOCK_MONOTONIC) {
    timespec t{};
    if (clock_gettime(clock, &t)) fail("clock unavailable");
    return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
}

struct Results {
    std::vector<int64_t> input, timer;
    int64_t cpu{}, wall{};

    void print(const char* strategy) {
        std::printf("%-9s main CPU %.2f ms/s", strategy, 1000.0 * cpu / wall);
        auto report = [](const char* name, auto& samples, int expected) {
            std::sort(samples.begin(), samples.end());
            auto us = [&](int p) { return samples[(p * samples.size() + 99) / 100 - 1] / 1000.; };
            std::printf("  %s %zu/%d p50 %.1f p95 %.1f p99 %.1f us", name, samples.size(),
                        expected, us(50), us(95), us(99));
        };
        report("SDL", input, events * pairs);
        report("callback", timer, callbacks * pairs);
        std::puts("");
    }
};

struct Trial {
    Results& results;
    std::array<std::atomic<int64_t>, events> sent{};
    int received{}, ticks{};
};

void receive(const SDL_Event& event) {
    if (event.type != SDL_EVENT_USER) return;
    auto& trial = *static_cast<Trial*>(event.user.data1);
    int id = event.user.code;
    if (id != trial.received || id >= events) fail("missing or duplicate SDL event");
    trial.results.input.push_back(ns() - trial.sent[id].load());
    ++trial.received;
}

void tick(int64_t frame_time, void* data) {
    auto& trial = *static_cast<Trial*>(data);
    trial.results.timer.push_back(ns() - frame_time);
    if (++trial.ticks < callbacks)
        AChoreographer_postFrameCallback64(AChoreographer_getInstance(), tick, data);
}

void run(Results& results, bool wake) {
    Trial trial{results};
    // Start at a tick boundary, draining worker notifications left by sleep.
    while (!stain_display_wait(stain_looper_fd())) {}
    auto start = std::chrono::steady_clock::now();
    std::thread producer([&] {
        for (int i = 0; i < events; ++i) {
            // Identical absolute schedule, staggered against the 1 ms poll.
            auto jitter = std::chrono::microseconds((i * 113) % 2500);
            std::this_thread::sleep_until(start + i * 5ms + 1ms + jitter);
            SDL_Event event{};
            event.type = SDL_EVENT_USER;
            event.user.data1 = &trial;
            event.user.code = i;
            trial.sent[i].store(ns());
            if (!SDL_PushEvent(&event)) fail("SDL event rejected");
        }
    });
    AChoreographer_postFrameCallback64(AChoreographer_getInstance(), tick, &trial);
    const auto wall = ns(), cpu = ns(CLOCK_THREAD_CPUTIME_ID);
    while (true) {
        if (!stain_pump() || ALooper_pollOnce(0, nullptr, nullptr, nullptr) == ALOOPER_POLL_ERROR)
            fail("event loop failed");
        if (trial.received == events && trial.ticks == callbacks) break;
        if (std::chrono::steady_clock::now() - start > 10s) fail("incomplete trial");
        if (wake) stain_display_wait(stain_looper_fd());
        else std::this_thread::sleep_for(1ms);
    }
    results.cpu += ns(CLOCK_THREAD_CPUTIME_ID) - cpu;
    results.wall += ns() - wall;
    producer.join();
}
} // namespace

int main() {
    if (!SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "dummy", SDL_HINT_OVERRIDE) ||
        !stain_display(nullptr, nullptr) || !ALooper_prepare(0) || !AChoreographer_getInstance())
        fail("cannot initialize dummy display or Android timer");
    stain_looper_set_refresh_rate(100);
    stain_on_event(receive);
    Results sleep, wake;
    for (int pair = 0; pair < pairs; ++pair) {
        const bool wake_first = pair % 2;
        for (bool ready : {wake_first, !wake_first})
            run(ready ? wake : sleep, ready);
    }
    stain_display_close();
    sleep.print("sleep 1ms");
    wake.print("on ready");
}
