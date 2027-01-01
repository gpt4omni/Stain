#include "audio_device.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

namespace stain::audio {
namespace {
int percent = 100;
bool muted = false;
std::mutex outputs_mutex;
std::vector<SDL_AudioDeviceID> outputs;

int configured_volume() {
    if (const auto* text = std::getenv("STAIN_VOLUME")) {
        if (text[0] == '0' && text[1]) return 100;
        const auto* end = text + std::strlen(text);
        unsigned value;
        auto result = std::from_chars(text, end, value);
        if (result.ec == std::errc{} && result.ptr == end && value <= 100)
            return int(value);
    }
    return 100;
}

float gain() { return muted ? 0.f : percent / 100.f; }

// SDL applies device gain on top of the guest's per-stream volume. Never
// hold outputs_mutex while entering SDL: a player callback can be running.
bool add_output(SDL_AudioDeviceID device) {
    std::unique_lock lock(outputs_mutex);
    // A shortcut can change the target while the stream is opening.
    for (float applied = 1.f; applied != gain();) {
        applied = gain();
        lock.unlock();
        if (!SDL_SetAudioDeviceGain(device, applied)) return false;
        lock.lock();
    }
    outputs.push_back(device);
    return true;
}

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
    percent = configured_volume();
    muted = false;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        report_error();
        return false;
    }
    // Set this before opening the device, after discovery. Otherwise SDL
    // caches the hint on PulseAudio's discovery thread until process exit.
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256", SDL_HINT_DEFAULT);
    return true;
}

int volume() { return percent; }

bool toggle_mute() {
    std::unique_lock lock(outputs_mutex);
    const auto active = outputs;
    muted = !muted;
    const float target = gain();
    lock.unlock();
    // IDs remain safe to pass to SDL even if a mixer closes concurrently.
    for (auto device : active) SDL_SetAudioDeviceGain(device, target);
    return muted;
}

SDL_AudioStream* open_stream(const SDL_AudioSpec& spec, SDL_AudioStreamCallback callback, void* data) {
    cleanup_on_exit();
    auto stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, callback, data);
    if (stream && add_output(SDL_GetAudioStreamDevice(stream))) return stream;
    report_error();
    if (stream) SDL_DestroyAudioStream(stream);
    return nullptr;
}

void close_stream(SDL_AudioStream* stream) {
    cleanup_on_exit();
    // Wait for any in-flight refill before the player or its handles die.
    SDL_SetAudioStreamGetCallback(stream, nullptr, nullptr);
    const auto device = SDL_GetAudioStreamDevice(stream);
    {
        std::lock_guard lock(outputs_mutex);
        std::erase(outputs, device);
    }
    SDL_DestroyAudioStream(stream);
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
    return burst + std::max(chunk, resampler_frames * frame_bytes);
}

// SDL calls back under its own stream lock. Never take the writer mutex
// here. Coalesce pulls so an idle device accumulates at most one wakeup.
void Device::wake() {
    if (initialized && !pending.test() && !pending.test_and_set()) sem_post(&ready);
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
    minimum = std::clamp(frames * (count ? count : 2), 2 * resampler_frames, rate) * frame_bytes;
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
            if (target != device.target_bytes.load(std::memory_order_relaxed))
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
        close_stream(stream);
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
        // We are the sole writer. Every pull signals under the SDL stream
        // lock, so without a pending wake we can reuse the last write's
        // depth. Invalidate it before a wait can consume that signal.
        const int queued = cached_queue >= 0 && !pending.test()
            ? cached_queue : SDL_GetAudioStreamQueued(stream);
        cached_queue = -1;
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
        cached_queue = queued + n;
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
    close_stream(stream);
    stream = nullptr;
}
} // namespace stain::audio
