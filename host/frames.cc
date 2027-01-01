#include "platform.h"
#include "display.h"
#include "java.h"
#include "profile.h"
#include "runtime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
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

struct Display {
    unsigned revision{};
    float hz{};
    int render_width{}, render_height{};
    int output_width{}, output_height{};
    bool operator==(const Display&) const = default;
};

std::optional<Display> display_snapshot(unsigned revision) {
    Display d;
    d.revision = revision;
    if (d.revision & 1) return {};
    auto hz = stain_display_refresh_rate();
    if (hz >= 1 && hz <= 1000000) d.hz = hz;
    stain_display_pixels(&d.render_width, &d.render_height);
    stain_display_output_pixels(&d.output_width, &d.output_height);
    if (d.revision != stain_display_revision()) return {};
    return d;
}

struct Window {
    std::array<uint32_t, 1024> us{};
    uint64_t intervals{};
    uint64_t total{}; // Successful presentations through the last measured interval.
    uint64_t over_100_ms{};
    uint32_t peak_us{};
    Clock::time_point peak_end{};
    Phase phase{};
    unsigned attempt{};
    Display display{};
};

// Start the per-present writes on a fresh line. The UI thread reads
// next and checked_state on every recording tick.
alignas(64) std::atomic<uint64_t> presents{};
std::mutex sampling;
uint64_t vulkan_presents{}, egl_presents{};
Clock::time_point recording_started, previous;
double first_present_ms{};
StainFrameState previous_state;
enum class Series { Empty, Started, Measuring };
Series series{};
Window other, game;
std::string build_code;

// Match the launcher's canonical positive signed 64-bit package code.
std::string package_code() {
    const char* value = std::getenv("STAIN_VERSION_CODE");
    if (!value || *value == '0') return "null";
    std::string_view text(value);
    int64_t code{};
    auto end = text.data() + text.size();
    auto parsed = std::from_chars(text.data(), end, code);
    if (parsed.ec != std::errc{} || parsed.ptr != end || code <= 0) return "null";
    return std::to_string(code);
}

// Independent of the last complete timing window. A resize followed by zero
// or one successful presents must still update the current target and counts.
struct Buffers {
    Display target{};
    uint64_t count{}, mismatches{}, unknown{};
    unsigned width{}, height{};
    bool operator==(const Buffers&) const = default;

    void add(unsigned w, unsigned h) {
        ++count;
        width = w;
        height = h;
        if (!w || !h) ++unknown;
        else if (w != unsigned(target.render_width) || h != unsigned(target.render_height)) {
            ++mismatches;
            if (stain::profile::enabled()) stain::profile::buffer_mismatch();
        }
    }
} buffers;

// The sampling lock protects the display shared by the timing baseline
// and buffer counters. Invalidate the baseline on an unsettled read, but
// only reset counts once we can identify a different settled target.
bool select_display(unsigned revision) {
    const auto d = display_snapshot(revision);
    if (!d || buffers.target != *d) {
        series = Series::Empty;
        if (d) buffers = {*d};
    }
    return d.has_value();
}

enum class Sample { Archived, Current, Previous };

struct Report {
    std::string path;
    uint64_t written{};
    double fps{};
    StainFrameState last_status{};
    Sample last_sample{};
    Buffers last_buffers{};
    bool last_saved{};

