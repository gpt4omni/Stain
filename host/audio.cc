#include "audio.h"
#include "audio_device.h"

#include <SDL3/SDL.h>
#include <SLES/OpenSLES_Android.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <type_traits>

// Published OpenSL ES UUIDs, including symbols clients can query even when
// this playback-only implementation cannot provide the associated interface.
#define SL_ID(name, low, mid, hi, seq) \
    static constexpr SLInterfaceID_ uuid_##name{low, mid, hi, seq, {0, 2, 0xa5, 0xd5, 0xc5, 0x1b}}; \
    const SLInterfaceID SL_IID_##name = &uuid_##name
SL_ID(OBJECT,                   0x79216360, 0xddd7, 0x11db, 0xac16);
SL_ID(ENGINE,                   0x8d97c260, 0xddd4, 0x11db, 0x958f);
SL_ID(PLAY,                     0xef0bd9c0, 0xddd7, 0x11db, 0xbf49);
SL_ID(RECORD,                   0xc5657aa0, 0xdddb, 0x11db, 0x82f7);
SL_ID(BUFFERQUEUE,              0x2bc99cc0, 0xddd4, 0x11db, 0x8d99);
SL_ID(ANDROIDSIMPLEBUFFERQUEUE, 0x198e4940, 0xc5d7, 0x11df, 0xa2a6);
SL_ID(ANDROIDCONFIGURATION,     0x89f6a7e0, 0xbeac, 0x11df, 0x8b5c);
SL_ID(VOLUME,                   0x09e8ede0, 0xddde, 0x11db, 0xb4f6);
SL_ID(OUTPUTMIX,                0x97750f60, 0xddd7, 0x11db, 0x92b1);
#undef SL_ID

namespace {
using U = SLuint32;
constexpr auto ok = SL_RESULT_SUCCESS;
constexpr auto invalid = SL_RESULT_PARAMETER_INVALID;
constexpr auto unsupported = SL_RESULT_FEATURE_UNSUPPORTED;
constexpr auto wrong_state = SL_RESULT_PRECONDITIONS_VIOLATED;
constexpr auto resource = SL_RESULT_RESOURCE_ERROR;

template<class... Args> SLresult unavailable(Args...) { return unsupported; }

template<class T> SLresult put(T* out, T value) {
    if (!out) return invalid;
    *out = value;
    return ok;
}

struct Object;

// An SL interface handle points at a vtable pointer. Store the owning object
// immediately after it so that all of a player's handles share the same state.
template<class Table> struct Interface {
    const Table* methods;
    Object* owner;
};
template<class Table> Object& get(const Table* const* handle) {
    return *reinterpret_cast<const Interface<Table>*>(handle)->owner;
}

extern const SLObjectItf_ object_methods;
extern const SLEngineItf_ engine_methods;
extern const SLPlayItf_ play_methods;
extern const SLBufferQueueItf_ queue_methods;
extern const SLAndroidSimpleBufferQueueItf_ simple_methods;
extern const SLVolumeItf_ volume_methods;
extern const SLAndroidConfigurationItf_ config_methods;

struct Buffer {
    const uint8_t* bytes;
    U frames;
};

struct Object {
    explicit Object(U kind) : kind(kind) {}
    const U kind;
    bool realized = false;
    bool prime = true;
    Interface<SLObjectItf_> object{&object_methods, this};
    Interface<SLEngineItf_> engine{&engine_methods, this};
    Interface<SLPlayItf_> play{&play_methods, this};
    Interface<SLBufferQueueItf_> queue{&queue_methods, this};
    Interface<SLAndroidSimpleBufferQueueItf_> simple{&simple_methods, this};
    Interface<SLVolumeItf_> volume{&volume_methods, this};
    Interface<SLAndroidConfigurationItf_> config{&config_methods, this};

