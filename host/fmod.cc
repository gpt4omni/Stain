#include "fmod.h"
#include "audio_device.h"
#include "java.h"

#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace {
using stain::audio::Device;
std::mutex devices_mutex;
bool configured = false;

// SDL can block while opening or draining a device. Keep the registry
// available to unrelated mixers and to close() throughout both operations.
struct Stream {
    std::shared_ptr<Device> active;
    Device* opening = nullptr; // Identity only. init() owns it until publication.
};
std::unordered_map<jobject, Stream> devices;

bool init(jobject obj, const jvalue* args) {
    std::shared_ptr<Device> device, previous;
    {
        std::lock_guard lock(devices_mutex);
        if (!configured) return false;
        device = std::make_shared<Device>();
        auto& stream = devices[obj];
        previous = std::move(stream.active);
        stream.opening = device.get();
    }
    if (previous) {
        previous->close();
        // Teardown can block. Skip the next backend open if a close,
        // shutdown or newer init cancelled this request in the meantime.
        std::lock_guard lock(devices_mutex);
        auto it = devices.find(obj);
        if (it == devices.end() || it->second.opening != device.get()) return false;
    }
    // AudioDevice.init takes channels first, then sample rate, frames
    // per mixer block and the requested number of blocks.
    const bool opened = device->open(args[1].i, args[0].i, args[2].i, args[3].i);

    // A close, shutdown or newer init may have cancelled this open. Only
    // publish its result if the same operation still owns the slot.
    std::lock_guard lock(devices_mutex);
    auto it = devices.find(obj);
    if (it == devices.end() || it->second.opening != device.get()) return false;
    if (opened) it->second = {std::move(device)};
    else devices.erase(it);
    return opened;
}

void close(jobject obj) {
    std::shared_ptr<Device> device;
    {
        std::lock_guard lock(devices_mutex);
        auto entry = devices.extract(obj);
        if (entry) device = std::move(entry.mapped().active);
    }
    if (device) device->close();
}

void write(JNIEnv* env, jobject obj, jbyteArray array, jint size) {
    if (!array || size <= 0) return;
    // Resolve the mixer before entering the VM. Closed streams can skip
    // the lookup, and a replacement cannot inherit this block mid-call.
    std::shared_ptr<Device> device;
    {
        std::lock_guard lock(devices_mutex);
        auto it = devices.find(obj);
        if (it == devices.end() || !it->second.active) return;
        device = it->second.active;
    }
    if (size > env->GetArrayLength(array)) return;
    // Neither the device map nor the VM registry may be locked while
    // waiting for the audio thread to consume the previous block.
    if (auto* bytes = env->GetByteArrayElements(array, nullptr)) {
        device->write(bytes, size);
        env->ReleaseByteArrayElements(array, bytes, JNI_ABORT);
    }
}
} // namespace

void stain_fmod_configure(bool ready) {
    decltype(devices) previous;
    {
        std::lock_guard lock(devices_mutex);
        configured = ready;
        if (!ready) previous.swap(devices);
    }
    for (auto& [_, stream] : previous)
        if (stream.active) stream.active->close();
}

bool stain_fmod_call(JNIEnv* env, jobject obj, std::string_view type, std::string_view name,
                     std::string_view sig, const jvalue* args, jvalue& result) {
    if (type == "org/fmod/FMOD") {
        if (name == "init" && sig == "(Landroid/content/Context;)V") {
            stain_fmod_configure(args && args[0].l);
        } else if (name == "close" && sig == "()V") {
            stain_fmod_configure(false);
        } else if (name == "checkInit" && sig == "()Z") {
            std::lock_guard lock(devices_mutex);
            result.z = configured;
        } else if ((name == "supportsAAudio" || name == "supportsLowLatency") && sig == "()Z") {
            // Select Java PCM output. The Android AAudio and fast mixer
            // backends are unavailable on this host.
            result.z = JNI_FALSE;
        } else if (name == "getOutputSampleRate" && sig == "()I") {
            // Preferred virtual mixer format. SDL adapts to the hardware.
            result.i = 48000;
        } else if (name == "getOutputBlockSize" && sig == "()I") {
            result.i = 256;
        } else if (name == "getAssetManager" && sig == "()Landroid/content/res/AssetManager;") {
            std::lock_guard lock(devices_mutex);
            result.l = configured ? stain_java_assets() : nullptr;
        } else return false;
        return true;
    }
    if (type != "org/fmod/AudioDevice" || !obj) return false;
    if (name == "init" && sig == "(IIII)Z" && args) {
        result.z = init(obj, args);
    } else if (name == "write" && sig == "([BI)V" && args) {
        write(env, obj, static_cast<jbyteArray>(args[0].l), args[1].i);
    } else if (name == "close" && sig == "()V") {
        close(obj);
    } else return false;
    return true;
}
