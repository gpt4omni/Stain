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
#include <sys/eventfd.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

void stain_present() {} // No rendering in this benchmark.

namespace {
using namespace std::chrono_literals;
constexpr int events = 200, pairs = 4;
enum class Mode { Sleep, Ready, Burst };

[[noreturn]] void fail(const char* message) {
    std::fprintf(stderr, "stain-latency: %s\n", message);
    std::exit(1);
}

int64_t ns(clockid_t clock = CLOCK_MONOTONIC) {
    timespec t{};
    if (clock_gettime(clock, &t)) fail("clock unavailable");
    return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
}

void report(const char* name, auto& samples, int expected) {
    std::sort(samples.begin(), samples.end());
    auto us = [&](int p) { return samples[(p * samples.size() + 99) / 100 - 1] / 1000.; };
    std::printf("  %s %zu/%d p50 %.1f p95 %.1f p99 %.1f us", name, samples.size(),
                expected, us(50), us(95), us(99));
}

struct Results {
    int hz;
    std::vector<int64_t> input, timer;
    int64_t cpu{}, wall{}, skipped{}, deadlines{};

    explicit Results(int rate) : hz(rate) {
        input.reserve(events * pairs);
        timer.reserve(hz * pairs);
    }

    void print(const char* strategy) {
        std::printf("%3d Hz %-9s main CPU %.2f ms/s", hz, strategy, 1000.0 * cpu / wall);
        report("SDL", input, events * pairs);
        report("callback", timer, hz * pairs);
        std::printf("  skipped ticks %lld", static_cast<long long>(skipped));
        if (deadlines) std::printf("  activity deadlines %.1f/s", 1e9 * deadlines / wall);
        std::putchar('\n');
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

void run(Results& results, Mode mode) {
    Trial trial{results};
    // Start at a tick boundary, draining worker notifications left by sleep.
    while (!stain_display_wait(stain_looper_fd(), stain_looper_frame_fd())) {}
    auto start = std::chrono::steady_clock::now();
    std::thread producer([&] {
        for (int i = 0; i < events; ++i) {
            // Hold average input rate fixed. A burst sends four events
            // 200 us apart, then leaves the rest of the 20 ms window idle.
            auto jitter = std::chrono::microseconds((i * 113) % 2500);
            auto offset = mode == Mode::Burst ? (i / 4) * 20ms + (i % 4) * 200us : i * 5ms + jitter;
            std::this_thread::sleep_until(start + 1ms + offset);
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
        if (mode == Mode::Sleep) std::this_thread::sleep_for(1ms);
        else if (stain_display_wait(stain_looper_fd(), stain_looper_frame_fd())) ++results.deadlines;
    }
    results.cpu += ns(CLOCK_THREAD_CPUTIME_ID) - cpu;
    results.wall += ns() - wall;
    producer.join();
}

void compare(int hz, bool stress = false) {
    stain_looper_set_refresh_rate(hz);
    Results other(hz), wake(hz);
    for (int pair = 0; pair < pairs; ++pair) {
        const bool wake_first = pair % 2;
        for (bool ready : {wake_first, !wake_first}) {
            if (ready) run(wake, Mode::Ready);
            else run(other, stress ? Mode::Burst : Mode::Sleep);
        }
    }
    other.print(stress ? "burst" : "sleep 1ms");
    wake.print(stress ? "steady" : "on ready");
}

void idle() {
    auto window_event = [](SDL_EventType type) {
        SDL_Event event{};
        event.window.type = type;
        event.window.windowID = 0;
        if (!SDL_PushEvent(&event) || !stain_pump()) fail("window event failed");
    };
    window_event(SDL_EVENT_WINDOW_HIDDEN);
    // A captured pointer can still report entry while the window is hidden.
    window_event(SDL_EVENT_WINDOW_MOUSE_ENTER);
    const auto wall = ns(), cpu = ns(CLOCK_THREAD_CPUTIME_ID);
    unsigned wakes = 0;
    do {
        stain_display_wait(stain_looper_fd(), stain_looper_frame_fd());
        if (!stain_pump() || ALooper_pollOnce(0, nullptr, nullptr, nullptr) == ALOOPER_POLL_ERROR)
            fail("idle loop failed");
        ++wakes;
    } while (ns() - wall < 1'000'000'000);
    auto elapsed = ns() - wall;
    std::printf("hidden idle %.1f wakes/s main CPU %.2f ms/s\n", 1e9 * wakes / elapsed,
                1000.0 * (ns(CLOCK_THREAD_CPUTIME_ID) - cpu) / elapsed);
    window_event(SDL_EVENT_WINDOW_SHOWN);
    window_event(SDL_EVENT_WINDOW_FOCUS_GAINED);
}

// Replay the guest command worker on a separate looper. Each command must
// interrupt any idle wait, even when several arrive before the worker runs.
void command_worker() {
    auto probe = reinterpret_cast<decltype(&ALooper_pollOnce)>(stain_looper("ALooper_pollOnce"));
    int command = eventfd(0, EFD_SEMAPHORE | EFD_NONBLOCK | EFD_CLOEXEC);
    if (!probe || command < 0) fail("command source unavailable");
    std::array<std::atomic<int64_t>, events> sent{};
    std::array<int64_t, events> latency{};
    auto start = std::chrono::steady_clock::now();
    std::thread worker([&] {
        auto* l = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
        if (ALooper_addFd(l, command, 1, ALOOPER_EVENT_INPUT, nullptr, &command) != 1)
            fail("command registration failed");
        const auto wall = ns(), cpu = ns(CLOCK_THREAD_CPUTIME_ID);
        unsigned probes = 0;
        for (int i = 0; i < events;) {
            int mask;
            void* data;
            int result = probe(0, nullptr, &mask, &data);
            if (++probes % 1024 == 0 && std::chrono::steady_clock::now() - start > 10s)
                fail("incomplete worker trial");
            if (result == ALOOPER_POLL_TIMEOUT) continue;
            if (result != 1 || mask != ALOOPER_EVENT_INPUT || data != &command)
                fail("unexpected command");
            latency[i] = ns() - sent[i].load();
            eventfd_t value;
            if (eventfd_read(command, &value) || value != 1) fail("command read failed");
            ++i;
        }
        auto elapsed = ns() - wall;
        std::printf("worker %.1f probes/s CPU %.2f ms/s", 1e9 * probes / elapsed,
                    1000.0 * (ns(CLOCK_THREAD_CPUTIME_ID) - cpu) / elapsed);
        report("command", latency, events);
        std::putchar('\n');
    });
    for (int i = 0; i < events; ++i) {
        std::this_thread::sleep_until(start + (i + 1) * 5ms);
        sent[i].store(ns());
        if (eventfd_write(command, 1)) fail("command write failed");
    }
    worker.join();
    close(command);
}
} // namespace

int main(int argc, char** argv) {
    auto mode = argc > 1 ? std::string_view(argv[1]) : "";
    if (argc > 2 || (argc == 2 && mode != "--rates" && mode != "--stress"))
        fail("usage: stain-latency [--rates|--stress]");
    if (!SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "dummy", SDL_HINT_OVERRIDE) ||
        !stain_display(nullptr, nullptr) || !ALooper_prepare(0) || !AChoreographer_getInstance())
        fail("cannot initialize dummy display or Android timer");
    stain_on_event(receive);
    stain_display_client_ready(true);
    if (mode == "--stress") {
        idle();
        command_worker();
        for (int hz : {60, 240, 1000, 2000}) compare(hz, true);
    } else if (mode == "--rates") {
        for (int hz : {60, 100, 144, 240}) compare(hz);
    } else {
        compare(100);
    }
    stain_display_close();
}
