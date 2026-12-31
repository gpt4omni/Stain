#include "audio_device.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cerrno>
#include <ctime>
#include <cstdint>
#include <cstdio>

namespace stain::audio {
namespace {
constexpr int minimum_pull_frames = 16;

// SDL caches hints and errors in thread-local storage. The game can open,
// write and close a stream on different workers, each with its own cache.
void cleanup_on_exit() {
    struct Cleanup { ~Cleanup() { SDL_CleanupTLS(); } };
    thread_local Cleanup cleanup;
}

void report_error() {
    static std::atomic_flag reported;
    if (!reported.test_and_set())
        std::fprintf(stderr, "stain: cannot start audio (%s). Check your default output device.\n",
                     SDL_GetError());
}
} // namespace

bool init() {
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        report_error();
        return false;
    }
    // Set this before opening the device, after discovery. Otherwise SDL
    // caches the hint on PulseAudio's discovery thread until process exit.
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256", SDL_HINT_DEFAULT);
    return true;
}

SDL_AudioStream* open_stream(const SDL_AudioSpec& spec, SDL_AudioStreamCallback callback, void* data) {
    cleanup_on_exit();
    auto stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, callback, data);
    if (!stream) report_error();
    return stream;
}

int PullPeriod::observe(int bytes, int bytes_per_second, Uint64 now_ns) {
    // Treat pulls less than half a buffer apart as one burst. Keep the
    // last complete burst while measuring its replacement.
    if (now_ns >= next_ns) {
        previous = current;
        current = 0;
    }
    next_ns = now_ns + Uint64(bytes) * SDL_NS_PER_SECOND / (2 * bytes_per_second);
    current += std::min(bytes, bytes_per_second - current);
    return std::max(current, previous);
}

int PullPeriod::queue_target(int bytes, int bytes_per_second, int frame_bytes, Uint64 now_ns) {
    // Keep one pull in reserve. A split request can end in just a few
    // frames, too few for SDL's resampler to look ahead on the next burst.
    const int chunk = std::min(bytes, bytes_per_second);
    const int burst = observe(chunk, bytes_per_second, now_ns);
    return burst + std::max(chunk, minimum_pull_frames * frame_bytes);
}

// SDL calls back under its own stream lock. Never take the writer mutex
// here. Coalesce pulls so an idle device accumulates at most one wakeup.
void Device::wake() {
    if (initialized && !pending.test_and_set()) sem_post(&ready);
}

// The writer normally sleeps for a full device period. Block directly
// instead of yielding repeatedly before each sleep.
bool Device::wait(int milliseconds, timespec& deadline) {
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return false;
    if (!deadline.tv_sec && !deadline.tv_nsec) {
        deadline = now;
        deadline.tv_nsec += milliseconds * 1'000'000L;
        deadline.tv_sec += deadline.tv_nsec / 1'000'000'000L;
        deadline.tv_nsec %= 1'000'000'000L;
    } else if (now.tv_sec > deadline.tv_sec ||
               (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) {
        // A pending semaphore post can succeed even after the deadline.
        return false;
    }
    while (sem_clockwait(&ready, CLOCK_MONOTONIC, &deadline))
        if (errno != EINTR) return false;
    pending.clear();
    return true;
}

bool Device::open(int rate, int channels, int frames, int count) {
    std::lock_guard lock(writer);
    if (!initialized || closed || stream || rate < 8000 || rate > 192000 ||
        channels < 1 || channels > 8 ||
        frames < 0 || count < 0 || frames > rate || count > rate ||
        int64_t(frames) * count > rate) return false;

    // Keep the mixer's requested depth and enough input for the resampler
    // to look ahead. A large opening period must not become a permanent
    // queue minimum if the user switches to a lower-latency output.
    frame_bytes = channels * sizeof(int16_t);
    minimum = std::clamp(frames * (count ? count : 2), 2 * minimum_pull_frames, rate) * frame_bytes;
    maximum = rate * frame_bytes;

    const char* driver = SDL_GetCurrentAudioDriver();
    const bool pipewire = driver && SDL_strcmp(driver, "pipewire") == 0;
    batch_pulls = pipewire || (driver && SDL_strcmp(driver, "pulseaudio") == 0);

    SDL_AudioSpec spec{SDL_AUDIO_S16LE, channels, rate};
    auto pull = [](void* user, SDL_AudioStream*, int, int total) {
        // A new default output can request a different period. SDL gives
        // the total in input bytes, accounting for resampling.
        auto& device = *static_cast<Device*>(user);
        if (total > 0) {
            // Queue one complete burst plus one SDL pull in reserve.
            // For regular, evenly spaced pulls this is two periods.
            const int target = device.batch_pulls
                ? device.pulls.queue_target(total, device.maximum, device.frame_bytes, SDL_GetTicksNS())
                : 2 * std::min(total, device.maximum);
            device.target_bytes.store(target, std::memory_order_relaxed);
        }
        device.wake();
    };
    stream = open_stream(spec, pull, this);
    if (!stream) return false;

    SDL_AudioSpec output{};
    int burst = 0;
    if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(stream), &output, &burst) ||
        output.freq <= 0 || !SDL_ResumeAudioStreamDevice(stream)) {
        report_error();
        SDL_DestroyAudioStream(stream);
        stream = nullptr;
        return false;
    }
    // PipeWire can drop the first device period while linking the graph.
    // Let that first pull play silence before accepting the game's PCM.
    // A suspended route may never pull, so bound this one-time wait.
    if (pipewire) {
        timespec deadline{};
        wait(15, deadline);
    }

    // A pull may already have reported the actual period during startup.
    const int64_t period = (int64_t(burst) * rate + output.freq - 1) / output.freq;
    const int initial = int(std::clamp<int64_t>(period, 0, rate)) * frame_bytes;
    int unset = 0;
    target_bytes.compare_exchange_strong(unset, 2 * initial, std::memory_order_relaxed);
    return true;
}

bool Device::write(const void* samples, int bytes) {
    std::lock_guard lock(writer);
    if (!stream || closed || !samples || bytes < 0 || bytes % frame_bytes) return false;
    cleanup_on_exit();
    auto data = static_cast<const uint8_t*>(samples);
    timespec deadline{};
    int previous = 0;
    while (bytes > 0) {
        if (closed) return false;
        const int queued = SDL_GetAudioStreamQueued(stream);
        if (queued < 0) return false;
        // Grow for larger pulls and return to the normal queue depth
        // when they stop. Keep the one-second cap even for large requests.
        const int target = target_bytes.load(std::memory_order_relaxed);
        const int capacity = std::clamp(target, minimum, maximum);
        if (queued >= capacity) {
            // SDL calls back before it consumes input. Only restart the
            // deadline for real progress, including a larger old queue
            // still draining after the output period shrank.
            if (queued < previous) deadline = {};
            previous = queued;
            if (!wait(1000, deadline)) return false;
            continue;
        }
        const int n = std::min(bytes, capacity - queued);
        if (!SDL_PutAudioStreamData(stream, data, n)) return false;
        deadline = {};
        data += n;
        bytes -= n;
    }
    return true;
}

void Device::close() {
    closed = true;
    wake();
    std::lock_guard lock(writer);
    if (!stream) return;
    cleanup_on_exit();
    SDL_SetAudioStreamGetCallback(stream, nullptr, nullptr);
    SDL_DestroyAudioStream(stream);
    stream = nullptr;
}
} // namespace stain::audio