    SDL_AudioSpec spec{};
    SDL_AudioStream* stream = nullptr;
    U frame_bytes = 0;
    U state = SL_PLAYSTATE_STOPPED;
    U state_version = 0;
    U stream_type = SL_ANDROID_STREAM_MEDIA;
    U performance = SL_ANDROID_PERFORMANCE_NONE;
    SLmillibel level = 0;
    SLboolean mute = SL_BOOLEAN_FALSE;
    uint64_t frames = 0;
    std::unique_ptr<Buffer[]> ring;
    U capacity = 0, head = 0, count = 0, completed = 0;
    slBufferQueueCallback callback = nullptr;
    slAndroidSimpleBufferQueueCallback simple_callback = nullptr;
    void* context = nullptr;
};

// SDL holds the stream lock throughout pull. A synchronous refill on
// that thread can use the same player's queue without reentering SDL's
// recursive lock. Other players and other threads must still lock.
struct Refill {
    static inline thread_local Object* active = nullptr;
    Object* previous = active;
    explicit Refill(Object& o) { active = &o; }
    ~Refill() { active = previous; }
};

struct Lock {
    SDL_AudioStream* stream;
    explicit Lock(Object& o) : stream(Refill::active == &o ? nullptr : o.stream) {
        if (stream) SDL_LockAudioStream(stream);
    }
    ~Lock() { if (stream) SDL_UnlockAudioStream(stream); }
};

void pull(void* userdata, SDL_AudioStream* stream, int needed, int) {
    auto& o = *static_cast<Object*>(userdata);
    if (o.state != SL_PLAYSTATE_PLAYING || !o.count || needed <= 0) return;
    // Enqueue already requires whole frames. Round the SDL request once
    // even when it spans many buffers and immediate callback refills.
    U remaining = U(needed) / o.frame_bytes;
    // SDL's request excludes the input it holds back for resampling.
    // Supply that lookahead once per clip to avoid a short first pull.
    if (o.prime) {
        SDL_AudioSpec output{};
        if (SDL_GetAudioStreamFormat(stream, nullptr, &output) && output.freq != o.spec.freq)
            remaining += stain::audio::resampler_frames;
        o.prime = false;
    }
    do {
        Buffer& b = o.ring[o.head];
        const U frames = std::min(b.frames, remaining);
        const U bytes = frames * o.frame_bytes;
        if (!frames || !SDL_PutAudioStreamData(stream, b.bytes, int(bytes))) return;
        remaining -= frames;
        o.frames += frames;
        b.bytes += bytes;
        b.frames -= frames;
        if (b.frames) continue;
        if (++o.head == o.capacity) o.head = 0;
        --o.count;
        ++o.completed;
        if (o.callback || o.simple_callback) {
            Refill refill(o);
            if (o.callback) o.callback(&o.queue.methods, o.context);
            else o.simple_callback(&o.simple.methods, o.context);
        }
        // SDL holds back the last input frames for resampling. Release
        // them only if the callback didn't refill the queue.
        if (!o.count) {
            SDL_FlushAudioStream(stream);
            o.prime = true;
        }
    } while (o.state == SL_PLAYSTATE_PLAYING && o.count && remaining);
}

template<class Handle> SLresult enqueue(Handle self, const void* data, U size) {
    Object& o = get(self);
    if (!data || !size || size % o.frame_bytes) return invalid;
    const U frames = size / o.frame_bytes;
    Lock lock(o);
    if (o.count == o.capacity) return SL_RESULT_BUFFER_INSUFFICIENT;
    U tail = o.head + o.count;
    if (tail >= o.capacity) tail -= o.capacity;
    o.ring[tail] = {static_cast<const uint8_t*>(data), frames};
    ++o.count;
    return ok;
}

template<class Handle> SLresult clear(Handle self) {
    Object& o = get(self);
    Lock lock(o);
    o.head = o.count = o.completed = 0;
    o.frames = 0;
    o.prime = true;
    return SDL_ClearAudioStream(o.stream) ? ok : resource;
}

template<class Handle, class State> SLresult queue_state(Handle self, State* out) {
    Object& o = get(self);
    Lock lock(o);
    return put(out, State{o.count, o.completed});
}

template<class Handle, class Callback>
SLresult register_callback(Handle self, Callback callback, void* context) {
    Object& o = get(self);
    Lock lock(o);
    if (o.state != SL_PLAYSTATE_STOPPED) return wrong_state;
    o.callback = nullptr;
    o.simple_callback = nullptr;
    if constexpr (std::is_same_v<Callback, slBufferQueueCallback>) o.callback = callback;
    else o.simple_callback = callback;
    o.context = context;
    return ok;
}

const SLBufferQueueItf_ queue_methods{enqueue, clear, queue_state, register_callback};
const SLAndroidSimpleBufferQueueItf_ simple_methods{enqueue, clear, queue_state, register_callback};

SLresult set_state(SLPlayItf self, U state) {
    if (state < SL_PLAYSTATE_STOPPED || state > SL_PLAYSTATE_PLAYING) return invalid;
    Object& o = get(self);
    // SDL takes the device lock before the stream lock during playback.
    // Drop the stream lock around device calls and retry if another setter
    // completed in between so that the two states can't get out of sync.
    auto apply = state == SL_PLAYSTATE_PLAYING ? SDL_ResumeAudioStreamDevice
                                                : SDL_PauseAudioStreamDevice;
    for (;;) {
        U version;
        {
            Lock lock(o);
            version = o.state_version;
        }
        if (!apply(o.stream)) return resource;
        Lock lock(o);
        if (version != o.state_version) continue;
        ++o.state_version;
        o.state = state;
        if (state == SL_PLAYSTATE_STOPPED) o.frames = 0;
        return ok;
    }
}

template<auto Field, class Handle, class T> SLresult read_value(Handle self, T* out) {
    Object& o = get(self);
    Lock lock(o);
    return put(out, o.*Field);
}

const SLPlayItf_ play_methods{
    set_state, read_value<&Object::state>,
    [](SLPlayItf, U* out) { return put(out, SL_TIME_UNKNOWN); },
    [](SLPlayItf self, U* out) {
        Object& o = get(self);
        Lock lock(o);
        return put(out, U(o.frames * 1000 / o.spec.freq));
    },
    unavailable, unavailable, unavailable, unavailable,
    unavailable, unavailable, unavailable, unavailable
};

SLresult set_gain(Object& o, SLmillibel level, SLboolean mute) {
    const float gain = mute || level == SL_MILLIBEL_MIN ? 0.f : std::pow(10.f, level / 2000.f);
    if (!SDL_SetAudioStreamGain(o.stream, gain)) return resource;
    o.level = level;
    o.mute = mute;
    return ok;
}

const SLVolumeItf_ volume_methods{
    [](SLVolumeItf self, SLmillibel level) {
        Object& o = get(self);
        Lock lock(o);
        return level > 0 ? invalid : set_gain(o, level, o.mute);
    },
    read_value<&Object::level>,
    [](SLVolumeItf, SLmillibel* out) { return put(out, SLmillibel{0}); },
    [](SLVolumeItf self, SLboolean mute) {
        Object& o = get(self);
        Lock lock(o);
        return set_gain(o, o.level, mute != 0);
    },
    read_value<&Object::mute>, unavailable, unavailable, unavailable, unavailable
};

const SLAndroidConfigurationItf_ config_methods{
    [](SLAndroidConfigurationItf self, const SLchar* key, const void* data, U size) {
        if (!key || !data || size != sizeof(U)) return invalid;
        Object& o = get(self);
        if (o.realized) return wrong_state;
        U value;
        std::memcpy(&value, data, sizeof(value));
        if (!std::strcmp(reinterpret_cast<const char*>(key), "androidPlaybackStreamType")) {
            if (value > SL_ANDROID_STREAM_NOTIFICATION) return invalid;
            o.stream_type = value;
        } else if (!std::strcmp(reinterpret_cast<const char*>(key), "androidPerformanceMode")) {
            if (value > SL_ANDROID_PERFORMANCE_POWER_SAVING) return invalid;
            o.performance = value;
        } else return unsupported;
        return ok;
    },
    [](SLAndroidConfigurationItf self, const SLchar* key, U* size, void* data) {
        if (!key || !size) return invalid;
        Object& o = get(self);
        U value;
        if (!std::strcmp(reinterpret_cast<const char*>(key), "androidPlaybackStreamType"))
            value = o.stream_type;
        else if (!std::strcmp(reinterpret_cast<const char*>(key), "androidPerformanceMode"))
            value = o.performance;
        else return unsupported;
        const bool short_buffer = data && *size < sizeof(value);
        *size = sizeof(value);
        if (short_buffer) return SL_RESULT_BUFFER_INSUFFICIENT;
        if (data) std::memcpy(data, &value, sizeof(value));
        return ok;
    },
    unavailable, unavailable
};

std::span<const SLInterfaceID> supported(U kind) {
    static const SLInterfaceID engine[]{SL_IID_OBJECT, SL_IID_ENGINE};
    static const SLInterfaceID mix[]{SL_IID_OBJECT};
    static const SLInterfaceID player[]{
        SL_IID_OBJECT, SL_IID_PLAY, SL_IID_BUFFERQUEUE, SL_IID_ANDROIDSIMPLEBUFFERQUEUE,
        SL_IID_VOLUME, SL_IID_ANDROIDCONFIGURATION
    };
    switch (kind) {
        case SL_OBJECTID_ENGINE: return engine;
        case SL_OBJECTID_OUTPUTMIX: return mix;
        case SL_OBJECTID_AUDIOPLAYER: return player;
        default: return {};
    }
}

SLInterfaceID lookup(U kind, SLInterfaceID id) {
    for (auto known : supported(kind))
        if (known == id || !std::memcmp(id, known, sizeof(*id))) return known;
    return nullptr;
}

SLresult realize(SLObjectItf self, SLboolean async) {
    Object& o = get(self);
    if (async) return unsupported;
    if (o.realized) return wrong_state;
    if (o.kind == SL_OBJECTID_AUDIOPLAYER) {
        o.stream = stain::audio::open_stream(o.spec, pull, &o);
        if (!o.stream) return resource;
        // SDL chooses the host device latency. No Android performance guarantee.
        o.performance = SL_ANDROID_PERFORMANCE_NONE;
    }
    o.realized = true;
    return ok;
}

SLresult get_interface(SLObjectItf self, SLInterfaceID id, void* out) {
    if (!id || !out) return invalid;
    Object& o = get(self);
    id = lookup(o.kind, id);
    if (!id) return unsupported;
    if (!o.realized && id != SL_IID_ANDROIDCONFIGURATION && id != SL_IID_OBJECT)
        return wrong_state;
    void* handle = &o.object.methods;
    if (id == SL_IID_ENGINE) handle = &o.engine.methods;
    if (id == SL_IID_PLAY) handle = &o.play.methods;
    if (id == SL_IID_BUFFERQUEUE) handle = &o.queue.methods;
    if (id == SL_IID_ANDROIDSIMPLEBUFFERQUEUE) handle = &o.simple.methods;
    if (id == SL_IID_VOLUME) handle = &o.volume.methods;
    if (id == SL_IID_ANDROIDCONFIGURATION) handle = &o.config.methods;
    std::memcpy(out, &handle, sizeof(handle));
    return ok;
}

void destroy(SLObjectItf self) {
    Object& o = get(self);
    if (o.stream) stain::audio::close_stream(o.stream);
    delete &o;
}

const SLObjectItf_ object_methods{
    realize, unavailable,
    [](SLObjectItf self, U* state) {
        return put(state, get(self).realized ? SL_OBJECT_STATE_REALIZED : SL_OBJECT_STATE_UNREALIZED);
    },
    get_interface, unavailable, [](SLObjectItf) {},
    destroy,
    unavailable, unavailable, unavailable
};

SLresult create(U kind, SLObjectItf* out, U count, const SLInterfaceID* ids,
                const SLboolean* required) {
    if (!out || (count && (!ids || !required))) return invalid;
    *out = nullptr;
    for (U i = 0; i < count; ++i) {
        if (!ids[i]) return invalid;
        if (required[i] && !lookup(kind, ids[i])) return unsupported;
    }
    auto* o = new (std::nothrow) Object(kind);
    if (!o) return SL_RESULT_MEMORY_FAILURE;
    *out = &o->object.methods;
    return ok;
}

SLresult create_player(SLEngineItf, SLObjectItf* out, SLDataSource* src, SLDataSink* sink,
                       U count, const SLInterfaceID* ids, const SLboolean* required) {
    if (!out || !src || !src->pLocator || !src->pFormat || !sink || !sink->pLocator) return invalid;
    *out = nullptr;
    const U locator = *static_cast<const U*>(src->pLocator);
    if ((locator != SL_DATALOCATOR_BUFFERQUEUE && locator != SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE)
        || *static_cast<const U*>(sink->pLocator) != SL_DATALOCATOR_OUTPUTMIX) return unsupported;
    auto mix = static_cast<SLDataLocator_OutputMix*>(sink->pLocator)->outputMix;
    if (!mix || get(mix).kind != SL_OBJECTID_OUTPUTMIX || !get(mix).realized) return invalid;
    SLDataLocator_BufferQueue queue;
    std::memcpy(&queue, src->pLocator, sizeof(queue));
    if (!queue.numBuffers || queue.numBuffers > 255) return invalid;

    const U type = *static_cast<const U*>(src->pFormat);
    if (type != SL_DATAFORMAT_PCM && type != SL_ANDROID_DATAFORMAT_PCM_EX) return unsupported;
    SLDataFormat_PCM pcm;
    std::memcpy(&pcm, src->pFormat, sizeof(pcm));
    if (pcm.numChannels < 1 || pcm.numChannels > 8 || pcm.samplesPerSec < 8000000
        || pcm.samplesPerSec > 192000000 || pcm.samplesPerSec % 1000
        || pcm.containerSize != pcm.bitsPerSample || pcm.endianness != SL_BYTEORDER_LITTLEENDIAN)
        return SL_RESULT_CONTENT_UNSUPPORTED;

    U representation = pcm.bitsPerSample == 8 ? SL_ANDROID_PCM_REPRESENTATION_UNSIGNED_INT
                                               : SL_ANDROID_PCM_REPRESENTATION_SIGNED_INT;
    if (type == SL_ANDROID_DATAFORMAT_PCM_EX)
        representation = static_cast<SLAndroidDataFormat_PCM_EX*>(src->pFormat)->representation;
    SDL_AudioFormat format;
    if (pcm.bitsPerSample == 32 && representation == SL_ANDROID_PCM_REPRESENTATION_FLOAT)
        format = SDL_AUDIO_F32LE;
    else if (pcm.bitsPerSample == 32 && representation == SL_ANDROID_PCM_REPRESENTATION_SIGNED_INT)
        format = SDL_AUDIO_S32LE;
    else if (pcm.bitsPerSample == 16 && representation == SL_ANDROID_PCM_REPRESENTATION_SIGNED_INT)
        format = SDL_AUDIO_S16LE;
    else if (pcm.bitsPerSample == 8 && representation == SL_ANDROID_PCM_REPRESENTATION_UNSIGNED_INT)
        format = SDL_AUDIO_U8;
    else return SL_RESULT_CONTENT_UNSUPPORTED;

    std::unique_ptr<Buffer[]> ring(new (std::nothrow) Buffer[queue.numBuffers]);
    if (!ring) return SL_RESULT_MEMORY_FAILURE;
    auto result = create(SL_OBJECTID_AUDIOPLAYER, out, count, ids, required);
    if (result != ok) return result;
    Object& o = get(*out);
    o.spec = {format, int(pcm.numChannels), int(pcm.samplesPerSec / 1000)};
    o.frame_bytes = pcm.numChannels * pcm.containerSize / 8;
    o.capacity = queue.numBuffers;
    o.ring = std::move(ring);
    return ok;
}

SLresult num_interfaces(SLEngineItf, U kind, U* out) {
    auto ids = supported(kind);
    return ids.empty() ? unsupported : put(out, U(ids.size()));
}
SLresult query_interface(SLEngineItf, U kind, U index, SLInterfaceID* out) {
    auto ids = supported(kind);
    return index < ids.size() ? put(out, ids[index]) : invalid;
}

const SLEngineItf_ engine_methods{
    unavailable, unavailable, create_player, unavailable, unavailable, unavailable, unavailable,
    [](SLEngineItf, SLObjectItf* out, U n, const SLInterfaceID* ids, const SLboolean* required) {
        return create(SL_OBJECTID_OUTPUTMIX, out, n, ids, required);
    },
    unavailable, unavailable, num_interfaces, query_interface,
    [](SLEngineItf, U* out) { return put(out, 0u); },
    unavailable,
    [](SLEngineItf, const SLchar*, SLboolean* out) { return put(out, SL_BOOLEAN_FALSE); }
};
} // namespace

