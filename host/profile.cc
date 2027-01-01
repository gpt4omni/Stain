#include "profile.h"
#include "framerate.h"
#include "gpu_profile.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <concepts>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <numeric>
#include <sched.h>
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
    "queue_idle", "device_idle", "semaphore_wait", "graphics_pipelines", "resolve",
    "asset_index", "asset_hit", "asset_miss", "mapped", "deflate", "inflate", "convert", "shutdown"
};
static_assert(std::size(names) == size_t(Stage::Count));

struct Totals {
    uint64_t count{}, ns{}, max_ns{}, units{};

    void record(uint64_t elapsed_ns) noexcept {
        ++count;
        ns += elapsed_ns;
        max_ns = std::max(max_ns, elapsed_ns);
    }

    void merge(Totals other) noexcept {
        count += other.count;
        ns += other.ns;
        max_ns = std::max(max_ns, other.max_ns);
        units += other.units;
    }
};

// A span's three measurements always land in the same interval. No stage
// lock is held while running the measured operation or writing a report.
struct alignas(64) Counter {
    std::mutex mutex;
    Totals totals;
};
Counter counters[std::size(names)];

// Swap buffers under the existing frame lock. Ranking, process accounting
// and file I/O stay on the UI thread. Never allocate in a presentation.
// Round to the nearest microsecond, just like the rolling meter.
constexpr uint32_t budget_us(unsigned fps) { return (1'000'000 + fps / 2) / fps; }
constexpr uint32_t budget_60hz_us = budget_us(60);
constexpr uint32_t hitch_us = 100'000;
// Even at the minimum 30 FPS, twice the rounded budget fits in uint32_t.
struct FrameTotals {
    uint64_t over_target{}, over_60hz{}, over_100ms{};
    uint64_t excess_us{}, spare_us{}, beyond_twice_us{};

