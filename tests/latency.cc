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
#include <string_view>
#include <thread>
#include <time.h>
#include <vector>

void stain_present() {} // No rendering in this benchmark.

namespace {
using namespace std::chrono_literals;
constexpr int events = 200, pairs = 4;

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
    int hz;
    std::vector<int64_t> input, timer;
    int64_t cpu{}, wall{}, skipped{};

    explicit Results(int rate) : hz(rate) {
        input.reserve(events * pairs);
        timer.reserve(hz * pairs);
    }

    void print(const char* strategy) {
        std::printf("%3d Hz %-9s main CPU %.2f ms/s", hz, strategy, 1000.0 * cpu / wall);
        auto report = [](const char* name, auto& samples, int expected) {
            std::sort(samples.begin(), samples.end());
            auto us = [&](int p) { return samples[(p * samples.size() + 99) / 100 - 1] / 1000.; };
            std::printf("  %s %zu/%d p50 %.1f p95 %.1f p99 %.1f us", name, samples.size(),
                        expected, us(50), us(95), us(99));
        };
        report("SDL", input, events * pairs);
        report("callback", timer, hz * pairs);
        std::printf("  skipped ticks %lld\n", static_cast<long long>(skipped));
    }
};

struct Trial {
    Results& results;
    std::array<std::atomic<int64_t>, events> sent{};
    int received{}, ticks{};
    int64_t previous{};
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
    // Dispatch uses the latest tick. Latency alone can hide a missed period.
    if (trial.previous) {
        auto hz = trial.results.hz;
        auto period = (1'000'000'000LL + hz / 2) / hz;
        auto elapsed = frame_time - trial.previous;
        if (elapsed <= 0 || elapsed % period) fail("invalid frame interval");
        trial.results.skipped += elapsed / period - 1;
    }
    trial.previous = frame_time;
    if (++trial.ticks < trial.results.hz)
        AChoreographer_postFrameCallback64(AChoreographer_getInstance(), tick, data);
}

void run(Results& results, bool wake) {
    Trial trial{results};
    // Start at a tick boundary, draining worker notifications left by sleep.
    while (!stain_display_wait(stain_looper_fd(), stain_looper_frame_fd())) {}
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
        if (trial.received == events && trial.ticks == results.hz) break;
        if (std::chrono::steady_clock::now() - start > 10s) fail("incomplete trial");
        if (wake) stain_display_wait(stain_looper_fd(), stain_looper_frame_fd());
        else std::this_thread::sleep_for(1ms);
    }
    results.cpu += ns(CLOCK_THREAD_CPUTIME_ID) - cpu;
    results.wall += ns() - wall;
    producer.join();
}

void compare(int hz) {
    stain_looper_set_refresh_rate(hz);
    Results sleep(hz), wake(hz);
    for (int pair = 0; pair < pairs; ++pair) {
        const bool wake_first = pair % 2;
        for (bool ready : {wake_first, !wake_first})
            run(ready ? wake : sleep, ready);
    }
    sleep.print("sleep 1ms");
    wake.print("on ready");
}
} // namespace

int main(int argc, char** argv) {
    if (argc > 2 || (argc == 2 && std::string_view(argv[1]) != "--rates"))
        fail("usage: stain-latency [--rates]");
    if (!SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "dummy", SDL_HINT_OVERRIDE) ||
        !stain_display(nullptr, nullptr) || !ALooper_prepare(0) || !AChoreographer_getInstance())
        fail("cannot initialize dummy display or Android timer");
    stain_on_event(receive);
    if (argc == 2) {
        for (int hz : {60, 100, 144, 240}) compare(hz);
    } else {
        compare(100);
    }
    stain_display_close();
}
