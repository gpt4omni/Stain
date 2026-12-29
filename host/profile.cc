#include "profile.h"
#include "framerate.h"
#include "gpu_profile.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <iomanip>
#include <locale>
#include <mutex>
#include <sched.h>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <unistd.h>
#include <utility>

namespace stain::profile {
namespace {
using Clock = std::chrono::steady_clock;
constexpr const char* names[] = {
    "startup", "load", "configure", "tick", "message", "input", "mouse_lock", "session", "java", "join",
    "pump", "poll", "wait", "frame_callback", "frame_delay", "display_wake", "posted_wake", "looper_wake",
    "wait_overrun", "worker_wait",
    "present", "acquire_image", "submit", "fence_wait", "swapchain_create", "display_resize",
    "asset_index", "asset_hit", "asset_miss", "mapped", "deflate", "inflate", "convert", "shutdown"
};
static_assert(std::size(names) == size_t(Stage::Count));

struct Totals {
    uint64_t count{}, ns{}, max_ns{}, units{};
};

// A span's three measurements always land in the same interval. No stage
// lock is held while running the measured operation or writing a report.
// Flip stages along with the frame batch. A writer reads this index
// under its stage lock so publication can drain the prior batch safely.
std::atomic<size_t> stage_batch{};
struct alignas(64) Counter {
    std::mutex mutex;
    Totals totals[2];
    Totals& collecting() { return totals[stage_batch.load(std::memory_order_relaxed)]; }
};
Counter counters[std::size(names)];

// Swap buffers under the existing frame lock. Sorting, process accounting
// and file I/O stay on the UI thread. Never allocate in a presentation.
// Round to the nearest microsecond, just like the rolling meter.
constexpr uint32_t budget_us(unsigned fps) { return (1'000'000 + fps / 2) / fps; }
constexpr uint32_t budget_60hz_us = budget_us(60);
// Even at the minimum 30 FPS, twice the rounded budget fits in uint32_t.
struct BudgetTimes {
    uint64_t excess_us{}, spare_us{}, beyond_twice_us{};