    void include(uint32_t us, uint32_t budget) noexcept {
        over_60hz += us > budget_60hz_us;
        over_100ms += us > hitch_us;
        if (!budget) return;
        over_target += us > budget;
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

// Publish both fields together across render and reporting threads.
std::atomic<SwapchainRequest> latest_swapchain{};

// Sample the calling thread, which can differ from the one writing the report.
// These queries are read-only and never store a thread ID.
Schedule thread_schedule() noexcept {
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
    // UI counters and the presenter's samples can be updated concurrently.
    alignas(64) std::array<Totals, std::size(names)> stages;
    alignas(64) size_t count{};
    uint64_t overflow{}, mismatches{}, untimed_polls{};
    uint32_t max_us{};
    bool present_on_ui{};
    Clock::time_point max_end{};
    FrameTotals overflow_totals;
    Schedule schedule;
    SwapchainRequest swapchain{};
};
Frames batches[2];
Frames* current = &batches[0];
Frames* ready = &batches[1];

// The same UI thread starts profiling and cuts batches. It can record
// directly into the current batch. Other threads keep using stage locks.
thread_local Totals* ui_stages{};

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

bool on_ui_thread() noexcept { return gettid() == getpid(); }

std::optional<rusage> ui_usage() {
    rusage usage{};
    if (!on_ui_thread() || getrusage(RUSAGE_THREAD, &usage)) return {};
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
    if (ui_stages) {
        ui_stages[size_t(stage)].units += units;
        return;
    }
    auto& counter = counters[size_t(stage)];
    std::lock_guard guard(counter.mutex);
    counter.totals.units += units;
}

void detail::record(Stage stage, uint64_t elapsed_ns) noexcept {
    if (ui_stages) {
        ui_stages[size_t(stage)].record(elapsed_ns);
        return;
    }
    auto& counter = counters[size_t(stage)];
    std::lock_guard guard(counter.mutex);
    counter.totals.record(elapsed_ns);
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
    ui_stages = current->stages.data();
    origin = previous = Clock::now();
    detail::active.store(true, std::memory_order_relaxed);
}

void set_display(Backend system) { backend = system; }

void set_swapchain(SwapchainRequest request) noexcept {
    latest_swapchain.store(request, std::memory_order_relaxed);
}

void interval(uint32_t us, Clock::time_point completion) noexcept {
    if (!current->count) {
        current->schedule = thread_schedule();
        current->present_on_ui = on_ui_thread();
    }
    // Keep the first occurrence on ties and the true maximum on overflow.
    // Reuse the meter's completion timestamp. Never read another clock here.
    if (us > current->max_us) {
        current->max_us = us;
        current->max_end = completion;
    }
    if (current->count < current->us.size()) current->us[current->count++] = us;
    else {
        ++current->overflow;
        current->overflow_totals.include(us, target_budget_us);
    }
}

void buffer_mismatch() noexcept { ++current->mismatches; }

Clock::time_point deadline() noexcept {
    return previous + std::chrono::seconds(1);
}

bool cut(bool finish) noexcept {
    if (!enabled() || !ui_stages) return false;
    auto now = Clock::now();
    if (now <= previous || (!finish && now < deadline())) return false;
    // A worker may be preempted while updating a stage. Defer the entire
    // periodic batch in that case, leaving its deadline due for the next
    // tick. Only a final checkpoint waits. Publication needs no stage locks.
    std::array<std::unique_lock<std::mutex>, std::size(names)> guards;
    for (size_t i = 0; i < guards.size(); ++i) {
        guards[i] = std::unique_lock(counters[i].mutex, std::defer_lock);
        if (finish) guards[i].lock();
        else if (!guards[i].try_lock()) return false;
    }
    end = now;
    std::swap(current, ready);
    current->stages.fill({});
    ui_stages = current->stages.data();
    for (size_t i = 0; i < guards.size(); ++i)
        ready->stages[i].merge(std::exchange(counters[i].totals, {}));
    ready->untimed_polls = detail::untimed_polls.exchange(0, std::memory_order_relaxed);
    current->count = current->overflow = current->mismatches = 0;
    current->schedule = {};
    current->max_us = 0;
    current->max_end = {};
    current->overflow_totals = {};
    ready->swapchain = latest_swapchain.load(std::memory_order_relaxed);
    return true;
}

namespace {
double cpu_ms(timeval now, timeval then) {
    return (now.tv_sec - then.tv_sec) * 1000. + (now.tv_usec - then.tv_usec) / 1000.;
}

// One /proc snapshot. VmHWM excludes memory from before exec. Keep the
// optional breakdown separate from totals on kernels that omit it.
struct Resident {
    std::optional<double> current_mib, peak_mib, anon_mib, file_mib, shmem_mib;
};

Resident resident() {
    FILE* file = fopen("/proc/self/status", "re");
    if (!file) return {};
    Resident rss;
    char line[128];
    while (fgets(line, sizeof line, file)) {
        unsigned long kib;
        if (line[0] == 'V') {
            if (sscanf(line, "VmRSS: %lu", &kib) == 1) rss.current_mib = kib / 1024.;
            else if (sscanf(line, "VmHWM: %lu", &kib) == 1) rss.peak_mib = kib / 1024.;
        } else if (line[0] == 'R') {
            if (sscanf(line, "RssAnon: %lu", &kib) == 1) rss.anon_mib = kib / 1024.;
            else if (sscanf(line, "RssFile: %lu", &kib) == 1) rss.file_mib = kib / 1024.;
            else if (sscanf(line, "RssShmem: %lu", &kib) == 1) rss.shmem_mib = kib / 1024.;
        }
        if (rss.current_mib && rss.peak_mib && rss.anon_mib && rss.file_mib && rss.shmem_mib) break;
    }
    fclose(file);
    return rss;
}

// Keys and string values are fixed or prevalidated by the meter. Format
// the many numeric fields directly into a single locale-independent line.
struct JsonLine {
    std::string text;
    JsonLine() { text.reserve(4096); }

    JsonLine& operator<<(std::string_view s) { text += s; return *this; }
    JsonLine& operator<<(char c) { text += c; return *this; }
    JsonLine& operator<<(std::integral auto n) {
        char digits[std::numeric_limits<decltype(n)>::digits10 + 3];
        auto result = std::to_chars(digits, digits + sizeof digits, n);
        text.append(digits, result.ptr);
        return *this;
    }
    JsonLine& operator<<(double n) {
        // Leave room for the sign, decimal point and six fractional digits.
        char digits[std::numeric_limits<double>::max_exponent10 + 12];
        auto result = std::to_chars(digits, digits + sizeof digits, n, std::chars_format::fixed, 6);
        text.append(digits, result.ptr);
        return *this;
    }
};

void write_line(std::string_view line) {
    while (!line.empty()) {
        auto n = write(output, line.data(), line.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            detail::active.store(false, std::memory_order_relaxed);
            ui_stages = nullptr;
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
    const auto& stages = ready->stages;
    const auto untimed_polls = ready->untimed_polls;
    using Millis = std::chrono::duration<double, std::milli>;
    const double wall = Millis(end - previous).count();
    const auto count = snapshot.total_frames - previous_total;
    JsonLine json;
    json << "{\"schema\":1,\"build_code\":" << build
         << ",\"fps_target\":" << fps_target << ",\"requested_scale_pct\":" << requested_scale_pct
         << ",\"display_backend\":" << (backend == Backend::Wayland ? "\"wayland\"" :
                                         backend == Backend::X11 ? "\"x11\"" : "null")
         << ",\"elapsed_ms\":" << Millis(end - origin).count()
         << ",\"interval_ms\":" << wall
         << ",\"user_ms\":" << cpu_ms(usage.ru_utime, last_usage.ru_utime)
         << ",\"system_ms\":" << cpu_ms(usage.ru_stime, last_usage.ru_stime);
    if (ui && last_ui)
        json << ",\"ui_user_ms\":" << cpu_ms(ui->ru_utime, last_ui->ru_utime)
             << ",\"ui_system_ms\":" << cpu_ms(ui->ru_stime, last_ui->ru_stime)
             << ",\"ui_involuntary_cs\":" << ui->ru_nivcsw - last_ui->ru_nivcsw;
    else json << ",\"ui_user_ms\":null,\"ui_system_ms\":null,\"ui_involuntary_cs\":null";
    if (auto s = ui ? thread_schedule() : Schedule{}; s.policy)
        json << ",\"ui_policy\":\"" << s.policy << "\",\"ui_priority\":" << s.priority;
    else json << ",\"ui_policy\":null,\"ui_priority\":null";
    json << ",\"present_on_ui\":" << (!ready->count ? "null" : ready->present_on_ui ? "true" : "false");
    static const long hz = sysconf(_SC_CLK_TCK);
    json << ",\"machine_busy_ms\":";
    if (hz > 0 && busy && last_busy && *busy >= *last_busy)
        json << (*busy - *last_busy) * 1000. / hz;
    else json << "null";
    if (auto s = ready->schedule; s.policy)
        json << ",\"present_policy\":\"" << s.policy << "\",\"present_priority\":" << s.priority;
    else json << ",\"present_policy\":null,\"present_priority\":null";
    if (auto request = ready->swapchain; request.min_images)
        json << ",\"vk_swapchain_present_mode\":" << request.present_mode
             << ",\"vk_swapchain_min_images\":" << request.min_images;
    else json << ",\"vk_swapchain_present_mode\":null,\"vk_swapchain_min_images\":null";
    json << ",\"voluntary_cs\":" << usage.ru_nvcsw - last_usage.ru_nvcsw
         << ",\"involuntary_cs\":" << usage.ru_nivcsw - last_usage.ru_nivcsw;
    auto memory = [&](const char* field, std::optional<double> mib) {
        json << field;
        if (mib) json << *mib;
        else json << "null";
    };
    auto rss = resident();
    memory(",\"rss_mib\":", rss.current_mib);
    memory(",\"peak_rss_mib\":", rss.peak_mib);
    memory(",\"rss_anon_mib\":", rss.anon_mib);
    memory(",\"rss_file_mib\":", rss.file_mib);
    memory(",\"rss_shmem_mib\":", rss.shmem_mib);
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
    json << ",\"phase\":\"" << snapshot.phase << "\",\"game_loaded\":" << (snapshot.game_loaded ? "true" : "false")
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
    auto first = ready->us.begin(), last = first + n;
    if (n) {
        // Select only the reported ranks. Each selection leaves the next
        // rank in a smaller suffix, without fully sorting thousands of frames.
        auto p50 = first + (n - 1) / 2;
        auto p95 = last - 1 - n / 20;
        auto p99 = last - 1 - n / 100;
        std::nth_element(first, p50, last);
        if (p95 != p50) std::nth_element(p50 + 1, p95, last);
        if (p99 != p95) std::nth_element(p95 + 1, p99, last);
        json << ",\"p50_ms\":" << *p50 / 1000.
             << ",\"p95_ms\":" << *p95 / 1000.
             << ",\"p99_ms\":" << *p99 / 1000.
             << ",\"max_ms\":" << ready->max_us / 1000.;
    } else json << ",\"p50_ms\":null,\"p95_ms\":null,\"p99_ms\":null,\"max_ms\":null";
    // The longest ceil(n / 100) retained frames start at p99, or one
    // past it for exact multiples of 100. The partition suffices for a sum.
    auto tail = last - (n + 99) / 100;
    json << ",\"frame_tail_1pct_us\":" << std::accumulate(tail, last, uint64_t{});
    json << ",\"max_frame_end_ms\":";
    if (n && ready->max_end != Clock::time_point{} && ready->max_end >= origin && ready->max_end <= end)
        json << Millis(ready->max_end - origin).count();
    else json << "null";
    // Count strict thresholds in rounded microseconds, including overflow.
    // Keep this work off the presentation path for all retained samples.
    auto times = ready->overflow_totals;
    for (auto it = first; it != last; ++it) times.include(*it, target_budget_us);
    json << ",\"frames_over_target\":";
    if (fps_target) {
        json << times.over_target
             << ",\"frame_excess_us\":" << times.excess_us
             << ",\"frame_spare_us\":" << times.spare_us
             << ",\"frame_excess_twice_us\":" << times.beyond_twice_us;
    } else json << "null";
    json << ",\"frames_over_60hz\":" << times.over_60hz
         << ",\"frames_over_100ms\":" << times.over_100ms;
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
    write_line(json.text);
    previous = end;
    previous_total = snapshot.total_frames;
    last_usage = usage;
    last_ui = ui;
    last_busy = busy;
}
} // namespace stain::profile
