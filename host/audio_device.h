#pragma once

#include <SDL3/SDL_audio.h>
#include <atomic>
#include <ctime>
#include <mutex>
#include <semaphore.h>

namespace stain::audio {

// Call on the main thread before guest workers start opening streams.
bool init();
SDL_AudioStream* open_stream(const SDL_AudioSpec& spec, SDL_AudioStreamCallback callback, void* data);

// SDL can service a single host period in several back-to-back pulls.
// Accessed only by the callback, which runs under the stream lock.
class PullPeriod {
public:
    int observe(int bytes, int bytes_per_second, Uint64 now_ns);
    int queue_target(int bytes, int bytes_per_second, int frame_bytes, Uint64 now_ns);

private:
    Uint64 next_ns = 0;
    int current = 0, previous = 0;
};

// One interleaved, signed 16-bit output stream. Writes block for room in
// SDL's queue. Closing the device interrupts a pending write.
class Device {
public:
    ~Device() {
        close();
        if (initialized) sem_destroy(&ready);
    }
    bool open(int rate, int channels, int frames, int count);
    bool write(const void* samples, int bytes);
    void close();

private:
    void wake();
    bool wait(int milliseconds, timespec& deadline);

    std::mutex writer;
    SDL_AudioStream* stream = nullptr;
    int frame_bytes = 0, minimum = 0, maximum = 0;
    std::atomic<int> target_bytes{0};
    PullPeriod pulls;
    sem_t ready{};
    bool batch_pulls = false;
    std::atomic<bool> closed{false};
    std::atomic_flag pending{};
    const bool initialized = sem_init(&ready, 0, 0) == 0;
};

} // namespace stain::audio
