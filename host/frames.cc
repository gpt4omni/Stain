#include "platform.h"
#include "java.h"
#include "meter.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <mutex>
#include <string>
#include <unistd.h>

namespace {
using Clock = std::chrono::steady_clock;
using Phase = StainFrameState::Phase;

const char* label(Phase p) {
    if (p == Phase::Game) return "game";
    if (p == Phase::Joining) return "joining";
    return p == Phase::Startup ? "startup" : "menu";
}

const char* join_status(Phase p) {
    switch (p) {
        case Phase::Joining: return "joining";
        case Phase::Game: return "loaded";
        case Phase::Failed: return "failed";
        case Phase::Left: return "left";
        default: return "unknown";
    }
}

struct Window {
    std::array<uint32_t, 1024> us{};
    uint64_t intervals{};
    uint64_t total{}; // Successful presentations through the last measured interval.
    Phase phase{};
};

std::atomic<uint64_t> presents{};
std::mutex sampling;
Clock::time_point recording_started, previous;
double first_present_ms{};
StainFrameState previous_state;
uint64_t intervals;
Window other, game;

struct Report {
    std::string path;
    uint64_t written{};
    StainFrameState last_status{};

    void publish(const Window& window, StainFrameState status, bool diagnostics = false) {
        if (path.empty() || !window.total || (written == window.total && status == last_status)) return;
        // Blood sorts the window, so wrapped samples need no reordering.
        auto n = std::min<uint64_t>(window.intervals, window.us.size());
        auto s = stain_meter_summary(window.us.data(), n);
        if (stain_last_trap_code() || !s.frames) return;
        auto tmp = path + ".XXXXXX";
        int fd = mkstemp(tmp.data());
        if (fd < 0) return;
        char observations[160]{};
        if (diagnostics) {
            using namespace stain::join;
            auto seen = [&](Flag bit) { return status.flags & bit ? "true" : "false"; };
            snprintf(observations, sizeof observations,
                ",\"network_query\":%s,\"network_unsupported\":%s,\"resolver_called\":%s,\"resolver_failed\":%s",
                seen(Network), seen(Unsupported), seen(Resolver), seen(Failed));
        }
        bool ok = dprintf(fd,
            "{\"phase\":\"%s\",\"game_loaded\":%s,\"join_status\":\"%s\",\"total_frames\":%" PRIu64 ",\"frames\":%" PRIu64
            ",\"first_present_ms\":%.3f,\"fps\":%.3f,\"p50_ms\":%.3f,\"p99_ms\":%.3f,\"max_ms\":%.3f%s}\n",
            label(window.phase), window.phase == Phase::Game ? "true" : "false",
            join_status(status.phase), window.total, s.frames, first_present_ms, s.fps,
            s.p50_us / 1000., s.p99_us / 1000., s.max_us / 1000., observations) > 0;
        if (close(fd) == 0 && ok && rename(tmp.c_str(), path.c_str()) == 0) {
            written = window.total;
            last_status = status;
        } else {
            unlink(tmp.c_str());
        }
    }
};
Report latest, gameplay;
Clock::time_point next;
} // namespace

void stain_record(const char* path, bool save_game) {
    if (!path || path[0] != '/') return;
    recording_started = Clock::now();
    latest.path = path;
    stain::join::enabled = save_game;
    if (save_game)
        gameplay.path = latest.path.substr(0, latest.path.rfind('/') + 1) + "game.json";
}

unsigned long long stain_frames() {
    return presents.load(std::memory_order_relaxed);
}

// Display calls this only after a successful Vulkan present or EGL swap.
void stain_present() {
    if (latest.path.empty()) {
        presents.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::lock_guard guard(sampling);
    const auto now = Clock::now();
    const auto current = stain_frame_state();
    const auto total = presents.fetch_add(1, std::memory_order_relaxed) + 1;
    const auto elapsed = now - previous;
    previous = now;
    if (total == 1 || current.phase != previous_state.phase || current.attempt != previous_state.attempt) {
        // Write once under the sampling lock before any window can be published.
        if (total == 1)
            first_present_ms = std::chrono::duration<double, std::milli>(now - recording_started).count();
        previous_state = current;
        intervals = 0;
        return;
    }
    if (elapsed <= Clock::duration::zero()) return;
    // Keep the last completed game window until a new game has two presents.
    auto& window = current.phase == Phase::Game ? game : other;
    const auto us = std::chrono::round<std::chrono::microseconds>(elapsed).count();
    window.us[intervals % window.us.size()] = std::clamp<int64_t>(us, 1, UINT32_MAX);
    window.intervals = ++intervals;
    window.phase = current.phase;
    window.total = total;
}

void stain_checkpoint(bool finish) {
    if (latest.path.empty()) return;
    const auto now = Clock::now();
    if (!finish && now < next) return;
    next = now + std::chrono::seconds(1);
    Window outside, inside;
    {
        // Only the bounded copy shares the renderer's lock. Summary calculation
        // and file replacement run on the UI thread after releasing it.
        std::lock_guard guard(sampling);
        outside = other;
        inside = game;
    }
    // An exit can arrive after the last present. Preserve the measured phase
    // while reporting the current outcome, even if no further frames arrive.
    latest.publish(inside.total > outside.total ? inside : outside, stain_frame_state(), stain::join::enabled);
    gameplay.publish(inside, {Phase::Game});
}