SLresult slCreateEngine(SLObjectItf* out, SLuint32 noptions, const SLEngineOption* options,
                        SLuint32 count, const SLInterfaceID* ids, const SLboolean* required) {
    if (noptions && !options) return invalid;
    return create(SL_OBJECTID_ENGINE, out, count, ids, required);
}

SLresult slQueryNumSupportedEngineInterfaces(SLuint32* out) {
    return num_interfaces(nullptr, SL_OBJECTID_ENGINE, out);
}

SLresult slQuerySupportedEngineInterfaces(SLuint32 index, SLInterfaceID* out) {
    return query_interface(nullptr, SL_OBJECTID_ENGINE, index, out);
}

namespace {
struct Symbol {
    const char* name;
    void* address;
};

#define SL_SYMBOL(sym) {#sym, const_cast<void*>(reinterpret_cast<const void*>(&sym))}
const Symbol symbols[]{
    SL_SYMBOL(slCreateEngine),
    SL_SYMBOL(slQueryNumSupportedEngineInterfaces),
    SL_SYMBOL(slQuerySupportedEngineInterfaces),
    SL_SYMBOL(SL_IID_OBJECT),
    SL_SYMBOL(SL_IID_ENGINE),
    SL_SYMBOL(SL_IID_PLAY),
    SL_SYMBOL(SL_IID_RECORD),
    SL_SYMBOL(SL_IID_BUFFERQUEUE),
    SL_SYMBOL(SL_IID_ANDROIDSIMPLEBUFFERQUEUE),
    SL_SYMBOL(SL_IID_ANDROIDCONFIGURATION),
    SL_SYMBOL(SL_IID_VOLUME),
    SL_SYMBOL(SL_IID_OUTPUTMIX),
};
#undef SL_SYMBOL
} // namespace

void* stain_audio(const char* name) {
    if (!name) return nullptr;
    for (const auto& symbol : symbols)
        if (!std::strcmp(name, symbol.name)) return symbol.address;
    return nullptr;
}

void stain_audio_exports(void (*provide)(const char*, const char*, void*)) {
    for (const auto& symbol : symbols)
        provide("libOpenSLES.so", symbol.name, symbol.address);
}