    void publish(const Window& window, stain::join::Snapshot snapshot, Sample sample,
                 const Buffers& sizes = {}, bool join_saved = false) {
        const auto status = snapshot.status;
        if (path.empty() || !window.total ||
            (written == window.total && status == last_status && sample == last_sample &&
             sizes == last_buffers && join_saved == last_saved)) return;
        const auto& d = window.display;
        // Both reports run on the UI thread. A completed window is immutable
        // until its total advances, even if join status or geometry changes.
        static uint64_t summarized{};
        static meter_Summary s{};
        if (summarized != window.total) {
            // Blood computes ranks independent of order, so wrapped samples need no reordering.
            auto n = std::min<uint64_t>(window.intervals, window.us.size());
            auto result = stain_meter_summary(window.us.data(), n, d.hz);
            if (stain_last_trap_code() || !result.frames) return;
            s = result;
            summarized = window.total;
        }
        auto tmp = path + ".XXXXXX";
        int fd = mkstemp(tmp.data());
        if (fd < 0) return;
        static constexpr char format[] =
            ",\"network_query\":%s,\"network_unsupported\":%s,\"resolver_called\":%s,\"resolver_failed\":%s"
            ",\"resources_unsupported\":%s,\"window_unsupported\":%s,\"asset_lookup_normalized\":%s"
            ",\"join_duration_ms\":%s,\"join_outcome\":%s,\"join_saved\":%s";
        // Eight flags, a 20-digit uint64_t and a quoted outcome. sizeof includes the terminator.
        char observations[sizeof format + 8 * 5 + 20 + 9]{};
        if (sample != Sample::Archived && stain::join::enabled) {
            using namespace stain::join;
            auto seen = [&](Flag bit, const char* absent = "false") {
                return status.flags & bit ? "true" : absent;
            };
            auto duration = snapshot.duration_ms ? std::to_string(*snapshot.duration_ms) : "null";
            auto outcome = snapshot.duration_ms ? std::string("\"") + join_status(snapshot.outcome) + "\"" : "null";
            snprintf(observations, sizeof observations, format,
                seen(Network), seen(Unsupported), seen(Resolver), seen(Failed),
                seen(Resources, "null"), seen(stain::join::Window, "null"), seen(AssetNormalized, "null"),
                duration.c_str(), outcome.c_str(), join_saved ? "true" : "false");
        }
        char geometry[256]{};
        if (sizes.target.render_width > 0 && sizes.target.render_height > 0) {
            bool known = sizes.width && sizes.height;
            snprintf(geometry, sizeof geometry,
                ",\"target_width\":%d,\"target_height\":%d,\"buffer_width\":%s,\"buffer_height\":%s"
                ",\"buffer_presents\":%" PRIu64 ",\"buffer_mismatches\":%" PRIu64 ",\"buffer_unknown\":%" PRIu64,
                sizes.target.render_width, sizes.target.render_height,
                known ? std::to_string(sizes.width).c_str() : "null",
                known ? std::to_string(sizes.height).c_str() : "null",
                sizes.count, sizes.mismatches, sizes.unknown);
        }
        // Retain hitches that roll out of the 1,024 samples between reports.
        // Only the archived game report spans all measured gameplay this run.
        char run[192]{};
        if (sample == Sample::Archived)
            snprintf(run, sizeof run,
                ",\"run_game_max_ms\":%.3f,\"run_game_max_end_ms\":%.3f,\"run_game_over_100ms\":%" PRIu64,
                window.peak_us / 1000.,
                std::chrono::duration<double, std::milli>(window.peak_end - recording_started).count(),
                window.over_100_ms);
        const char* freshness = "";
        if (sample == Sample::Current) freshness = ",\"sample_current\":true";
        if (sample == Sample::Previous) freshness = ",\"sample_current\":false";
        char budget[128] = "\"refresh_hz\":null,\"budget_us\":null,\"within_budget_pct\":null";
        if (s.budget_us)
            snprintf(budget, sizeof budget,
                "\"refresh_hz\":%.3f,\"budget_us\":%" PRIu32 ",\"within_budget_pct\":%.3f",
                d.hz, s.budget_us, s.within_budget_pct);
        // Even a saturated interval (~4,295 seconds) has a nonzero rate.
        bool ok = dprintf(fd,
            "{\"phase\":\"%s\",\"game_loaded\":%s,\"join_status\":\"%s\",\"total_frames\":%" PRIu64 ",\"frames\":%" PRIu64
            ",\"build_code\":%s,\"first_present_ms\":%.3f,\"fps\":%.6f,\"p50_ms\":%.3f,\"p99_ms\":%.3f,\"max_ms\":%.3f"
            ",\"elapsed_ms\":%.3f,\"low_1pct_fps\":%.6f,\"render_width\":%d,\"render_height\":%d"
            ",\"output_width\":%d,\"output_height\":%d,%s%s%s%s%s}\n",
            label(window.phase), window.phase == Phase::Game ? "true" : "false",
            join_status(status.phase), window.total, s.frames, build_code.c_str(), first_present_ms, s.fps,
            s.p50_us / 1000., s.p99_us / 1000., s.max_us / 1000.,
            s.elapsed_us / 1000., s.low_1pct_fps, d.render_width, d.render_height,
            d.output_width, d.output_height, budget, freshness, observations, geometry, run) > 0;
        if (close(fd) == 0 && ok && rename(tmp.c_str(), path.c_str()) == 0) {
            written = window.total;
            fps = s.fps;
            last_status = status;
            last_sample = sample;
            last_buffers = sizes;
            last_saved = join_saved;
        } else {
            unlink(tmp.c_str());
        }
    }
};
Report latest, gameplay;
Clock::time_point next;
StainFrameState checked_state;
bool terminal{};

