#include "audio.h"

#include <SDL3/SDL.h>
#include <SLES/OpenSLES_Android.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d failed %s (%s)\n", __FILE__, __LINE__, #expr, SDL_GetError()); \
    std::abort(); \
} } while (false)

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

constexpr unsigned char empty[19200]{};
std::atomic<unsigned> callbacks;
template<class Queue> void refill(Queue queue, void* context) {
    CHECK(queue == *static_cast<Queue*>(context));
    if (callbacks == 0) CHECK((*queue)->Enqueue(queue, empty, sizeof(empty)) == SL_RESULT_SUCCESS);
    ++callbacks;
}

void destroy_during_refill(SLObjectItf object) {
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

template<class Queue, class State>
void test_queue(SLObjectItf object, const char* name) {
    auto queue = interface<Queue>(object, name);
    auto play = interface<SLPlayItf>(object, "SL_IID_PLAY");
    auto volume = interface<SLVolumeItf>(object, "SL_IID_VOLUME");
    CHECK(!(*volume)->SetMute(volume, SL_BOOLEAN_TRUE));
    CHECK(!(*volume)->SetVolumeLevel(volume, -2000));
    SLmillibel level = 0;
    CHECK(!(*volume)->GetVolumeLevel(volume, &level) && level == -2000);

    callbacks = 0;
    CHECK(!(*queue)->RegisterCallback(queue, refill<Queue>, &queue));
    CHECK((*queue)->Enqueue(queue, empty, 1) == SL_RESULT_PARAMETER_INVALID);
    CHECK(!(*queue)->Enqueue(queue, empty, sizeof(empty)));
    CHECK((*queue)->Enqueue(queue, empty, sizeof(empty)) == SL_RESULT_BUFFER_INSUFFICIENT);
    State state{};
    CHECK(!(*queue)->GetState(queue, &state) && state.count == 1);

    CHECK(!(*play)->SetPlayState(play, SL_PLAYSTATE_PLAYING));
    for (int i = 0; i < 200 && callbacks < 2; ++i) SDL_Delay(10);
    CHECK(callbacks == 2);
    CHECK(!(*play)->SetPlayState(play, SL_PLAYSTATE_PAUSED));
    U position = 0;
    CHECK(!(*play)->GetPosition(play, &position) && position > 0);
    CHECK(!(*queue)->GetState(queue, &state) && state.count == 0);
    CHECK(!(*queue)->Enqueue(queue, empty, sizeof(empty)));
    CHECK(!(*queue)->Clear(queue));
    CHECK(!(*queue)->GetState(queue, &state) && state.count == 0);
    CHECK(!(*play)->SetPlayState(play, SL_PLAYSTATE_STOPPED));
    CHECK(!(*play)->GetPosition(play, &position) && position == 0);
}
} // namespace

int main() {
    CHECK(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE));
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
    test_queue<SLBufferQueueItf, SLBufferQueueState>(player, "SL_IID_BUFFERQUEUE");
    destroy_during_refill(player);

    SLDataLocator_AndroidSimpleBufferQueue simple{SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, 1};
    SLAndroidDataFormat_PCM_EX floating{SL_ANDROID_DATAFORMAT_PCM_EX, 2, SL_SAMPLINGRATE_48, 32, 32,
                                       3, SL_BYTEORDER_LITTLEENDIAN, SL_ANDROID_PCM_REPRESENTATION_FLOAT};
    source = {&simple, &floating};
    ids[0] = SL_IID_ANDROIDSIMPLEBUFFERQUEUE;
    CHECK(!new_player());
    CHECK(!(*player)->Realize(player, false));
    test_queue<SLAndroidSimpleBufferQueueItf, SLAndroidSimpleBufferQueueState>(
        player, "SL_IID_ANDROIDSIMPLEBUFFERQUEUE");
    (*player)->Destroy(player);
    (*mix)->Destroy(mix);
    (*obj)->Destroy(obj);
    SDL_Quit();
}
