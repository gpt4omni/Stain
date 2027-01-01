#include "audio.h"
#include "audio_device.h"

#include <SDL3/SDL.h>
#include <SLES/OpenSLES_Android.h>
#include <atomic>
#include <barrier>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <thread>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d failed %s (%s)\n", __FILE__, __LINE__, #expr, SDL_GetError()); \
    std::abort(); \
} } while (false)

// Observe the actual SDL mix on the dummy device without exposing a test
// interface in the runtime or replacing SDL's conversion and playback path.
static SDL_AudioStream* stream;
extern "C" decltype(SDL_OpenAudioDeviceStream) __real_SDL_OpenAudioDeviceStream;
extern "C" SDL_AudioStream* __wrap_SDL_OpenAudioDeviceStream(
    SDL_AudioDeviceID device, const SDL_AudioSpec* spec, SDL_AudioStreamCallback callback, void* data) {
    CHECK(device == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK);
    stream = __real_SDL_OpenAudioDeviceStream(device, spec, callback, data);
    return stream;
}

namespace {
using U = SLuint32;
unsigned exports = 0;
void check_export(const char* lib, const char* name, void* address) {
    CHECK(!std::strcmp(lib, "libOpenSLES.so"));
    CHECK(address && stain_audio(name) == address);
    ++exports;
}

template<class T> T interface(SLObjectItf object, const char* name) {
    auto* id = static_cast<const SLInterfaceID*>(stain_audio(name));
    CHECK(id && *id);
    // Verify UUID matching even when a client passes a copy.
    auto copy = **id;
    T itf{};
    CHECK((*object)->GetInterface(object, &copy, &itf) == SL_RESULT_SUCCESS && itf);
    return itf;
}

std::atomic<unsigned> callbacks;

struct Mix {
    float left;
    float step = 0;
    std::atomic<unsigned> frames{};
};

void check_mix(void* context, const SDL_AudioSpec* spec, float* buffer, int bytes) {
    CHECK(spec->channels == 2 && spec->freq == 48000);
    auto& mix = *static_cast<Mix*>(context);
    const unsigned start = mix.frames;
    unsigned frames = 0;
    for (int i = 0; i < bytes / int(sizeof(float)); i += 2) {
        if (buffer[i] == 0 && buffer[i + 1] == 0) continue;
        const float left = mix.left + mix.step * (start + frames);
        CHECK(std::abs(buffer[i] - left) < 0.00001f);
        CHECK(std::abs(buffer[i + 1] + 2 * left) < 0.00001f);
        ++frames;
    }
    mix.frames += frames;
}

void test_volume_config() {
    auto check = [](const char* text, int expected) {
        CHECK((text ? setenv("STAIN_VOLUME", text, 1) : unsetenv("STAIN_VOLUME")) == 0);
        CHECK(stain::audio::init());
        CHECK(stain::audio::volume() == expected);
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    };
    check(nullptr, 100);
    for (const char* invalid : {"", "00", "01", "1.5", "50%", "-1", "+25", "101", "999999999999999"})
        check(invalid, 100);
    check("100", 100);
    check("1", 1);
    CHECK(setenv("STAIN_VOLUME", "0", 1) == 0 && stain::audio::init());
    {
        stain::audio::Device device;
        CHECK(stain::audio::volume() == 0 && device.open(48000, 2, 128, 2));
        auto playback = SDL_GetAudioStreamDevice(stream);
        CHECK(SDL_GetAudioDeviceGain(playback) == 0.f);
        CHECK(stain::audio::toggle_mute());
        CHECK(!stain::audio::toggle_mute());
        CHECK(SDL_GetAudioDeviceGain(playback) == 0.f);
    }
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

void test_play_state(SLObjectItf object) {
    auto play = interface<SLPlayItf>(object, "SL_IID_PLAY");
    auto set = [&](U state) { CHECK(!(*play)->SetPlayState(play, state)); };
    std::barrier sync(2);
    constexpr int rounds = 100;
    std::thread worker([&] {
        for (int i = 0; i < rounds; ++i) {
            sync.arrive_and_wait();
            set(SL_PLAYSTATE_PLAYING);
            sync.arrive_and_wait();
        }
        SDL_CleanupTLS();
    });
    for (int i = 0; i < rounds; ++i) {
        sync.arrive_and_wait();
        set(i % 2 ? SL_PLAYSTATE_PAUSED : SL_PLAYSTATE_STOPPED);
        sync.arrive_and_wait();
        U state{};
        CHECK(!(*play)->GetPlayState(play, &state));
        CHECK(SDL_AudioStreamDevicePaused(stream) == (state != SL_PLAYSTATE_PLAYING));
    }
    worker.join();
    set(SL_PLAYSTATE_STOPPED);
}

void destroy_during_refill(SLObjectItf object) {
    constexpr unsigned char empty[19200]{};
    auto queue = interface<SLBufferQueueItf>(object, "SL_IID_BUFFERQUEUE");
    auto play = interface<SLPlayItf>(object, "SL_IID_PLAY");
    callbacks = 0;
    auto refill_once = [](SLBufferQueueItf q, void*) {
        ++callbacks;
        SDL_Delay(30);
        SLBufferQueueState state{};
        CHECK(!(*q)->GetState(q, &state) && state.count == 0);
        ++callbacks;
    };
    CHECK(!(*queue)->RegisterCallback(queue, refill_once, nullptr));
    CHECK(!(*queue)->Enqueue(queue, empty, sizeof(empty)));
    CHECK(!(*play)->SetPlayState(play, SL_PLAYSTATE_PLAYING));
    for (int i = 0; i < 200 && !callbacks; ++i) SDL_Delay(10);
    CHECK(callbacks > 0);
    (*object)->Destroy(object);
    CHECK(callbacks == 2);
}

template<class Queue, class State, class Sample>
void test_queue(SLObjectItf object, const char* name, Sample left) {
    auto queue = interface<Queue>(object, name);
    auto play = interface<SLPlayItf>(object, "SL_IID_PLAY");
    auto volume = interface<SLVolumeItf>(object, "SL_IID_VOLUME");
    CHECK(!(*volume)->SetVolumeLevel(volume, -2000));
    SLmillibel level = 0;
    CHECK(!(*volume)->GetVolumeLevel(volume, &level) && level == -2000);

    // Split both buffers across SDL pulls, with a callback refill mid-pull.
    constexpr unsigned frames = 1300;
    Sample pcm[frames * 2];
    for (unsigned i = 0; i < frames; i++) {
        pcm[i * 2] = left;
        pcm[i * 2 + 1] = -2 * left;
    }
    struct Source { Queue queue; Sample* data; } source{queue, pcm};
    auto refill = [](Queue q, void* context) {
        auto& source = *static_cast<Source*>(context);
        CHECK(q == source.queue);
        if (callbacks == 0) CHECK(!(*q)->Enqueue(q, source.data, sizeof(pcm)));
        ++callbacks;
    };
    CHECK(!(*queue)->RegisterCallback(queue, refill, &source));
    CHECK((*queue)->Enqueue(queue, pcm, 1) == SL_RESULT_PARAMETER_INVALID);
    State state{};
    const auto playback = SDL_GetAudioStreamDevice(stream);
    for (bool guest_mute : {true, false}) {
        CHECK(!(*volume)->SetMute(volume, guest_mute));
        for (bool master_mute : {true, false}) {
            Mix mixed{0.025f * stain::audio::volume() / 100.f}; // 0.25 at -20 dB
            callbacks = 0;
            CHECK(stain::audio::toggle_mute() == master_mute);
            SLboolean mute{};
            CHECK(!(*volume)->GetMute(volume, &mute) && mute == guest_mute);
            CHECK(!(*volume)->GetVolumeLevel(volume, &level) && level == -2000);
            CHECK(!(*queue)->Enqueue(queue, pcm, sizeof(pcm)));
            CHECK((*queue)->Enqueue(queue, pcm, sizeof(pcm)) == SL_RESULT_BUFFER_INSUFFICIENT);
            CHECK(!(*queue)->GetState(queue, &state) && state.count == 1);
            CHECK(SDL_SetAudioPostmixCallback(playback, check_mix, &mixed));
            CHECK(!(*play)->SetPlayState(play, SL_PLAYSTATE_PLAYING));
            for (int i = 0; i < 200 && callbacks < 2; ++i) SDL_Delay(10);
            CHECK(callbacks == 2);
            CHECK(!(*play)->SetPlayState(play, SL_PLAYSTATE_PAUSED));
            CHECK(SDL_SetAudioPostmixCallback(playback, nullptr, nullptr));
            CHECK(mixed.frames == (guest_mute || master_mute ? 0 : 2 * frames));
        }
    }
    U position = 0;
    CHECK(!(*play)->GetPosition(play, &position) && position > 0);
    CHECK(!(*queue)->GetState(queue, &state) && state.count == 0);
    CHECK(!(*queue)->Enqueue(queue, pcm, sizeof(pcm)));
    CHECK(!(*queue)->Clear(queue));
    CHECK(!(*queue)->GetState(queue, &state) && state.count == 0);
    CHECK(!(*play)->SetPlayState(play, SL_PLAYSTATE_STOPPED));
    CHECK(!(*play)->GetPosition(play, &position) && position == 0);
}

void test_queue_tail(SLObjectItf object) {
    // Four stereo frames are shorter than the resampler's lookahead.
    constexpr int16_t pcm[]{8192, 8192, 8192, 8192, 8192, 8192, 8192, 8192};
    auto queue = interface<SLBufferQueueItf>(object, "SL_IID_BUFFERQUEUE");
    auto play = interface<SLPlayItf>(object, "SL_IID_PLAY");
    std::atomic<bool> heard{};
    auto observe = [](void* data, const SDL_AudioSpec*, float* samples, int bytes) {
        for (int i = 0; i < bytes / int(sizeof(float)); ++i)
            if (samples[i] > 0.1f) *static_cast<std::atomic<bool>*>(data) = true;
    };
    const auto playback = SDL_GetAudioStreamDevice(stream);
    CHECK(SDL_SetAudioPostmixCallback(playback, observe, &heard));
    CHECK(!(*queue)->Enqueue(queue, pcm, sizeof(pcm)));
    CHECK(!(*play)->SetPlayState(play, SL_PLAYSTATE_PLAYING));
    for (int i = 0; i < 200 && !heard; ++i) SDL_Delay(10);
    CHECK(!(*play)->SetPlayState(play, SL_PLAYSTATE_STOPPED));
    CHECK(SDL_SetAudioPostmixCallback(playback, nullptr, nullptr));
    CHECK(heard && SDL_GetAudioStreamQueued(stream) == 0);
}

void test_queue_start(SLObjectItf object) {
    // Keep the OpenSL player active but pull manually so we can detect
    // even a few missing frames at the start of a resampled clip.
    auto queue = interface<SLBufferQueueItf>(object, "SL_IID_BUFFERQUEUE");
    auto play = interface<SLPlayItf>(object, "SL_IID_PLAY");
    CHECK(!(*queue)->Clear(queue));
    CHECK(!(*play)->SetPlayState(play, SL_PLAYSTATE_PLAYING));
    CHECK(SDL_PauseAudioStreamDevice(stream));
    SDL_AudioSpec output{};
    CHECK(SDL_GetAudioStreamFormat(stream, nullptr, &output));
    CHECK(output.freq >= 44100 && output.channels == 2);
    constexpr int16_t pcm[80 * 2]{}; // 10 ms at 8 kHz
    uint8_t converted[256 * 2 * sizeof(float)];
    const int bytes = 256 * SDL_AUDIO_FRAMESIZE(output);
    for (int clip = 0; clip < 3; ++clip) {
        CHECK(!(*queue)->Enqueue(queue, pcm, sizeof(pcm)));
        CHECK(SDL_GetAudioStreamData(stream, converted, bytes) == bytes);
        // Restart once after a seek and once after a natural end.
        if (!clip) {
            CHECK(!(*queue)->Clear(queue));
            continue;
        }
        // The following pulls must play the entire tail exactly once.
        int left = output.freq / 100 * SDL_AUDIO_FRAMESIZE(output) - bytes;
        while (left > 0) {
            int got = SDL_GetAudioStreamData(stream, converted, bytes);
            CHECK(got > 0 && got <= left);
            left -= got;
        }
        CHECK(SDL_GetAudioStreamQueued(stream) == 0);
    }
    CHECK(!(*play)->SetPlayState(play, SL_PLAYSTATE_STOPPED));
}

// Compare an irregularly split stream with the same PCM submitted to SDL
// in one piece. Distinct samples catch repeats and dropped or reordered frames.
void test_queue_wrap(SLObjectItf object) {
    auto play = interface<SLPlayItf>(object, "SL_IID_PLAY");
    auto queue = interface<SLBufferQueueItf>(object, "SL_IID_BUFFERQUEUE");
    SDL_AudioSpec input{}, output{};
    CHECK(SDL_GetAudioStreamFormat(stream, &input, &output));
    CHECK(input.freq == output.freq && input.channels == 2 && output.channels == 2);
    auto* reference = SDL_CreateAudioStream(&input, &output);
    constexpr U blocks = 67, samples = 17 * 2;
    int16_t pcm[blocks * samples];
    for (U i = 0; i < blocks * samples; ++i) pcm[i] = int16_t(i + 1);
    CHECK(reference && SDL_PutAudioStreamData(reference, pcm, sizeof(pcm)));

    struct Source { const int16_t* pcm; U queued, done; } source{pcm, 0, 0};
    auto refill = [](SLBufferQueueItf q, void* data) {
        auto& s = *static_cast<Source*>(data);
        SLBufferQueueState state{};
        CHECK(!(*q)->GetState(q, &state));
        ++s.done;
        CHECK(state.playIndex == s.done && state.count == s.queued - s.done);
        if (s.queued < blocks) {
            CHECK(!(*q)->Enqueue(q, s.pcm + samples * s.queued, samples * sizeof(int16_t)));
            ++s.queued;
        }
    };
    CHECK(!(*queue)->RegisterCallback(queue, refill, &source));
    CHECK(!(*play)->SetPlayState(play, SL_PLAYSTATE_PLAYING));
    CHECK(SDL_PauseAudioStreamDevice(stream));
    for (; source.queued < 3; ++source.queued)
        CHECK(!(*queue)->Enqueue(queue, pcm + samples * source.queued, samples * sizeof(int16_t)));
    uint8_t actual[97 * 2 * sizeof(float)], expected[sizeof(actual)];
    const int bytes = 97 * SDL_AUDIO_FRAMESIZE(output);
    for (;;) {
        const int n = SDL_GetAudioStreamData(reference, expected, bytes);
        CHECK(n >= 0 && SDL_GetAudioStreamData(stream, actual, bytes) == n);
        if (!n) break;
        CHECK(!std::memcmp(actual, expected, n));
    }
    U position{};
    CHECK(source.done == blocks && !(*play)->GetPosition(play, &position));
    CHECK(position == blocks * samples / 2 * 1000 / input.freq);
    CHECK(!(*play)->SetPlayState(play, SL_PLAYSTATE_STOPPED));
    SDL_DestroyAudioStream(reference);
}

void test_device(int block, int depth, int capacity_frames) {
    stain::audio::Device device;
    CHECK(!device.open(0, 2, 128, 2));
    CHECK(!device.open(48000, 0, 128, 2));
    CHECK(!device.open(48000, 2, -1, 2));
    CHECK(!device.open(48000, 2, 128, std::numeric_limits<int>::max()));
    CHECK(!device.open(48000, 2, 48000, 48000));
    CHECK(stain::audio::toggle_mute());
    std::thread opener([&] { CHECK(device.open(48000, 2, block, depth)); });
    opener.join();
    CHECK(!device.open(48000, 2, block, depth));

    constexpr unsigned frames = 2500;
    int16_t pcm[frames * 2];
    for (unsigned i = 0; i < frames; i++) {
        pcm[i * 2] = 8192 + i;
        pcm[i * 2 + 1] = -2 * pcm[i * 2];
    }
    CHECK(!device.write(nullptr, sizeof(pcm)));
    CHECK(!device.write(pcm, -1));
    CHECK(!device.write(pcm, 2));
    Mix mixed{0.25f * stain::audio::volume() / 100.f};
    mixed.step = mixed.left / 8192.f;
    auto playback = SDL_GetAudioStreamDevice(stream);
    CHECK(SDL_GetAudioDeviceGain(playback) == 0.f);
    CHECK(SDL_SetAudioPostmixCallback(playback, check_mix, &mixed));
    // Muting must still drain a full mixer queue. Unmute must affect even
    // the samples that were queued before the shortcut.
    CHECK(device.write(pcm, sizeof(pcm)));
    for (int i = 0; i < 200 && SDL_GetAudioStreamQueued(stream); ++i) SDL_Delay(10);
    CHECK(SDL_PauseAudioDevice(playback));
    CHECK(!SDL_GetAudioStreamQueued(stream) && !mixed.frames);
    CHECK(device.write(pcm, 128 * 4));
    CHECK(!stain::audio::toggle_mute());
    CHECK(SDL_ResumeAudioDevice(playback));
    CHECK(device.write(pcm + 128 * 2, sizeof(pcm) - 128 * 4));
    std::memset(pcm, 0, sizeof(pcm)); // The caller can reuse its buffer now.
    for (int i = 0; i < 200 && mixed.frames < frames; ++i) SDL_Delay(10);
    CHECK(SDL_SetAudioPostmixCallback(playback, nullptr, nullptr));
    CHECK(mixed.frames == frames);

    // A stalled device must throttle the mixer. Closing it wakes the writer.
    CHECK(SDL_PauseAudioDevice(playback));
    std::atomic<bool> done{};
    std::thread writer([&] {
        CHECK(!device.write(pcm, sizeof(pcm)));
        done = true;
    });
    for (int i = 0; i < 200 && !SDL_GetAudioStreamQueued(stream); ++i) SDL_Delay(1);
    CHECK(SDL_GetAudioStreamQueued(stream) == capacity_frames * 4 && !done);
    device.close();
    writer.join();
    CHECK(done && !device.write(pcm, sizeof(pcm)));
    device.close();
}

void test_stalled_pulls() {
    stain::audio::Device device;
    CHECK(device.open(48000, 2, 512, 2));
    CHECK(SDL_PauseAudioStreamDevice(stream));
    constexpr int16_t pcm[1024 * 2]{};
    CHECK(device.write(pcm, sizeof(pcm)));

    std::atomic<bool> done{};
    std::thread writer([&] {
        CHECK(!device.write(pcm, sizeof(pcm)));
        done = true;
    });
    // A sub-frame get can fire the callback without freeing any room.
    uint8_t byte{};
    for (int i = 0; i < 200 && !done; ++i) {
        CHECK(SDL_GetAudioStreamData(stream, &byte, 1) == 0);
        SDL_Delay(10);
    }
    CHECK(done);
    writer.join();
}

void test_pull_period() {
    stain::audio::PullPeriod period;
    constexpr int rate = 48000 * 4;
    // A 4096-frame PipeWire quantum can arrive as sixteen 256-frame pulls.
    for (int i = 1; i <= 16; ++i)
        CHECK(period.observe(256 * 4, rate, i * 1000) == i * 256 * 4);
    // Keep the complete burst for the next pull, then return to 256.
    CHECK(period.observe(256 * 4, rate, 85'000'000) == 4096 * 4);
    CHECK(period.observe(256 * 4, rate, 90'000'000) == 256 * 4);
    // PulseAudio can split requests unevenly. A short final chunk
    // must not erase the rest of a 1024-frame request.
    CHECK(period.observe(768 * 4, rate, 95'000'000) == 768 * 4);
    CHECK(period.observe(256 * 4, rate, 95'010'000) == 1024 * 4);
    CHECK(period.observe(768 * 4, rate, 116'000'000) == 1024 * 4);
    CHECK(period.observe(std::numeric_limits<int>::max(), rate, 116'010'000) == rate);

    // At 96 kHz a split 4096 + 4 frame request consumes 2048 + 2
    // input frames. Two more input frames cannot cover SDL's lookahead.
    stain::audio::PullPeriod split;
    CHECK(split.queue_target(2048 * 4, rate, 4, 0) == 4096 * 4);
    const int target = split.queue_target(2 * 4, rate, 4, 1000);
    const SDL_AudioSpec input{SDL_AUDIO_S16LE, 2, 48000};
    const SDL_AudioSpec output{SDL_AUDIO_S16LE, 2, 96000};
    auto* resampler = SDL_CreateAudioStream(&input, &output);
    constexpr int16_t pcm[4096 * 2]{};
    CHECK(resampler && target > 0 && target <= int(sizeof(pcm)));
    CHECK(SDL_PutAudioStreamData(resampler, pcm, target));
    CHECK(SDL_GetAudioStreamAvailable(resampler) >= 4100 * 4);
    SDL_DestroyAudioStream(resampler);
}

void test_period_change() {
    CHECK(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256", SDL_HINT_OVERRIDE));
    stain::audio::Device device;
    CHECK(device.open(48000, 2, 128, 2));
    CHECK(SDL_PauseAudioStreamDevice(stream));
    SDL_AudioSpec output{};
    CHECK(SDL_GetAudioStreamFormat(stream, nullptr, &output));
    CHECK(output.channels == 2 && output.freq == 48000);

    // Pull manually to simulate migration to a 1024-frame default device.
    // The initial 512-frame queue cannot supply even one such period.
    constexpr int16_t pcm[2048 * 2]{};
    uint8_t converted[1024 * 2 * sizeof(float)];
    const int bytes = 1024 * SDL_AUDIO_FRAMESIZE(output);
    CHECK(bytes > 0 && bytes <= int(sizeof(converted)));
    CHECK(SDL_GetAudioStreamData(stream, converted, bytes) == 0);
    CHECK(device.write(pcm, sizeof(pcm)));
    CHECK(SDL_GetAudioStreamData(stream, converted, bytes) == bytes);
    CHECK(SDL_GetAudioStreamData(stream, converted, bytes) == bytes);

    // A slow return to short periods can take over a second to drain
    // the old queue. Each real pull counts as progress until it fits.
    CHECK(device.write(pcm, sizeof(pcm)));
    CHECK(SDL_GetAudioStreamData(stream, converted, bytes / 4) == bytes / 4);
    std::thread drainer([&] {
        for (int i = 0; i < 6; ++i) {
            SDL_Delay(200);
            CHECK(SDL_GetAudioStreamData(stream, converted, bytes / 4) == bytes / 4);
        }
    });
    CHECK(device.write(pcm, 256 * 4));
    drainer.join();
    CHECK(SDL_GetAudioStreamQueued(stream) == 512 * 4);

    // Move below the opening device's 256-frame period. Only two
    // 128-frame blocks should now fit before the next pull.
    CHECK(SDL_ClearAudioStream(stream));
    CHECK(SDL_GetAudioStreamData(stream, converted, bytes / 8) == 0);
    std::thread writer([&] { CHECK(!device.write(pcm, sizeof(pcm))); });
    for (int i = 0; i < 200 && !SDL_GetAudioStreamQueued(stream); ++i) SDL_Delay(1);
    CHECK(SDL_GetAudioStreamQueued(stream) == 256 * 4);
    device.close();
    writer.join();
}

void test_resampling() {
    // At 8 kHz, two 16-frame output periods can hold less input than SDL's
    // resampler needs to produce even its first sample.
    CHECK(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "16", SDL_HINT_OVERRIDE));
    stain::audio::Device device;
    CHECK(device.open(8000, 1, 0, 0));
    constexpr int16_t pcm[64]{};
    std::atomic<bool> sent{};
    std::thread writer([&] { sent = device.write(pcm, sizeof(pcm)); });
    for (int i = 0; i < 200 && !sent; ++i) SDL_Delay(10);
    device.close();
    writer.join();
    CHECK(sent);
}
} // namespace

int main() {
    CHECK(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE));
    CHECK(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512", SDL_HINT_OVERRIDE));
    test_volume_config();
    CHECK(setenv("STAIN_VOLUME", "50", 1) == 0);
    CHECK(stain::audio::init() && stain::audio::volume() == 50);
    stain_audio_exports(check_export);
    CHECK(exports && !stain_audio("unknown"));
    auto create = reinterpret_cast<decltype(&slCreateEngine)>(stain_audio("slCreateEngine"));
    SLObjectItf obj{}, mix{}, player{};
    CHECK(create && !create(&obj, 0, nullptr, 0, nullptr, nullptr));
    CHECK(!(*obj)->Realize(obj, false));
    auto engine = interface<SLEngineItf>(obj, "SL_IID_ENGINE");
    CHECK(!(*engine)->CreateOutputMix(engine, &mix, 0, nullptr, nullptr));
    CHECK(!(*mix)->Realize(mix, false));

    SLDataLocator_OutputMix output{SL_DATALOCATOR_OUTPUTMIX, mix};
    SLDataSink sink{&output, nullptr};
    SLDataLocator_BufferQueue queue{SL_DATALOCATOR_BUFFERQUEUE, 1};
    SLDataFormat_PCM pcm{SL_DATAFORMAT_PCM, 2, SL_SAMPLINGRATE_48, 16, 16, 3, SL_BYTEORDER_LITTLEENDIAN};
    SLDataSource source{&queue, &pcm};
    SLboolean required[]{true, true, true};
    SLInterfaceID ids[]{SL_IID_RECORD, SL_IID_VOLUME, SL_IID_ANDROIDCONFIGURATION};
    auto new_player = [&] { return (*engine)->CreateAudioPlayer(engine, &player, &source, &sink,
                                                               3, ids, required); };
    CHECK(new_player() == SL_RESULT_FEATURE_UNSUPPORTED && !player);
    ids[0] = SL_IID_BUFFERQUEUE;
    CHECK(!new_player());
    auto config = interface<SLAndroidConfigurationItf>(player, "SL_IID_ANDROIDCONFIGURATION");
    U mode = SL_ANDROID_PERFORMANCE_LATENCY;
    CHECK(!(*config)->SetConfiguration(config, SL_ANDROID_KEY_PERFORMANCE_MODE, &mode, sizeof(mode)));
    CHECK(!(*player)->Realize(player, false));
    CHECK(!std::strcmp(SDL_GetCurrentAudioDriver(), "dummy"));
    test_queue<SLBufferQueueItf, SLBufferQueueState>(player, "SL_IID_BUFFERQUEUE", SLint16{8192});
    test_play_state(player);
    // The game's 512-frame, four-block Java stream can open and close
    // while OpenSL still owns a player on the same output device.
    const auto open_sl = SDL_GetAudioStreamDevice(stream);
    test_device(512, 4, 2048);
    CHECK(SDL_GetAudioDeviceGain(open_sl) == 0.5f);
    destroy_during_refill(player);

    queue.numBuffers = 3;
    CHECK(!new_player());
    CHECK(!(*player)->Realize(player, false));
    test_queue_wrap(player);
    (*player)->Destroy(player);

    queue.numBuffers = 1;
    pcm.samplesPerSec = SL_SAMPLINGRATE_8;
    CHECK(!new_player());
    CHECK(!(*player)->Realize(player, false));
    test_queue_tail(player);
    test_queue_start(player);
    (*player)->Destroy(player);

    SLDataLocator_AndroidSimpleBufferQueue simple{SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, 1};
    SLAndroidDataFormat_PCM_EX floating{SL_ANDROID_DATAFORMAT_PCM_EX, 2, SL_SAMPLINGRATE_48, 32, 32,
                                       3, SL_BYTEORDER_LITTLEENDIAN, SL_ANDROID_PCM_REPRESENTATION_FLOAT};
    source = {&simple, &floating};
    ids[0] = SL_IID_ANDROIDSIMPLEBUFFERQUEUE;
    CHECK(!new_player());
    CHECK(!(*player)->Realize(player, false));
    test_queue<SLAndroidSimpleBufferQueueItf, SLAndroidSimpleBufferQueueState>(
        player, "SL_IID_ANDROIDSIMPLEBUFFERQUEUE", 0.25f);
    (*player)->Destroy(player);
    (*mix)->Destroy(mix);
    (*obj)->Destroy(obj);
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    CHECK(unsetenv("STAIN_VOLUME") == 0);
    CHECK(stain::audio::init() && stain::audio::volume() == 100);
    test_device(128, 2, 1024); // Smaller mixer blocks still need two SDL periods.
    test_stalled_pulls();
    test_pull_period();
    test_period_change();
    test_resampling();
    SDL_Quit();
}