// Only the UI checkpoint writes progress. Leave background jobs, redirected
// streams and the desktop launcher alone, including after a foreground change.
void show_meter(Phase phase, const Display& target, double fps, bool finish) {
    auto group = getpgrp();
    if (tcgetpgrp(STDOUT_FILENO) != group || tcgetpgrp(STDERR_FILENO) != group) return;
    pollfd output{STDERR_FILENO, POLLOUT, 0};
    if (poll(&output, 1, 0) != 1 || !(output.revents & POLLOUT)) return;

    char rate[20] = "waiting", size[24] = "--", line[96];
    if (fps > 0) snprintf(rate, sizeof rate, "%.1f FPS", fps);
    if (target.render_width > 0 && target.render_height > 0)
        snprintf(size, sizeof size, "%dx%d", target.render_width, target.render_height);
    auto n = snprintf(line, sizeof line, "\rStain  %-7s  %-13s  target %-11s  join %-7s%s",
                      label(phase), rate, size, join_status(phase), finish ? "\n" : "");
    static std::string previous_line;
    if (n > 0 && size_t(n) < sizeof line && previous_line != line &&
        write(STDERR_FILENO, line, n) == n)
        previous_line = line;
}
} // namespace

static void sample_present(unsigned revision, unsigned width, unsigned height, StainPresenter api);

void stain_record(const char* path, bool save_game) {
    if (!path || path[0] != '/') return;
    build_code = package_code();
    terminal = save_game && isatty(STDOUT_FILENO) && isatty(STDERR_FILENO);
    latest.path = path;
    stain::join::enabled = save_game;
    stain_meter_present = save_game ? sample_present : nullptr;
    if (save_game) {
        gameplay.path = latest.path.substr(0, latest.path.rfind('/') + 1) + "game.json";
        stain::profile::start(build_code.c_str());
    }
    recording_started = Clock::now();
}

unsigned long long stain_frames() {
    return presents.load(std::memory_order_relaxed);
}

// Keep the sampling stack frame and display reads off the normal play path.
[[gnu::noinline]] static void sample_present(unsigned revision, unsigned width, unsigned height,
                                             StainPresenter api) {
    std::lock_guard guard(sampling);
    const auto now = Clock::now();
    const auto current = stain_frame_state();
    // The meter's opening revision precedes the native buffer read. Validate
    // it after reading the display, covering both that read and the lock wait.
    const bool meter = stain_meter_present;
    const bool settled = select_display(meter ? revision : stain_display_revision());
    if (meter && settled) buffers.add(width, height);
    // Include the first presentation after every transition, even when
    // there is no previous timestamp for a frame-time sample.
    if (api == StainPresenter::Vulkan) ++vulkan_presents;
    if (api == StainPresenter::EGL) ++egl_presents;
    // Recording is fixed before renderer startup. All recording writers
    // hold sampling, so only unlocked readers need the counter to be atomic.
    const auto total = presents.load(std::memory_order_relaxed) + 1;
    presents.store(total, std::memory_order_relaxed);
    const auto elapsed = now - previous;
    previous = now;
    if (series == Series::Empty || current.phase != previous_state.phase ||
        current.attempt != previous_state.attempt) {
        // Write once under the sampling lock before any window can be published.
        if (total == 1)
            first_present_ms = std::chrono::duration<double, std::milli>(now - recording_started).count();
        previous_state = current;
        series = settled ? Series::Started : Series::Empty;
        return;
    }
    if (elapsed <= Clock::duration::zero()) return;
    // Keep the last completed game window until a new game has two presents.
    auto& window = current.phase == Phase::Game ? game : other;
    if (series == Series::Started) {
        window.intervals = 0;
        window.phase = current.phase;
        window.attempt = current.attempt;
        window.display = buffers.target;
        series = Series::Measuring;
    }
    const auto us = std::chrono::round<std::chrono::microseconds>(elapsed).count();
    const uint32_t sample = std::clamp<int64_t>(us, 1, UINT32_MAX);
    window.us[window.intervals++ % window.us.size()] = sample;
    if (current.phase == Phase::Game) {
        window.over_100_ms += sample > 100'000;
        if (sample > window.peak_us) {
            window.peak_us = sample;
            window.peak_end = now;
        }
    }
    if (stain::profile::enabled()) stain::profile::interval(sample, now);
    window.total = total;
}