    void include(uint32_t us, uint32_t budget) noexcept {
        auto clipped = std::min(us, budget);
        excess_us += us - clipped;
        spare_us += budget - clipped;
        beyond_twice_us += us - std::min(us, 2 * budget);
    }
};
struct Schedule {
    const char* policy{};
    int priority{};
};

// Sample the calling thread, which can differ from the one writing the report.
// These queries are read-only and never store a thread ID.
Schedule present_schedule() noexcept {
    int policy = sched_getscheduler(0);
    if (policy < 0) return {};
    policy &= ~SCHED_RESET_ON_FORK;
    switch (policy) {
    case SCHED_OTHER: return {"other"};
    case SCHED_BATCH: return {"batch"};
    case SCHED_IDLE: return {"idle"};
    case SCHED_FIFO:
    case SCHED_RR: {
        sched_param param{};
        if (sched_getparam(0, &param) != 0 || param.sched_priority <= 0) return {};
        return {policy == SCHED_FIFO ? "fifo" : "rr", param.sched_priority};
    }
    default: return {};
    }
}

struct Frames {
    // At 4,000 FPS a late checkpoint can exhaust 4,096 entries in
    // 1.024 seconds. Keep two seconds of intervals before clipping ranks.
    std::array<uint32_t, 8192> us;
    size_t count{};
    uint64_t overflow{}, mismatches{}, untimed_polls{};
    uint32_t max_us{};
    Clock::time_point max_end{};
    uint64_t overflow_over_target{}, overflow_over_60hz{};
    BudgetTimes overflow_times;
    Schedule schedule;
};
Frames batches[2];
Frames* current = &batches[0];
Frames* ready = &batches[1];

int output = -1;
std::string build;
Backend backend{};
unsigned fps_target{}, requested_scale_pct = 100;
uint32_t target_budget_us{};
Clock::time_point origin, previous, end;
uint64_t previous_total{};
rusage last_usage{};
std::optional<rusage> last_ui;
std::optional<uint64_t> last_busy;

// Read one aggregate CPU line per checkpoint. No process names or IDs.
// User and nice already include guest time. Exclude idle, iowait and steal.
std::optional<uint64_t> machine_busy_ticks() {
    FILE* file = fopen("/proc/stat", "re");
    if (!file) return {};
    unsigned long long user, nice, system, idle, wait, irq, softirq;
    int fields = fscanf(file, "cpu %llu %llu %llu %llu %llu %llu %llu",
                        &user, &nice, &system, &idle, &wait, &irq, &softirq);
    fclose(file);
    if (fields != 7) return {};
    return user + nice + system + irq + softirq;
}

std::optional<rusage> ui_usage() {
    rusage usage{};
    if (gettid() != getpid() || getrusage(RUSAGE_THREAD, &usage)) return {};
    return usage;
}

// Record the launch request even if the display later falls back to native
// resolution. Only canonical scale values below 100 change the default.
unsigned requested_scale() {
    const char* value = std::getenv("STAIN_RENDER_SCALE");
    if (!value || std::string_view(value).size() != 2) return 100;
    unsigned scale{};
    auto result = std::from_chars(value, value + 2, scale);
    return result.ec == std::errc{} && result.ptr == value + 2 && scale >= 25 ? scale : 100;
}
} // namespace

void detail::add(Stage stage, uint64_t units) noexcept {
    auto& counter = counters[size_t(stage)];
    std::lock_guard guard(counter.mutex);
    counter.collecting().units += units;
}

void detail::record(Stage stage, uint64_t elapsed_ns) noexcept {
    auto& counter = counters[size_t(stage)];
    std::lock_guard guard(counter.mutex);
    auto& t = counter.collecting();
    ++t.count;
    t.ns += elapsed_ns;
    t.max_ns = std::max(t.max_ns, elapsed_ns);
}

void start(const char* build_code) {
    const char* path = std::getenv("STAIN_TRACE_FILE");
    if (output >= 0 || !path || !*path) return;
    if (*path == '/')
        output = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (output < 0) {
        std::fputs("stain: cannot create profile\n", stderr);
        return;
    }
    build = build_code;
    fps_target = framerate::target();
    if (fps_target) target_budget_us = budget_us(fps_target);
    requested_scale_pct = requested_scale();
    getrusage(RUSAGE_SELF, &last_usage);
    last_ui = ui_usage();
    last_busy = machine_busy_ticks();
    origin = previous = Clock::now();
    detail::active.store(true, std::memory_order_relaxed);
}

void set_display(Backend system) { backend = system; }

void interval(uint32_t us, Clock::time_point completion) noexcept {
    if (!current->count) current->schedule = present_schedule();
    // Keep the first occurrence on ties and the true maximum on overflow.
    // Reuse the meter's completion timestamp. Never read another clock here.
    if (us > current->max_us) {
        current->max_us = us;
        current->max_end = completion;
    }
    if (current->count < current->us.size()) current->us[current->count++] = us;
    else {
        ++current->overflow;
        current->overflow_over_target += fps_target && us > target_budget_us;
        current->overflow_over_60hz += us > budget_60hz_us;
        if (fps_target) current->overflow_times.include(us, target_budget_us);
    }
}

void buffer_mismatch() noexcept { ++current->mismatches; }

Clock::time_point deadline() noexcept {
    return previous + std::chrono::seconds(1);
}

bool cut(bool finish) noexcept {
    if (!enabled()) return false;
    auto now = Clock::now();
    if (now <= previous || (!finish && now < deadline())) return false;
    end = now;
    std::swap(current, ready);
    stage_batch.store(current - batches, std::memory_order_relaxed);
    ready->untimed_polls = detail::untimed_polls.exchange(0, std::memory_order_relaxed);
    current->count = current->overflow = current->mismatches = 0;
    current->schedule = {};
    current->max_us = 0;
    current->max_end = {};
    current->overflow_over_target = current->overflow_over_60hz = 0;
    current->overflow_times = {};
    return true;
}

namespace {
double cpu_ms(timeval now, timeval then) {
    return (now.tv_sec - then.tv_sec) * 1000. + (now.tv_usec - then.tv_usec) / 1000.;
}

// ru_maxrss is a historical maximum. Read the current resident set.
std::optional<double> resident_mib() {
    FILE* file = fopen("/proc/self/statm", "re");
    if (!file) return {};
    unsigned long pages, resident;
    int n = fscanf(file, "%lu %lu", &pages, &resident);
    fclose(file);
    auto page = sysconf(_SC_PAGESIZE);
    if (n != 2 || page <= 0) return {};
    return double(resident) * page / (1024 * 1024);
}

void write_line(std::string_view line) {
    while (!line.empty()) {
        auto n = write(output, line.data(), line.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            detail::active.store(false, std::memory_order_relaxed);
            close(output);
            output = -1;
            std::fputs("stain: profile write failed\n", stderr);
            return;
        }
        line.remove_prefix(n);
    }
}
} // namespace

void publish(const Snapshot& snapshot) {
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    auto ui = ui_usage();
    auto busy = machine_busy_ticks();
    std::array<Totals, std::size(names)> stages;
    const auto untimed_polls = ready->untimed_polls;
    for (size_t i = 0; i < stages.size(); ++i) {
        std::lock_guard guard(counters[i].mutex);
        stages[i] = std::exchange(counters[i].totals[ready - batches], {});
    }
    using Millis = std::chrono::duration<double, std::milli>;
    const double wall = Millis(end - previous).count();
    const auto count = snapshot.total_frames - previous_total;
    std::ostringstream json;
    json.imbue(std::locale::classic());
    json << std::fixed << std::setprecision(6)
         << "{\"schema\":1,\"build_code\":" << build
         << ",\"fps_target\":" << fps_target << ",\"requested_scale_pct\":" << requested_scale_pct
         << ",\"display_backend\":" << (backend == Backend::Wayland ? "\"wayland\"" :
                                         backend == Backend::X11 ? "\"x11\"" : "null")
         << ",\"elapsed_ms\":" << Millis(end - origin).count()
         << ",\"interval_ms\":" << wall
         << ",\"user_ms\":" << cpu_ms(usage.ru_utime, last_usage.ru_utime)
         << ",\"system_ms\":" << cpu_ms(usage.ru_stime, last_usage.ru_stime);
    if (ui && last_ui)
        json << ",\"ui_user_ms\":" << cpu_ms(ui->ru_utime, last_ui->ru_utime)
             << ",\"ui_system_ms\":" << cpu_ms(ui->ru_stime, last_ui->ru_stime);
    else json << ",\"ui_user_ms\":null,\"ui_system_ms\":null";
    static const long hz = sysconf(_SC_CLK_TCK);
    json << ",\"machine_busy_ms\":";
    if (hz > 0 && busy && last_busy && *busy >= *last_busy)
        json << (*busy - *last_busy) * 1000. / hz;
    else json << "null";
    if (auto s = ready->schedule; s.policy)
        json << ",\"present_policy\":\"" << s.policy << "\",\"present_priority\":" << s.priority;
    else json << ",\"present_policy\":null,\"present_priority\":null";
    json << ",\"voluntary_cs\":" << usage.ru_nvcsw - last_usage.ru_nvcsw
         << ",\"involuntary_cs\":" << usage.ru_nivcsw - last_usage.ru_nivcsw
         << ",\"rss_mib\":";
    if (auto rss = resident_mib()) json << *rss;
    else json << "null";
    if (auto gpu = gpu_sample())
        json << ",\"gpu_busy_pct\":" << gpu->busy_pct << ",\"gpu_busy_source\":\"" << gpu->source << '"';
    else json << ",\"gpu_busy_pct\":null,\"gpu_busy_source\":null";
    json << ",\"total_frames\":" << snapshot.total_frames
         << ",\"presents\":" << count << ",\"fps\":" << count * 1000. / wall
         << ",\"vulkan_presents\":" << snapshot.vulkan_presents
         << ",\"egl_presents\":" << snapshot.egl_presents
         << ",\"first_present_ms\":";
    if (snapshot.total_frames) json << snapshot.first_present_ms;
    else json << "null";
    json << ",\"phase\":\"" << snapshot.phase << "\",\"game_loaded\":" << std::boolalpha << snapshot.game_loaded
         << ",\"join_status\":\"" << snapshot.join_status << "\",\"join_duration_ms\":";
    if (snapshot.join_duration_ms) json << *snapshot.join_duration_ms;
    else json << "null";
    json << ",\"present_age_ms\":";
    if (snapshot.total_frames && snapshot.last_present != Clock::time_point{} && snapshot.last_present <= end)
        json << Millis(end - snapshot.last_present).count();
    else json << "null";
    auto n = ready->count;
    json << ",\"applied_scale_pct\":";
    if (snapshot.applied_scale_pct) json << snapshot.applied_scale_pct;
    else json << "null";
    json << ",\"logical_width\":" << snapshot.logical_width << ",\"logical_height\":" << snapshot.logical_height
         << ",\"output_width\":" << snapshot.output_width << ",\"output_height\":" << snapshot.output_height
         << ",\"render_width\":" << snapshot.render_width << ",\"render_height\":" << snapshot.render_height
         << ",\"buffer_mismatches\":" << ready->mismatches
         << ",\"frame_count\":" << n << ",\"frame_overflow\":" << ready->overflow;
    if (n) {
        auto& us = ready->us;
        std::sort(us.begin(), us.begin() + n);
        json << ",\"p50_ms\":" << us[(n - 1) / 2] / 1000.
             << ",\"p95_ms\":" << us[n - 1 - n / 20] / 1000.
             << ",\"p99_ms\":" << us[n - 1 - n / 100] / 1000.
             << ",\"max_ms\":" << ready->max_us / 1000.;
    } else json << ",\"p50_ms\":null,\"p95_ms\":null,\"p99_ms\":null,\"max_ms\":null";
    json << ",\"max_frame_end_ms\":";
    if (n && ready->max_end != Clock::time_point{} && ready->max_end >= origin && ready->max_end <= end)
        json << Millis(ready->max_end - origin).count();
    else json << "null";
    // Strictly over budget in the meter's rounded microseconds. Count the
    // sorted sample here so the normal presentation path does no extra work.
    auto over = [&](uint32_t budget) {
        auto last = ready->us.begin() + n;
        return last - std::upper_bound(ready->us.begin(), last, budget);
    };
    json << ",\"frames_over_target\":";
    if (fps_target) {
        json << over(target_budget_us) + ready->overflow_over_target;
        // Include overflow and do the retained-sample work after releasing
        // the frame lock. Each sum is in rounded interval microseconds.
        auto times = ready->overflow_times;
        for (size_t i = 0; i < n; ++i) times.include(ready->us[i], target_budget_us);
        json << ",\"frame_excess_us\":" << times.excess_us
             << ",\"frame_spare_us\":" << times.spare_us
             << ",\"frame_excess_twice_us\":" << times.beyond_twice_us;
    } else json << "null";
    json << ",\"frames_over_60hz\":" << over(budget_60hz_us) + ready->overflow_over_60hz;
    json << ",\"stages\":{";
    for (size_t i = 0; i < stages.size(); ++i) {
        if (i) json << ',';
        const auto& s = stages[i];
        json << '"' << names[i] << "\":{";
        if (i == size_t(Stage::Poll)) json << "\"timed_count\":" << s.count << ',';
        auto calls = s.count + (i == size_t(Stage::Poll) ? untimed_polls : 0);
        json << "\"count\":" << calls << ",\"ns\":" << s.ns
             << ",\"max_ns\":" << s.max_ns << ",\"units\":" << s.units << '}';
    }
    json << "}}\n";
    write_line(json.view());
    previous = end;
    previous_total = snapshot.total_frames;
    last_usage = usage;
    last_ui = ui;
    last_busy = busy;
}
} // namespace stain::profile
