// Offscreen host event-loop benchmarks. No renderer or player is involved.
#include "background.h"
#include "display.h"
#include "join.h"
#include "looper.h"
#include "profile.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <numeric>
#include <string>
#include <string_view>
#include <sys/eventfd.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

// The display bridge still handles successful presents, including focus
// changes and waits. Replace only the driver and the frame meter.
static std::atomic<unsigned> mock_presents{};
unsigned long long stain_frames() { return mock_presents.load(std::memory_order_relaxed); }
static thread_local std::latch* submitted;
extern "C" int vkQueuePresentKHR(void*, const void*) { return 0; }
void stain_present() {
    mock_presents.fetch_add(1, std::memory_order_relaxed);
    if (submitted) submitted->count_down();
}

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

int64_t percentile(const auto& sorted, int p) {
    return sorted[(p * sorted.size() + 99) / 100 - 1];
}

void report(const char* name, auto& samples, int expected) {
    std::sort(samples.begin(), samples.end());
    auto us = [&](int p) { return percentile(samples, p) / 1000.; };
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

// Time one SDL snapshot and its callbacks, excluding queue construction.
// Cover empty polls and both sides of the 16-event inline buffer boundary.
void input() {
    if (!stain_pump()) fail("initial input pump failed");
    static int received;
    stain_on_event([](const SDL_Event& event) {
        if (event.type == SDL_EVENT_MOUSE_MOTION) ++received;
    });
    std::array<SDL_Event, 256> motion{};
    for (int i = 0; i < int(motion.size()); ++i) {
        auto& m = motion[i].motion;
        m.type = SDL_EVENT_MOUSE_MOTION;
        m.which = 1;
        m.x = 640;
        m.y = 360;
        m.xrel = i % 2 ? -.5f : .5f;
        m.yrel = i % 3 ? .25f : -.25f;
    }
    std::array<int64_t, 2048> samples;
    std::printf("SDL dummy, %zu pumps per case, excluding enqueue time\n", samples.size());
    for (bool counters : {false, true}) {
        if (counters) {
            // start() selects the UI thread's counters. Remove the empty
            // output immediately, before warm-up, and never publish a trace.
            char dir[] = "/tmp/stain-input-XXXXXX";
            if (!mkdtemp(dir)) fail("cannot create profile directory");
            auto path = std::string(dir) + "/trace";
            if (!setenv("STAIN_TRACE_FILE", path.c_str(), 1)) {
                stain::profile::start("1");
                unsetenv("STAIN_TRACE_FILE");
            }
            if (!stain::profile::enabled()) {
                rmdir(dir);
                fail("cannot start UI profiling");
            }
            if (unlink(path.c_str()) || rmdir(dir)) fail("cannot remove temporary profile");
        }
        for (int count : {0, 1, 8, 16, 17, 64, 256}) {
            for (int trial = -64; trial < int(samples.size()); ++trial) {
                for (int i = 0; i < count; ++i)
                    if (!SDL_PushEvent(&motion[i])) fail("motion rejected");
                received = 0;
                const auto start = ns();
                if (!stain_pump()) fail("input pump failed");
                const auto elapsed = ns() - start;
                if (received != count) fail("wrong motion count");
                if (trial >= 0) samples[trial] = elapsed;
            }
            std::sort(samples.begin(), samples.end());
            std::printf("  counters %-3s  %3d motion events/pump  p50 %lld p95 %lld p99 %lld ns\n",
                        counters ? "on" : "off", count, static_cast<long long>(percentile(samples, 50)),
                        static_cast<long long>(percentile(samples, 95)), static_cast<long long>(percentile(samples, 99)));
        }
    }
    stain_on_event(nullptr);
}

void window_event(SDL_EventType type) {
    SDL_Event event{};
    event.window.type = type;
    event.window.windowID = 0;
    if (!SDL_PushEvent(&event) || !stain_pump()) fail("window event failed");
}

void present() {
    static auto submit = reinterpret_cast<decltype(&vkQueuePresentKHR)>(stain_graphics("vkQueuePresentKHR"));
    if (!submit || submit(nullptr, nullptr)) fail("mock present failed");
}

// Deterministic policy checks run in CTest without a timer or a display.
void check() {
    using namespace stain::framerate;
    for (auto text : {"", "0", "off", "14", "015", "+15", " 60", "240 ", "241", "1e2", "9999999"})
        if (parse_background(text)) fail("accepted invalid background target");
    if (parse_background("15") != 15 || parse_background("240") != 240 || parse("15"))
        fail("invalid target range");
    if (setenv("STAIN_BACKGROUND_FPS", "60", 1) || background_target() != 60) fail("background target");
    Background limit;
    if (limit.active()) fail("throttled before first focus");
    limit.set(true);
    limit.set(true);
    if (!limit.active()) fail("lost focus");
    limit.set(false);
    if (limit.active()) fail("regained focus");
    BackgroundSchedule schedule;
    const auto start = BackgroundSchedule::Clock::time_point{} + 1s;
    if (schedule.deadline(start, 10ms) != start + 10ms ||
        schedule.deadline(start + 14ms, 10ms) != start + 20ms ||
        schedule.deadline(start + 55ms, 10ms) > start + 55ms ||
        schedule.deadline(start + 56ms, 10ms) != start + 65ms)
        fail("drift or catch-up in background schedule");
}

void idle();

void background() {
    const unsigned target = stain::framerate::background_target();
    std::printf("background target %u (0 disables), mock Vulkan presents\n", target);
    auto trial = [](const char* label, unsigned count = 2) {
        const auto before = mock_presents.load();
        int64_t elapsed = 0;
        std::thread renderer([&] {
            const auto start = ns();
            for (unsigned i = 0; i < count; ++i) present();
            elapsed = ns() - start;
        });
        renderer.join();
        if (mock_presents.load() - before != count) fail("incorrect successful-present count");
        std::printf("  %-18s %3u calls, mean %.1f us\n", label, count, elapsed / (count * 1000.));
    };
    stain_display_client_ready(false);
    window_event(SDL_EVENT_WINDOW_FOCUS_GAINED);
    window_event(SDL_EVENT_WINDOW_FOCUS_LOST);
    trial("before ready");
    stain_display_client_ready(true);
    window_event(SDL_EVENT_WINDOW_MOUSE_ENTER);
    trial("unfocused", target ? target : 60);
    const auto ui = ns();
    present(); // A main-thread presentation must never wait for its own focus event.
    std::printf("  SDL thread %.1f us\n", (ns() - ui) / 1000.);
    window_event(SDL_EVENT_WINDOW_FOCUS_GAINED);
    trial("focused");
    window_event(SDL_EVENT_WINDOW_MINIMIZED);
    window_event(SDL_EVENT_WINDOW_FOCUS_GAINED); // Out-of-order gain while still minimized.
    trial("minimized");
    window_event(SDL_EVENT_WINDOW_RESTORED);
    window_event(SDL_EVENT_WINDOW_FOCUS_GAINED);
    idle(); // Hidden without a separate focus loss.
    for (bool teardown : {false, true}) {
        window_event(SDL_EVENT_WINDOW_FOCUS_LOST);
        std::latch ready(1);
        std::thread renderer([&] {
            submitted = &ready;
            present();
        });
        ready.wait();
        std::this_thread::sleep_for(1ms);
        const auto start = ns();
        if (teardown) stain_display_client_ready(false);
        else window_event(SDL_EVENT_WINDOW_FOCUS_GAINED);
        renderer.join();
        std::printf("  %s release %.1f us\n", teardown ? "teardown" : "focus", (ns() - start) / 1000.);
    }
    stain_display_close();
    if (!stain_display(nullptr, nullptr)) fail("cannot reopen dummy display");
    stain_display_client_ready(true);
    trial("reopened");
}

// Guest messages can arrive without waking SDL or the Android looper. Measure
// the time to the next activity tick, including any previous blocking callback.
void dispatch(int hz, std::chrono::microseconds blocking, bool submit = false) {
    std::vector<int64_t> sent(hz), latency;
    latency.reserve(hz);
    std::atomic<size_t> published{};
    const auto period = std::chrono::nanoseconds(1s) / hz;
    const auto start = std::chrono::steady_clock::now() + 1ms;
    std::thread producer([&] {
        for (int i = 0; i < hz; ++i) {
            // Vary the arrival phase by up to a quarter period. Publishing
            // the count makes each completed timestamp visible to the UI.
            const auto jitter = period * (i * 37 % 101) / 400;
            std::this_thread::sleep_until(start + i * period + jitter);
            if (submit) present();
            sent[i] = ns();
            published.store(i + 1, std::memory_order_release);
        }
    });
    const auto wall = ns(), cpu = ns(CLOCK_THREAD_CPUTIME_ID);
    unsigned checks = 0, batches = 0;
    bool tick = true;
    while (true) {
        if (!stain_pump() || ALooper_pollOnce(0, nullptr, nullptr, nullptr) == ALOOPER_POLL_ERROR)
            fail("dispatch loop failed");
        if (tick) {
            ++checks;
            const auto ready = published.load(std::memory_order_acquire);
            if (ready > latency.size()) {
                ++batches;
                const auto now = ns();
                while (latency.size() < ready) latency.push_back(now - sent[latency.size()]);
                if (blocking.count()) std::this_thread::sleep_for(blocking);
            }
        }
        if (latency.size() == sent.size()) break;
        if (std::chrono::steady_clock::now() - start > 10s) fail("incomplete dispatch trial");
        tick = stain_display_wait(stain_looper_fd(), stain_looper_frame_fd());
    }
    const auto elapsed = ns() - wall, used = ns(CLOCK_THREAD_CPUTIME_ID) - cpu;
    producer.join();
    std::printf("%4d messages/s  block %3d us  %.1f checks/s  %u batches  main CPU %.2f ms/s",
                hz, int(blocking.count()), 1e9 * checks / elapsed, batches, 1000.0 * used / elapsed);
    report("dispatch", latency, hz);
    if (submit) {
        const auto tail = (latency.size() + 99) / 100;
        const double total = std::accumulate(latency.end() - tail, latency.end(), 0.);
        std::printf("  slowest 1%% mean %.1f us", total / (tail * 1000.));
    }
    std::putchar('\n');
}

void idle() {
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
    if (argc == 2 && mode == "--check") {
        check();
        return 0;
    }
    if (argc > 2 || (argc == 2 && mode != "--rates" && mode != "--stress" && mode != "--dispatch" &&
                    mode != "--pacing" && mode != "--background" && mode != "--input"))
        fail("usage: stain-latency [--rates|--stress|--dispatch|--pacing|--background|--input|--check]");
    if (!SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "dummy", SDL_HINT_OVERRIDE) ||
        !stain_display(nullptr, nullptr) || !ALooper_prepare(0) || !AChoreographer_getInstance())
        fail("cannot initialize dummy display or Android timer");
    stain_on_event(receive);
    stain_display_client_ready(true);
    if (mode == "--input") {
        input();
    } else if (mode == "--background") {
        background();
    } else if (mode == "--pacing") {
        window_event(SDL_EVENT_WINDOW_SHOWN);
        window_event(SDL_EVENT_WINDOW_FOCUS_GAINED);
        using Phase = StainFrameState::Phase;
        for (auto phase : {Phase::Menu, Phase::Game}) {
            stain::join::state.store({phase});
            std::printf("%s, one mock Vulkan present per message\n", phase == Phase::Menu ? "Home" : "Game");
            dispatch(240, 0us, true);
            dispatch(1000, 100us, true);
            dispatch(2000, 0us, true);
            dispatch(4000, 100us, true);
        }
    } else if (mode == "--dispatch") {
        // Exercise the loaded game's foreground budget without presenting.
        stain::join::state.store({StainFrameState::Phase::Game});
        window_event(SDL_EVENT_WINDOW_SHOWN);
        window_event(SDL_EVENT_WINDOW_FOCUS_GAINED);
        dispatch(650, 0us);
        dispatch(650, 700us);
        dispatch(1000, 300us);
        dispatch(2000, 200us);
    } else if (mode == "--stress") {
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