// Display calls this only after a successful Vulkan present or EGL swap.
void stain_present() {
    if (latest.path.empty()) [[likely]]
        presents.fetch_add(1, std::memory_order_relaxed);
    else
        // Smoke has no native buffer read to validate against the display snapshot.
        sample_present(stain_meter_present ? stain_display_revision() : 0, 0, 0, StainPresenter::Unknown);
}

// Keep the snapshot and publication work off ordinary event-loop ticks.
[[gnu::noinline]] static void publish_checkpoint(Clock::time_point now, bool finish) {
    // Retry on the next UI tick if a renderer or join callback is busy.
    // Do not delay the frame loop to publish a periodic diagnostic.
    next = now;
    // UI-only copies. A completed window stays immutable until its total
    // advances, even across display, phase or attempt changes.
    static Window outside, inside;
    Buffers sizes;
    stain::join::Snapshot snapshot;
    bool current;
    std::optional<stain::profile::Snapshot> trace;
    Clock::time_point last_present;
    {
        // Snapshot the windows and join state together. Summaries and file
        // replacement run on the UI thread after releasing the renderer's lock.
        std::unique_lock guard(sampling, std::defer_lock);
        if (finish) guard.lock();
        else if (!guard.try_lock()) return;
        // A window can move to another monitor and back while presentation
        // is paused. Discard the old baseline if we observed the change.
        if (select_display(stain_display_revision()) && stain_meter_present)
            sizes = buffers;
        auto checkpoint = stain::join::checkpoint(finish);
        if (!checkpoint) return;
        // An overdue profile batch can still be waiting for a stage counter.
        // Retry together next tick instead of rewriting both files every tick.
        if (!finish && !checkpoint->profile_ready && stain::profile::enabled() &&
            now >= stain::profile::deadline()) return;
        if (outside.total != other.total) outside = other;
        if (inside.total != game.total) inside = game;
        last_present = previous;
        snapshot = checkpoint->snapshot;
        checked_state = snapshot.status;
        // An attempt can start and load between presents. After the first
        // present in a new window, wait for a second to establish timing.
        // Match the live terminal during a pause. Keep the timing baseline
        // so the full gap counts when the next presentation finally arrives.
        current = series == Series::Measuring && previous_state.phase == snapshot.status.phase &&
                  previous_state.attempt == snapshot.status.attempt &&
                  (!stain_meter_present || now - last_present < std::chrono::seconds(1));
        if (checkpoint->profile_ready) {
            auto phase = snapshot.status.phase;
            trace = {stain_frames(), first_present_ms, sizes.target.render_width, sizes.target.render_height,
                     label(phase), phase == Phase::Game, join_status(phase), snapshot.duration_ms,
                     vulkan_presents, egl_presents, last_present};
            vulkan_presents = egl_presents = 0;
        }
    }
    next = now + std::chrono::seconds(1);
    if (trace) {
        // The UI thread owns window changes. Read the extra geometry only
        // for a settled display checkpoint, outside the presentation lock.
        if (trace->render_width && trace->render_height) {
            trace->output_width = sizes.target.output_width;
            trace->output_height = sizes.target.output_height;
            stain_display_logical_size(&trace->logical_width, &trace->logical_height);
            trace->applied_scale_pct = stain_render_percent();
        }
        stain::profile::publish(*trace);
    }
    if (stain::profile::enabled()) next = std::min(next, stain::profile::deadline());
    // An exit can arrive after the last present. Preserve the measured phase
    // while reporting the current outcome, even if no further frames arrive.
    const auto& window = inside.total > outside.total ? inside : outside;
    // Publish the archive first. A fast exit or failed replacement can
    // leave an older game on disk even when the menu sample is fresh.
    gameplay.publish(inside, {{Phase::Game}, {}}, Sample::Archived);
    const bool saved = inside.total && inside.attempt == snapshot.status.attempt &&
                       gameplay.written == inside.total;
    latest.publish(window, snapshot, current ? Sample::Current : Sample::Previous, sizes, saved);
    if (terminal) {
        bool fresh = current && latest.written == window.total;
        show_meter(snapshot.status.phase, sizes.target, fresh ? latest.fps : 0, finish);
    }
}

void stain_checkpoint(bool finish) {
    if (latest.path.empty()) return;
    const auto now = Clock::now();
    if (!finish && now < next) {
        if (!stain::join::enabled) return;
        // Let the UI tick publish a new attempt or outcome promptly. Frame
        // timing and observation-only updates keep the normal cadence.
        const auto status = stain_frame_state();
        if (status.phase == checked_state.phase && status.attempt == checked_state.attempt) return;
    }
    publish_checkpoint(now, finish);
}
