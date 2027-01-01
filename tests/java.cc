// Exercise the Java adapter through the JNI method and field tables.
#include "activity.h"
#include "audio_device.h"
#include "connectivity.h"
#include "ime.h"
#include "input.h"
#include "java.h"
#include "jni_vm.h"
#include "looper.h"

#include <SDL3/SDL.h>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <latch>
#include <limits>
#include <string>
#include <thread>

static int test_percent = 100;
int stain_render_percent() { return test_percent; }
static unsigned notifications;
static stain::Link fixture;
stain::Link stain::default_link() { return fixture; }
void stain_activity_bootstrap() { notifications |= 1; }
void stain_activity_flags_loaded() { notifications |= 8; }
void stain_activity_flags_failed() { notifications |= 2; }
void stain_activity_engine_ready() { notifications |= 4; }
bool stain_input_call(jobject, const char*, const char*, const jvalue*, jvalue&) { return false; }

// Inspect bytes synchronously at the SDL boundary. No real output device
// is used, and scheduling of the dummy sink cannot affect this assertion.
static constexpr jbyte pcm[]{1, -2, 3, -4, 5, -6, 7, -8};
static unsigned writes;
extern "C" decltype(SDL_PutAudioStreamData) __real_SDL_PutAudioStreamData;
extern "C" bool __wrap_SDL_PutAudioStreamData(SDL_AudioStream* stream, const void* data, int size) {
    assert(size == sizeof(pcm) && !std::memcmp(data, pcm, sizeof(pcm)));
    ++writes;
    return __real_SDL_PutAudioStreamData(stream, data, size);
}

static std::atomic<unsigned> open_attempts;
static std::atomic<bool> hold_open, hold_destroy;
static std::latch opening(1), release_open(1), destroying(1), release_destroy(1);
extern "C" decltype(SDL_OpenAudioDeviceStream) __real_SDL_OpenAudioDeviceStream;
extern "C" SDL_AudioStream* __wrap_SDL_OpenAudioDeviceStream(
    SDL_AudioDeviceID device, const SDL_AudioSpec* spec, SDL_AudioStreamCallback callback, void* data) {
    ++open_attempts;
    if (hold_open.exchange(false)) {
        opening.count_down();
        release_open.wait();
    }
    return __real_SDL_OpenAudioDeviceStream(device, spec, callback, data);
}

extern "C" decltype(SDL_DestroyAudioStream) __real_SDL_DestroyAudioStream;
extern "C" void __wrap_SDL_DestroyAudioStream(SDL_AudioStream* stream) {
    if (hold_destroy.exchange(false)) {
        destroying.count_down();
        release_destroy.wait();
    }
    __real_SDL_DestroyAudioStream(stream);
}

namespace {
JNIEnv* env;
jmethodID method(jobject obj, const char* name, const char* sig) {
    return env->GetMethodID(env->GetObjectClass(obj), name, sig);
}
jobject call(jobject obj, const char* name, const char* sig) {
    return env->CallObjectMethod(obj, method(obj, name, sig));
}
jint number(jobject obj, const char* name) {
    auto id = env->GetFieldID(env->GetObjectClass(obj), name, "I");
    return env->GetIntField(obj, id);
}
std::string text(jobject obj) {
    auto s = static_cast<jstring>(obj);
    auto p = env->GetStringUTFChars(s, nullptr);
    assert(p);
    std::string copy(p);
    env->ReleaseStringUTFChars(s, p);
    return copy;
}

void check_context(jobject activity, const std::string& data, const std::string& package) {
    auto files = data + "/files";
    auto assets = call(activity, "getAssets", "()Landroid/content/res/AssetManager;");
    assert(assets == stain_java_assets());
    auto file = call(activity, "getFilesDir", "()Ljava/io/File;");
    assert(text(call(file, "getAbsolutePath", "()Ljava/lang/String;")) == files);
    assert(std::filesystem::is_directory(files));
    auto subdir = method(activity, "getExternalFilesDir", "(Ljava/lang/String;)Ljava/io/File;");
    assert(!env->CallObjectMethod(activity, subdir, env->NewStringUTF("../invalid")));
    auto app = call(activity, "getApplicationContext", "()Landroid/content/Context;");
    assert(text(call(app, "getPackageName", "()Ljava/lang/String;")) == "com.roblox.client");
    auto manager = call(app, "getPackageManager", "()Landroid/content/pm/PackageManager;");
    auto info = method(manager, "getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;");
    auto own = env->CallObjectMethod(manager, info, env->NewStringUTF("com.roblox.client"), 0);
    assert(own && number(own, "versionCode") == 42);
    assert(!env->CallObjectMethod(manager, info, env->NewStringUTF("test.another"), 0));
    auto property = [](jobject obj, const char* name) {
        auto id = env->GetFieldID(env->GetObjectClass(obj), name, "Ljava/lang/String;");
        return text(env->GetObjectField(obj, id));
    };
    auto app_info = call(app, "getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;");
    auto field = env->GetFieldID(env->GetObjectClass(own), "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
    assert(app_info && env->GetObjectField(own, field) == app_info);
    assert(property(own, "versionName") == "2.3.4");
    assert(property(app_info, "sourceDir") == package + "/base.apk");
    assert(property(app_info, "publicSourceDir") == text(call(app, "getPackageResourcePath", "()Ljava/lang/String;")));
    assert(property(app_info, "nativeLibraryDir") == package && property(app_info, "dataDir") == data);

    auto resources = call(activity, "getResources", "()Landroid/content/res/Resources;");
    assert(resources && call(resources, "getAssets", "()Landroid/content/res/AssetManager;") == assets);
    auto by_name = method(manager, "getResourcesForApplication", "(Ljava/lang/String;)Landroid/content/res/Resources;");
    auto by_info = method(manager, "getResourcesForApplication",
                          "(Landroid/content/pm/ApplicationInfo;)Landroid/content/res/Resources;");
    auto name = call(app, "getPackageName", "()Ljava/lang/String;");
    assert(env->CallObjectMethod(manager, by_name, name) == resources);
    assert(env->CallObjectMethod(manager, by_info, app_info) == resources);
    assert(!env->CallObjectMethod(manager, by_name, env->NewStringUTF("test.another")));
    auto exception = env->ExceptionOccurred();
    env->ExceptionClear();
    assert(exception && !std::strcmp(stain_class(exception), "android/content/pm/PackageManager$NameNotFoundException"));
}

void check_fmod(jobject activity) {
    assert(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE));
    assert(stain::audio::init() && !std::strcmp(SDL_GetCurrentAudioDriver(), "dummy"));
    auto fmod = env->FindClass("org/fmod/FMOD");
    auto flag = [&](const char* name) {
        return env->CallStaticBooleanMethod(fmod, env->GetStaticMethodID(fmod, name, "()Z"));
    };
    auto output = [&](const char* name) {
        return env->CallStaticIntMethod(fmod, env->GetStaticMethodID(fmod, name, "()I"));
    };
    assert(flag("checkInit") && !flag("supportsAAudio") && !flag("supportsLowLatency"));
    assert(output("getOutputSampleRate") == 48000 && output("getOutputBlockSize") == 256);
    auto assets = env->GetStaticMethodID(fmod, "getAssetManager", "()Landroid/content/res/AssetManager;");
    assert(env->CallStaticObjectMethod(fmod, assets) == stain_java_assets());
    auto cls = env->FindClass("org/fmod/AudioDevice");
    auto device = env->NewObject(cls, env->GetMethodID(cls, "<init>", "()V"));
    auto init = method(device, "init", "(IIII)Z");
    auto write = method(device, "write", "([BI)V");
    auto close_device = method(device, "close", "()V");
    assert(!env->CallBooleanMethod(device, init, 2, 0, 256, 2));
    assert(env->CallBooleanMethod(device, init, 2, 48000, 256, 2));
    auto data = env->NewByteArray(16);
    env->SetByteArrayRegion(data, 0, sizeof(pcm), pcm);
    for (int bad : {-1, 0, 3, 20}) env->CallVoidMethod(device, write, data, bad);
    env->CallVoidMethod(device, write, jbyteArray{}, 8);
    env->CallVoidMethod(device, method(device, "write", "([BII)V"), data, 8, 0);
    auto second = env->NewObject(cls, env->GetMethodID(cls, "<init>", "()V"));

    // Replace the active mixer during the VM lookup. An inactive mixer
    // must skip the lookup and an old block must not reach the new stream.
    struct Probe : JNIEnv { jobject device; jmethodID init; unsigned lookups = 0; };
    auto table = *env->functions;
    table.GetArrayLength = [](JNIEnv* caller, jarray array) {
        auto& probe = *static_cast<Probe*>(caller);
        ++probe.lookups;
        assert(env->CallBooleanMethod(probe.device, probe.init, 2, 48000, 256, 2));
        return env->GetArrayLength(array);
    };
    Probe probe{{&table}, device, init};
    probe.CallVoidMethod(second, write, data, 8);
    assert(!probe.lookups);
    probe.CallVoidMethod(device, write, data, 8);
    assert(probe.lookups == 1 && !writes);
    env->CallVoidMethod(device, write, data, 8);
    assert(writes == 1);
    env->CallVoidMethod(device, close_device);
    env->CallVoidMethod(device, close_device);
    env->CallVoidMethod(device, write, data, 8);
    assert(writes == 1);

    jvalue params[]{{.i = 2}, {.i = 44100}, {.i = 512}, {.i = 3}};
    assert(env->CallBooleanMethodA(device, init, params));
    assert(env->CallBooleanMethodA(second, init, params));
    jvalue block[]{{.l = data}, {.i = 8}};
    env->CallVoidMethodA(device, write, block);
    assert(writes == 2);

    // Hold an open while another mixer writes. Cancel it and install a
    // replacement before the first open returns.
    hold_open = true;
    std::thread opener([&] { assert(!stain_env()->CallBooleanMethodA(device, init, params)); });
    opening.wait();
    env->CallVoidMethodA(second, write, block);
    assert(writes == 3);
    env->CallVoidMethod(device, close_device);
    assert(env->CallBooleanMethodA(device, init, params));
    release_open.count_down();
    opener.join();
    env->CallVoidMethodA(device, write, block);
    assert(writes == 4);

    // Shutdown while replacing the old stream must cancel the next
    // backend open, even if destroying the old stream is still blocked.
    const auto before = open_attempts.load();
    hold_destroy = true;
    std::thread replacing([&] { assert(!stain_env()->CallBooleanMethodA(device, init, params)); });
    destroying.wait();
    env->CallStaticVoidMethod(fmod, env->GetStaticMethodID(fmod, "close", "()V"));
    assert(!flag("checkInit") && !env->CallStaticObjectMethod(fmod, assets));
    release_destroy.count_down();
    replacing.join();
    assert(open_attempts == before);
    env->CallVoidMethodA(device, write, block);
    env->CallVoidMethodA(second, write, block);
    assert(writes == 4 && !env->CallBooleanMethodA(device, init, params));
    env->CallStaticVoidMethod(fmod, env->GetStaticMethodID(fmod, "init", "(Landroid/content/Context;)V"), activity);
    assert(flag("checkInit"));
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

void check_file_paths(jobject activity, const std::filesystem::path& data,
                      const std::filesystem::path& package) {
    namespace fs = std::filesystem;
    auto cls = env->FindClass("java/io/File");
    auto ctor = env->GetMethodID(cls, "<init>", "(Ljava/lang/String;)V");
    auto file = [&](const fs::path& path) {
        return env->NewObject(cls, ctor, env->NewStringUTF(path.c_str()));
    };
    auto query = [](jobject obj, const char* name) {
        return env->CallBooleanMethod(obj, method(obj, name, "()Z")) == JNI_TRUE;
    };
    for (auto name : {"getDataDir", "getFilesDir", "getCacheDir", "getCodeCacheDir",
                      "getNoBackupFilesDir", "getObbDir", "getExternalCacheDir"}) {
        auto dir = call(activity, name, "()Ljava/io/File;");
        assert(dir && query(dir, "exists") && query(dir, "isDirectory"));
    }
    std::ofstream(data / "files/marker") << "fixture";
    assert(query(file("marker"), "isFile"));
    assert(text(call(file("marker"), "getCanonicalPath", "()Ljava/lang/String;")) ==
           fs::canonical(data / "files/marker").string());
    assert(query(file(package / "base.apk"), "isFile") && query(file(package), "isDirectory"));

    auto params = stain_object("com/roblox/engine/jni/model/PlatformParams");
    auto assets = text(call(params, "assetFolderPath", "()Ljava/lang/String;"));
    auto resources = package / "resources";
    assert(assets == (resources / "content/").string());
    fs::create_directories(resources / "content/nested");
    fs::create_directories(resources / "android");
    for (const auto& path : {resources, fs::path(assets), resources / "content/nested", resources / "content/../android"}) {
        auto dir = file(path);
        assert(query(dir, "exists") && query(dir, "isDirectory") && !query(dir, "isFile"));
        assert(text(call(dir, "getCanonicalPath", "()Ljava/lang/String;")) == fs::canonical(path).string());
    }
    fs::create_directory(package / "resources-other");
    fs::create_directory_symlink(package / "resources-other", resources / "outside");
    fs::create_directory_symlink(data, resources / "profile-link");
    fs::create_directory_symlink(package / "resources-other", data / "files/outside");
    std::ofstream(resources / "content/unlisted") << "fixture";
    std::ofstream(package / "version.txt") << "fixture";
    for (const auto& path : {resources / "outside", resources / "profile-link", resources / "../resources-other",
                             resources / "content/unlisted", package / "version.txt", package / "resources-other",
                             package.parent_path(), data / "files/outside"}) {
        auto hidden = file(path);
        assert(!query(hidden, "exists") && !query(hidden, "isDirectory") && !query(hidden, "isFile"));
        assert(!call(hidden, "getCanonicalPath", "()Ljava/lang/String;"));
    }
}

void check_network(jobject activity) {
    auto context = env->FindClass("android/content/Context");
    auto field = env->GetStaticFieldID(context, "CONNECTIVITY_SERVICE", "Ljava/lang/String;");
    auto key = env->GetStaticObjectField(context, field);
    assert(text(key) == "connectivity");
    auto service = method(activity, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    auto cm = env->CallObjectMethod(activity, service, key);
    auto class_service = method(activity, "getSystemService", "(Ljava/lang/Class;)Ljava/lang/Object;");
    assert(cm && cm == env->CallObjectMethod(activity, class_service,
                                            env->FindClass("android/net/ConnectivityManager")));
    auto network = [&] { return call(cm, "getActiveNetwork", "()Landroid/net/Network;"); };
    auto info = [&] { return call(cm, "getActiveNetworkInfo", "()Landroid/net/NetworkInfo;"); };
    auto caps = [&](jobject net) {
        auto id = method(cm, "getNetworkCapabilities",
                         "(Landroid/net/Network;)Landroid/net/NetworkCapabilities;");
        return env->CallObjectMethod(cm, id, net);
    };
    auto params = stain_object("com/roblox/engine/jni/model/DeviceParams");
    auto transport = [&] {
        auto field = env->GetFieldID(env->GetObjectClass(params), "networkType", "Ljava/lang/String;");
        return text(env->GetObjectField(params, field));
    };
    assert(!network() && !info() && !caps(nullptr) && transport().empty());

    // Supply Linux route rows and interface addresses without inspecting the host.
    sockaddr_in ip{};
    ip.sin_family = AF_INET;
    ip.sin_addr.s_addr = htonl(0xc0000201);
    sockaddr_in6 ip6{};
    ip6.sin6_family = AF_INET6;
    ip6.sin6_addr.s6_addr[0] = 0x20;
    sockaddr_ll ethernet{};
    ethernet.sll_family = AF_PACKET;
    ethernet.sll_hatype = ARPHRD_ETHER;
    char wired[] = "test0", wifi[] = "test1";
    ifaddrs interfaces[4]{};
    interfaces[0].ifa_addr = reinterpret_cast<sockaddr*>(&ip);
    interfaces[1].ifa_addr = reinterpret_cast<sockaddr*>(&ethernet);
    interfaces[2].ifa_addr = reinterpret_cast<sockaddr*>(&ip);
    interfaces[3].ifa_addr = reinterpret_cast<sockaddr*>(&ip6);
    for (int i = 0; i < 4; ++i) {
        interfaces[i].ifa_name = i < 2 ? wired : wifi;
        interfaces[i].ifa_flags = IFF_UP | IFF_RUNNING;
        if (i < 3) interfaces[i].ifa_next = &interfaces[i + 1];
    }
    auto select = [&](const char* routes, const char* v6 = "") {
        std::istringstream ipv4(routes), ipv6(v6);
        fixture = stain::select_link(interfaces, ipv4, ipv6,
                                      [](const char* name) { return !std::strcmp(name, "test1"); });
    };
    constexpr char routes[] =
        "test0 00000000 00000000 0001 0 0 100 00000000\n"
        "test1 00000000 00000000 0003 0 0 10 00000000\n";
    select(routes);
    auto first = network();
    auto legacy = info();
    auto properties = caps(first);
    assert(first && legacy && properties && transport() == "wifi");
    auto type = call(legacy, "getTypeName", "()Ljava/lang/String;");
    assert(text(type) == "WIFI");
    env->DeleteLocalRef(type);
    assert(env->GetObjectRefType(type) == JNIInvalidRefType);
    assert(env->CallBooleanMethod(legacy, method(legacy, "isConnected", "()Z")));
    assert(env->CallIntMethod(legacy, method(legacy, "getType", "()I")) == 1);
    auto has = method(properties, "hasTransport", "(I)Z");
    auto capable = method(properties, "hasCapability", "(I)Z");
    assert(env->CallBooleanMethod(properties, has, 1));
    assert(!env->CallBooleanMethod(properties, has, 3));
    assert(!env->CallBooleanMethod(properties, capable, 16)); // No validation probe.

    interfaces[2].ifa_flags = IFF_UP; // Not running. Fall back to the other route.
    select(routes);
    assert(network() && network() != first && !caps(first));
    assert(transport() == "ethernet");
    assert(env->CallIntMethod(info(), method(info(), "getType", "()I")) == 9);
    assert(env->CallBooleanMethod(caps(network()), has, 3));
    interfaces[0].ifa_flags |= IFF_LOOPBACK;
    select(routes);
    assert(!network() && !info());

    select("", "00000000000000000000000000000000 00 00000000000000000000000000000000 00 "
               "00000000000000000000000000000000 000000ff 00000000 00000000 00000001 test1\n");
    assert(network() && transport() == "wifi");
    interfaces[2].ifa_flags |= IFF_RUNNING;
    select("test1 00000000 00000000 0201 0 0 10 00000000\n"
           "test1 00000000 00000000 0001 0 0 10 000000ff\n");
    assert(!network() && !info());
}

void check_locales(jobject config) {
    auto list = call(config, "getLocales", "()Landroid/os/LocaleList;");
    assert(list && env->CallIntMethod(list, method(list, "size", "()I")) == 1);
    auto lists = env->FindClass("android/os/LocaleList");
    for (auto name : {"getDefault", "getAdjustedDefault"})
        assert(env->CallStaticObjectMethod(lists, env->GetStaticMethodID(lists, name, "()Landroid/os/LocaleList;")) == list);
    assert(!env->CallBooleanMethod(list, method(list, "isEmpty", "()Z")));
    auto get = method(list, "get", "(I)Ljava/util/Locale;");
    assert(!env->CallObjectMethod(list, get, -1) && !env->CallObjectMethod(list, get, 1));
    auto locale = env->CallObjectMethod(list, get, 0);
    auto legacy = env->GetFieldID(env->GetObjectClass(config), "locale", "Ljava/util/Locale;");
    assert(locale && env->GetObjectField(config, legacy) == locale);
    auto cls = env->FindClass("java/util/Locale");
    auto default_locale = env->GetStaticMethodID(cls, "getDefault", "()Ljava/util/Locale;");
    assert(env->CallStaticObjectMethod(cls, default_locale) == locale);
    assert(text(call(locale, "getLanguage", "()Ljava/lang/String;")) == "en");
    assert(text(call(locale, "getCountry", "()Ljava/lang/String;")) == "US");
    // GameActivity can read all four locale components during initialization.
    // An unspecified script or variant still supplies a valid UTF-8 buffer.
    for (auto name : {"getScript", "getVariant"}) {
        auto component = call(locale, name, "()Ljava/lang/String;");
        assert(component && text(component).empty());
    }
    assert(text(call(locale, "toString", "()Ljava/lang/String;")) == "en_US");
    assert(text(call(locale, "toLanguageTag", "()Ljava/lang/String;")) == "en-US");
    assert(text(call(list, "toLanguageTags", "()Ljava/lang/String;")) == "en-US");
}

void check_display(jobject activity) {
    auto display = call(activity, "getDisplay", "()Landroid/view/Display;");
    auto get_rate = method(display, "getRefreshRate", "()F");
    assert(env->CallFloatMethod(display, get_rate) == 60.f);
    stain::display_hz = 143.75f;
    assert(env->CallFloatMethod(display, get_rate) == 143.75f);
    stain::display_hz = 60.f;
    auto resources = call(activity, "getResources", "()Landroid/content/res/Resources;");
    auto metrics = call(resources, "getDisplayMetrics", "()Landroid/util/DisplayMetrics;");
    auto config = call(resources, "getConfiguration", "()Landroid/content/res/Configuration;");
    auto manager = call(activity, "getWindowManager", "()Landroid/view/WindowManager;");
    assert(call(manager, "getDefaultDisplay", "()Landroid/view/Display;") == display);
    assert(config == stain_java_configuration());
    auto window = call(activity, "getWindow", "()Landroid/view/Window;");
    auto view = call(window, "getDecorView", "()Landroid/view/View;");
    auto focused = [](jobject target) {
        return env->CallBooleanMethod(target, method(target, "hasWindowFocus", "()Z"));
    };
    assert(!focused(activity) && !focused(view));
    stain_java_focus(activity);
    assert(focused(activity) && focused(view));
    assert(!focused(stain_object("com/roblox/client/startup/MainGameActivity")));
    assert(!focused(stain_object("android/view/View")));
    stain_java_focus(nullptr);
    assert(!focused(activity) && !focused(view));
    auto surface_view = stain_object("android/view/SurfaceView");
    auto holder = call(surface_view, "getHolder", "()Landroid/view/SurfaceHolder;");
    auto surface = call(holder, "getSurface", "()Landroid/view/Surface;");
    auto point = stain_object("android/graphics/Point");
    auto real = stain_object("android/util/DisplayMetrics");
    auto size = stain_object("android/graphics/Rect");
    auto visible = stain_object("android/graphics/Rect");
    auto init = stain_object("com/roblox/engine/jni/autovalue/InitParams");
    auto platform = call(init, "platformParams", "()Lcom/roblox/engine/jni/model/PlatformParams;");
    assert(!env->CallBooleanMethod(platform, method(platform, "isTouchDevice", "()Z")));
    assert(number(config, "touchscreen") == 1);
    auto device = call(init, "deviceParams", "()Lcom/roblox/engine/jni/model/DeviceParams;");
    auto dimension = [](jobject obj, const char* name) {
        return env->CallIntMethod(obj, method(obj, name, "()I"));
    };
    auto check = [&](int w, int h, int size_class) {
        assert(surface == stain_java_surface());
        assert(call(resources, "getConfiguration", "()Landroid/content/res/Configuration;") == config);
        check_locales(config);
        assert(call(activity, "getDisplayMetrics", "()Landroid/util/DisplayMetrics;") == metrics);
        env->CallVoidMethod(display, method(display, "getRealSize", "(Landroid/graphics/Point;)V"), point);
        env->CallVoidMethod(display, method(display, "getRealMetrics", "(Landroid/util/DisplayMetrics;)V"), real);
        assert(number(point, "x") == w && number(point, "y") == h);
        for (auto output : {metrics, real}) {
            assert(number(output, "widthPixels") == w && number(output, "heightPixels") == h);
            assert(number(output, "densityDpi") == 160);
        }
        assert(number(config, "orientation") == (w > h ? 2 : 1));
        assert(number(config, "screenWidthDp") == w && number(config, "screenHeightDp") == h);
        assert(number(config, "smallestScreenWidthDp") == std::min(w, h));
        assert((number(config, "screenLayout") & 15) == size_class);
        assert((number(config, "screenLayout") & 0xc0) == 0x40);
        assert(env->CallIntMethod(config, method(config, "getLayoutDirection", "()I")) == 0);
        assert(number(config, "colorMode") == 0);
        assert(number(config, "mcc") == 0 && number(config, "mnc") == 0);
        assert(number(config, "fontWeightAdjustment") == std::numeric_limits<jint>::max());
        for (auto obj : {display, view, surface_view, surface})
            assert(dimension(obj, "getWidth") == w && dimension(obj, "getHeight") == h);
        auto current = call(manager, "getCurrentWindowMetrics", "()Landroid/view/WindowMetrics;");
        assert(env->CallFloatMethod(current, method(current, "getDensity", "()F")) == 1.f);
        auto bounds = call(current, "getBounds", "()Landroid/graphics/Rect;");
        auto frame = call(holder, "getSurfaceFrame", "()Landroid/graphics/Rect;");
        env->CallVoidMethod(display, method(display, "getRectSize", "(Landroid/graphics/Rect;)V"), size);
        env->CallVoidMethod(view, method(view, "getWindowVisibleDisplayFrame", "(Landroid/graphics/Rect;)V"), visible);
        for (auto rect : {frame, bounds, size, visible}) {
            assert(number(rect, "left") == 0 && number(rect, "top") == 0);
            assert(dimension(rect, "width") == w && dimension(rect, "height") == h);
        }
        env->DeleteLocalRef(bounds);
        env->DeleteLocalRef(current);
        assert(number(platform, "viewportWidthMm") == int(w * 25.4 / 160));
        assert(number(platform, "viewportHeightMm") == int(h * 25.4 / 160));
        assert(number(device, "displayPhysicalWidthPixels") == w);
        assert(number(device, "displayPhysicalHeightPixels") == h);
    };
    check(1200, 800, 4);
    auto previous = call(manager, "getCurrentWindowMetrics", "()Landroid/view/WindowMetrics;");
    auto previous_bounds = call(previous, "getBounds", "()Landroid/graphics/Rect;");
    // Seed non-default values so a missing field's zero fallback cannot pass.
    for (auto name : {"colorMode", "mcc", "mnc", "fontWeightAdjustment"})
        env->SetIntField(config, env->GetFieldID(env->GetObjectClass(config), name, "I"), 1);
    stain_java_resize(500, 900);
    check(500, 900, 3);
    // WindowMetrics captures a snapshot. Old and current sizes must remain comparable.
    auto retained = call(previous, "getBounds", "()Landroid/graphics/Rect;");
    for (auto rect : {previous_bounds, retained})
        assert(dimension(rect, "width") == 1200 && dimension(rect, "height") == 800);
    env->DeleteLocalRef(retained);
    stain_java_resize(0, 0); // Minimized. Keep the last usable framebuffer.
    check(500, 900, 3);
    stain_java_resize(600, 400);
    check(600, 400, 2);
    stain_java_resize(600, 800); // Only height changed.
    check(600, 800, 3);
    stain_java_resize(1200, 800); // Only width changed, back to the original tile.
    check(1200, 800, 4);
    // A caller's adjustment to its own bounds must not crop the live frame or the next query.
    auto left = env->GetFieldID(env->GetObjectClass(previous_bounds), "left", "I");
    env->SetIntField(previous_bounds, left, 42);
    check(1200, 800, 4);
    assert(number(previous_bounds, "left") == 42);
    env->DeleteLocalRef(previous_bounds);
    env->DeleteLocalRef(previous);
    // These render targets fill the same window. Keep layout in dp while
    // pixel APIs describe the real buffer.
    auto scalar = [](jobject obj, const char* name) {
        auto id = env->GetFieldID(env->GetObjectClass(obj), name, "F");
        return env->GetFloatField(obj, id);
    };
    for (int percent : {50, 75, 89, 100}) {
        test_percent = percent;
        const int w = 11 * percent, h = (716 * percent + 50) / 100;
        const float density = percent / 100.f;
        stain_java_resize(w, h);
        env->CallVoidMethod(display, method(display, "getRealMetrics", "(Landroid/util/DisplayMetrics;)V"), real);
        for (auto output : {metrics, real}) {
            assert(number(output, "widthPixels") == w && number(output, "heightPixels") == h);
            assert(number(output, "densityDpi") == (160 * percent + 50) / 100);
            assert(scalar(output, "density") == density && scalar(output, "scaledDensity") == density);
            assert(scalar(output, "xdpi") == 160 * density && scalar(output, "ydpi") == 160 * density);
        }
        assert(number(config, "screenWidthDp") == 1100 && number(config, "screenHeightDp") == 716);
        assert(number(config, "smallestScreenWidthDp") == 716);
        assert((number(config, "screenLayout") & 0xcf) == (0x40 | 3));
        assert(number(config, "densityDpi") == number(metrics, "densityDpi"));
        auto current = call(manager, "getCurrentWindowMetrics", "()Landroid/view/WindowMetrics;");
        assert(env->CallFloatMethod(current, method(current, "getDensity", "()F")) == density);
        auto bounds = call(current, "getBounds", "()Landroid/graphics/Rect;");
        assert(dimension(bounds, "width") == w && dimension(bounds, "height") == h);
        env->DeleteLocalRef(bounds);
        env->DeleteLocalRef(current);
        assert(scalar(platform, "dpiScale") == density);
        assert(number(platform, "viewportWidthMm") == 174 && number(platform, "viewportHeightMm") == 113);
    }
    stain_java_resize(1920, 1080);
    check(1920, 1080, 4);
}

void check_snapshot_lifetime(jobject activity) {
    auto manager = call(activity, "getWindowManager", "()Landroid/view/WindowManager;");
    auto query = method(manager, "getCurrentWindowMetrics", "()Landroid/view/WindowMetrics;");
    auto current = env->CallObjectMethod(manager, query);
    auto get_bounds = method(current, "getBounds", "()Landroid/graphics/Rect;");
    auto held = env->NewGlobalRef(current);
    env->DeleteLocalRef(current);
    assert(env->GetObjectRefType(held) == JNIGlobalRefType);
    assert(env->PushLocalFrame(2) == JNI_OK);
    auto before = env->CallObjectMethod(held, get_bounds);
    assert(env->PushLocalFrame(2) == JNI_OK);
    auto nested = env->NewLocalRef(before);
    auto child = env->CallObjectMethod(held, get_bounds);
    assert(env->PopLocalFrame(child) == child);
    assert(number(child, "right") == 1920 && nested == before);
    std::latch ready(1), resized(1);
    std::thread reader([&] {
        auto e = stain_env();
        auto bounds = e->CallObjectMethod(held, get_bounds);
        auto id = e->GetFieldID(e->GetObjectClass(bounds), "right", "I");
        assert(e->GetIntField(bounds, id) == 1920);
        assert(e->PushLocalFrame(1) == JNI_OK);
        auto second = e->NewLocalRef(bounds);
        ready.count_down();
        resized.wait();
        assert(e->GetIntField(second, id) == 1920);
        assert(stain_vm()->DetachCurrentThread() == JNI_OK);
        assert(stain_env()->GetObjectRefType(second) == JNIInvalidRefType);
        assert(stain_vm()->DetachCurrentThread() == JNI_OK);
    });
    ready.wait();
    auto marker = env->GetFieldID(env->GetObjectClass(before), "marker", "I");
    for (int i = 1; i <= 2048; ++i) {
        stain_java_resize(i, i + 1);
        auto metrics = env->CallObjectMethod(manager, query);
        auto rect = env->CallObjectMethod(metrics, get_bounds);
        env->DeleteLocalRef(metrics);
        assert(env->GetObjectRefType(metrics) == JNIInvalidRefType);
        assert(number(rect, "right") == i && number(rect, "bottom") == i + 1);
        assert(env->GetIntField(rect, marker) == 0); // A recycled address must not inherit fields.
        env->SetIntField(rect, marker, i);
        env->DeleteLocalRef(rect);
        assert(env->GetObjectRefType(rect) == JNIInvalidRefType);
    }
    resized.count_down();
    reader.join();
    env->DeleteGlobalRef(held);
    assert(env->GetObjectRefType(held) == JNIInvalidRefType);
    assert(number(before, "right") == 1920 && number(before, "bottom") == 1080);
    env->PopLocalFrame(nullptr);
    assert(env->GetObjectRefType(before) == JNIInvalidRefType);
    assert(env->GetObjectRefType(child) == JNIInvalidRefType);
}

void check_java() {
    auto cls = env->FindClass("java/lang/Long");
    auto value_of = env->GetStaticMethodID(cls, "valueOf", "(J)Ljava/lang/Long;");
    constexpr jlong value = 12345678901;
    auto box = env->CallStaticObjectMethod(cls, value_of, value);
    assert(env->CallLongMethod(box, method(box, "longValue", "()J")) == value);
    auto name = call(cls, "getName", "()Ljava/lang/String;");
    assert(text(name) == "java.lang.Long");
    // Aliases share identity but each Java result owns a local reference.
    auto alias = call(name, "toString", "()Ljava/lang/String;");
    auto system = env->FindClass("java/lang/System");
    auto property = env->GetStaticMethodID(system, "getProperty",
        "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
    auto fallback = env->CallStaticObjectMethod(system, property, name, alias);
    assert(alias == name && fallback == name);
    auto bytes = static_cast<jbyteArray>(call(name, "getBytes", "()[B"));
    env->DeleteLocalRef(name);
    assert(text(alias) == "java.lang.Long");
    env->DeleteLocalRef(alias);
    assert(text(fallback) == "java.lang.Long");
    env->DeleteLocalRef(fallback);
    assert(env->GetObjectRefType(name) == JNIInvalidRefType);
    assert(env->GetArrayLength(bytes) == 14);
    env->DeleteLocalRef(bytes);
    assert(!call(box, "unknown", "()Ljava/lang/Object;"));
    assert(!env->CallLongMethod(box, method(box, "unknown", "()J")));
    env->DeleteLocalRef(box);
    assert(env->GetObjectRefType(box) == JNIInvalidRefType);
}

void check_local_results(jobject activity) {
    assert(env->PushLocalFrame(4) == JNI_OK);
    auto dir = call(activity, "getFilesDir", "()Ljava/io/File;");
    auto path = call(dir, "getPath", "()Ljava/lang/String;");
    auto field = env->GetFieldID(env->GetObjectClass(dir), "path", "Ljava/lang/String;");
    auto stored = env->GetObjectField(dir, field);
    auto class_name = call(env->GetObjectClass(dir), "getName", "()Ljava/lang/String;");
    assert(text(class_name) == "java.io.File");
    auto expected = text(stored);
    assert(!expected.empty() && text(path) == expected);
    auto retained = env->NewGlobalRef(dir);
    env->PopLocalFrame(nullptr);
    assert(env->GetObjectRefType(class_name) == JNIInvalidRefType);
    assert(env->GetObjectRefType(path) == JNIInvalidRefType);
    auto copy = env->GetObjectField(retained, field);
    assert(copy == stored && text(copy) == expected);
    env->DeleteLocalRef(copy);
    env->DeleteGlobalRef(retained);
    assert(env->GetObjectRefType(dir) == JNIInvalidRefType);
    assert(env->GetObjectRefType(stored) == JNIInvalidRefType);
}

void check_uptime() {
    auto clock = env->FindClass("android/os/SystemClock");
    auto millis = env->GetStaticMethodID(clock, "uptimeMillis", "()J");
    auto nanos = env->GetStaticMethodID(clock, "uptimeNanos", "()J");
    auto before = env->CallStaticLongMethod(clock, millis);
    auto sample = env->CallStaticLongMethod(clock, nanos);
    auto after = env->CallStaticLongMethod(clock, millis);
    assert(sample > 0 && before <= sample / 1000000 && sample / 1000000 <= after);
}

void check_bytes() {
    // A, embedded NUL, two- and three-byte scalars, a supplementary
    // character and unpaired surrogates, as UTF-16 code units.
    constexpr jchar chars[] = {'A', 0, 0xe9, 0x20ac, 0xd83d, 0xde00, 0xdc00, 0xd800};
    constexpr unsigned char expected[] = {
        'A', 0, 0xc3, 0xa9, 0xe2, 0x82, 0xac, 0xf0, 0x9f, 0x98, 0x80, '?', '?'
    };
    auto source = env->NewString(chars, std::size(chars));
    auto get = method(source, "getBytes", "(Ljava/lang/String;)[B");
    for (auto charset : {"UTF-8", "utf8", "Utf-8", ""}) {
        auto bytes = static_cast<jbyteArray>(*charset
            ? env->CallObjectMethod(source, get, env->NewStringUTF(charset))
            : call(source, "getBytes", "()[B"));
        assert(bytes && env->GetArrayLength(bytes) == std::size(expected));
        jbyte actual[std::size(expected)];
        env->GetByteArrayRegion(bytes, 0, std::size(actual), actual);
        assert(!std::memcmp(actual, expected, sizeof(actual)));
        env->DeleteLocalRef(bytes);
        assert(env->GetObjectRefType(bytes) == JNIInvalidRefType);
    }
    auto empty = env->NewStringUTF("");
    auto bytes = static_cast<jbyteArray>(call(empty, "getBytes", "()[B"));
    assert(bytes && env->GetArrayLength(bytes) == 0);
    env->DeleteLocalRef(bytes);
    assert(!env->CallObjectMethod(source, get, env->NewStringUTF("x-unsupported")));
    assert(env->ExceptionCheck());
    env->ExceptionClear();
    // A native callback can return without explicitly deleting its local array.
    auto local = call(source, "getBytes", "()[B");
    auto held = env->NewGlobalRef(call(source, "getBytes", "()[B"));
    stain_release_string(source);
    assert(env->GetObjectRefType(local) == JNIInvalidRefType);
    assert(env->GetObjectRefType(held) == JNIGlobalRefType);
    env->DeleteGlobalRef(held);
    assert(env->GetObjectRefType(held) == JNIInvalidRefType);
    stain_release_string(empty);
}

void check_fixed_strings(jobject activity) {
    auto check = [](auto query, const char* expected) {
        auto held = env->NewGlobalRef(query());
        assert(held && text(held) == expected);
        assert(env->PushLocalFrame(1) == JNI_OK);
        auto local = query();
        assert(env->IsSameObject(held, local));
        env->DeleteLocalRef(local);
        env->PopLocalFrame(nullptr);
        assert(text(held) == expected);
        env->DeleteGlobalRef(held);
        assert(text(query()) == expected);
    };
    check([&] { return call(activity, "getPackageName", "()Ljava/lang/String;"); }, "com.roblox.client");
    auto locale = env->FindClass("com/roblox/engine/jni/locale/NativeLocaleJavaInterface");
    for (auto name : {"getLocale", "getRobloxLocale", "getGameLocale"}) {
        auto get = env->GetStaticMethodID(locale, name, "()Ljava/lang/String;");
        check([&] { return env->CallStaticObjectMethod(locale, get); }, "en_US");
    }
#if defined(__aarch64__)
    constexpr auto device = "Linux aarch64", arch = "aarch64", abi = "arm64-v8a";
#else
    constexpr auto device = "Linux x86_64", arch = "x86_64", abi = "x86_64";
#endif
    auto build = env->FindClass("android/os/Build");
    auto model = env->GetStaticFieldID(build, "MODEL", "Ljava/lang/String;");
    check([&] { return env->GetStaticObjectField(build, model); }, device);
    auto cpu = env->GetStaticFieldID(build, "CPU_ABI", "Ljava/lang/String;");
    check([&] { return env->GetStaticObjectField(build, cpu); }, abi);
    auto secondary = env->GetStaticFieldID(build, "CPU_ABI2", "Ljava/lang/String;");
    check([&] { return env->GetStaticObjectField(build, secondary); }, "");
    for (auto name : {"SUPPORTED_ABIS", "SUPPORTED_64_BIT_ABIS", "SUPPORTED_32_BIT_ABIS"}) {
        auto id = env->GetStaticFieldID(build, name, "[Ljava/lang/String;");
        auto list = static_cast<jobjectArray>(env->GetStaticObjectField(build, id));
        const bool empty = !std::strcmp(name, "SUPPORTED_32_BIT_ABIS");
        assert(list && env->GetArrayLength(list) == (empty ? 0 : 1));
        if (!empty) assert(text(env->GetObjectArrayElement(list, 0)) == abi);
    }
    auto system = env->FindClass("java/lang/System");
    auto get = env->GetStaticMethodID(system, "getProperty", "(Ljava/lang/String;)Ljava/lang/String;");
    auto key = env->NewStringUTF("os.arch");
    check([&] { return env->CallStaticObjectMethod(system, get, key); }, arch);
    stain_release_string(key);
}

void check_android_version() {
    auto version = env->FindClass("android/os/Build$VERSION");
    auto version_string = [&](const char* field) {
        auto id = env->GetStaticFieldID(version, field, "Ljava/lang/String;");
        return text(env->GetStaticObjectField(version, id));
    };
    auto api = env->GetStaticIntField(version, env->GetStaticFieldID(version, "SDK_INT", "I"));
    assert(api == 35);
    auto sdk = version_string("SDK");
    assert(sdk == "35" && sdk == std::to_string(api));
    assert(version_string("RELEASE") == "15");

    auto init = stain_object("com/roblox/engine/jni/autovalue/InitParams");
    assert(text(call(init, "userAgent", "()Ljava/lang/String;")) == "RobloxApp/2.3.4(GlobalDist; Stain)");
    assert(text(call(init, "buildVariant", "()Ljava/lang/String;")) == "release");
    auto device = call(init, "deviceParams", "()Lcom/roblox/engine/jni/model/DeviceParams;");
    auto gl = env->FindClass("com/roblox/engine/jni/NativeGLJavaInterface");
    auto getter = env->GetStaticMethodID(gl, "getDeviceStaticParams",
                                         "()Lcom/roblox/engine/jni/model/DeviceStaticParams;");
    auto static_device = env->CallStaticObjectMethod(gl, getter);
    assert(device && static_device && device != static_device);
    for (auto params : {device, static_device}) {
        auto field = env->GetFieldID(env->GetObjectClass(params), "osVersion", "Ljava/lang/String;");
        assert(text(env->GetObjectField(params, field)) == sdk);
        assert(text(call(params, "appBuildVariant", "()Ljava/lang/String;")) == "release");
    }
}

void check_account(jobject activity) {
    auto user = env->FindClass("com/roblox/engine/jni/user/NativeUserJavaInterface");
    auto helper = call(activity, "getNativeHelper", "()Lcom/roblox/client/startup/NativeHelper;");
    auto gl = env->FindClass("com/roblox/engine/jni/NativeGLJavaInterface");
    auto notify = env->GetStaticMethodID(gl, "onDataModelNotificationCallback",
                                         "(Ljava/lang/String;Ljava/lang/String;)V");
    auto id = [&] { return env->CallStaticLongMethod(user, env->GetStaticMethodID(user, "getUserId", "()J")); };
    auto name = [&](const char* key) {
        return env->CallStaticObjectMethod(user, env->GetStaticMethodID(user, key, "()Ljava/lang/String;"));
    };
    auto flag = [&](const char* key) {
        return env->CallStaticBooleanMethod(user, env->GetStaticMethodID(user, key, "()Z"));
    };
    assert(id() == 0 && text(name("getUsername")).empty() && flag("getIsUnder13"));
    assert(text(name("getPlatformName")) == "Android");
    auto login = env->NewStringUTF(R"({"userId":7000000000,"username":"Player","displayName":"🌕",
        "isUnder13":false,"hasRobloxSubscription":true,"membershipType":3})");
    env->CallVoidMethod(helper, method(helper, "gameActivity_onDidLogInReceived", "(Ljava/lang/String;)V"), login);
    env->CallVoidMethod(activity, method(activity, "syncCookiesFromEngine", "()V"));
    assert(id() == 7000000000 && text(name("getUsername")) == "Player");
    assert(text(name("getDisplayName")) == text(env->NewStringUTF("🌕")));
    assert(!flag("getIsUnder13") && flag("getHasRobloxSubscription"));
    assert(env->CallStaticIntMethod(user, env->GetStaticMethodID(user, "getMembershipType", "()I")) == 3);
    auto app = stain_object("com/roblox/engine/jni/autovalue/StartAppParams");
    auto game = stain_object("com/roblox/engine/jni/autovalue/StartGameParams");
    assert(env->CallLongMethod(app, method(app, "appUserId", "()J")) == id());
    assert(env->CallLongMethod(game, method(game, "userId", "()J")) == id());
    assert(text(call(game, "username", "()Ljava/lang/String;")) == "Player");
    env->CallStaticVoidMethod(gl, notify, env->NewStringUTF("DID_SWITCH_ACCOUNT"),
                              env->NewStringUTF(R"({"userId":5,"username":"Other","isUnder13":true})"));
    assert(id() == 5 && flag("getIsUnder13") && !flag("getHasRobloxSubscription"));
    env->CallStaticVoidMethod(gl, notify, env->NewStringUTF("LUA_UNAUTHORIZED_LOG_OUT"), jobject{});
    assert(id() == 0 && text(call(app, "username", "()Ljava/lang/String;")).empty());
    env->CallStaticVoidMethod(gl, notify, env->NewStringUTF("DID_LOG_IN"), login);
    assert(id() == 7000000000);
    env->CallVoidMethod(helper, method(helper, "gameActivity_onDidLogOutReceived", "()V"));
    assert(!id());
}

void check_keyboard(jobject helper) {
    constexpr char show[] = "(JZ[BLcom/roblox/engine/jni/model/NativeTextBoxInfo;)V";
    auto gl = env->FindClass("com/roblox/engine/jni/NativeGLJavaInterface");
    auto initial = env->NewByteArray(1);
    constexpr jbyte a = 'a';
    env->SetByteArrayRegion(initial, 0, 1, &a);
    SDL_Event event{};
    event.type = SDL_EVENT_TEXT_INPUT;
    event.text.text = "b";
    static jlong edited;
    auto edit = [](JNIEnv*, jclass, jlong id, jstring value, jboolean submit, jint pos) {
        assert(text(value) == "ab" && pos == 2 && !submit);
        edited = id;
    };
    auto type = [&] { return stain_ime_event(event, env, gl, edit); };
    assert(!type());
    env->CallVoidMethod(helper, method(helper, "gameActivity_showKeyboard", show),
                        jlong(123), JNI_FALSE, initial, jobject{});
    assert(type() && edited == 123);
    env->CallVoidMethod(helper, method(helper, "gameActivity_hideKeyboard", "()V"));
    assert(!type());
    env->CallStaticVoidMethod(gl, env->GetStaticMethodID(gl, "showKeyboard", show),
                              jlong(0), JNI_FALSE, initial, jobject{});
    assert(type() && edited == 0);
    env->CallStaticVoidMethod(gl, env->GetStaticMethodID(gl, "hideKeyboard", "()V"));
    assert(!type());
    auto info_type = env->FindClass("com/roblox/engine/jni/model/NativeTextBoxInfo");
    for (auto signature : {"(FFFFFZIIIIIIZZ)V", "(FFFFFZIIIIIIZZZ)V", "(FFFFFZIIIIIIZZZFFFF)V"}) {
        auto constructor = env->GetMethodID(info_type, "<init>", signature);
        for (float width : {347.f, 0.f}) {
            jvalue args[19]{};
            args[0].f = 78;
            args[1].f = 294.5f;
            args[2].f = width;
            args[3].f = width ? 14 : 0;
            args[4].f = 14;
            auto info = env->NewObjectA(info_type, constructor, args);
            env->CallVoidMethod(helper, method(helper, "gameActivity_showKeyboard", show),
                                jlong(123), JNI_TRUE, initial, info);
            assert(stain_ime_active() == (width > 0));
            env->DeleteLocalRef(info);
        }
    }
}

void check_join_clock() {
    using Phase = StainFrameState::Phase;
    using namespace std::chrono_literals;
    stain::join::Timing clock;
    auto t = stain::join::Timing::Clock::time_point{};
    clock.update(Phase::Menu, Phase::Joining, t);
    clock.update(Phase::Joining, Phase::Left, t + 90ms);
    clock.update(Phase::Left, Phase::Failed, t + 2s);
    assert(clock.duration_ms == 90 && clock.outcome == Phase::Left);
    clock.update(Phase::Failed, Phase::Joining, t + 3s);
    assert(!clock.duration_ms && clock.outcome == Phase::Startup);
    clock.update(Phase::Joining, Phase::Joining, t + 4s);
    clock.update(Phase::Joining, Phase::Game, t + 4050ms);
    clock.update(Phase::Game, Phase::Left, t + 2h);
    assert(clock.duration_ms == 50 && clock.outcome == Phase::Game);
}

void check_callbacks(jobject activity) {
    auto helper = call(activity, "getNativeHelper", "()Lcom/roblox/client/startup/NativeHelper;");
    check_keyboard(helper);
    assert(!stain_app_ready() && !stain_in_game());
    env->CallVoidMethod(activity, method(activity, "bootstrapTheApp", "()V"));
    env->CallVoidMethod(helper, method(helper, "gameActivity_onFlagsFailed", "()V"));
    env->CallVoidMethod(helper, method(helper, "gameActivity_onFlagsLoaded", "(Ljava/nio/ByteBuffer;)V"),
                        jobject{});
    env->CallVoidMethod(helper, method(helper, "gameActivity_onEngineInitialized", "()V"));
    assert(notifications == 15);
    assert(!stain_app_ready() && !stain_in_game());
    env->CallVoidMethod(helper, method(helper, "gameActivity_onAppReady", "(Ljava/lang/String;)V"),
                        env->NewStringUTF("ready"));
    assert(stain_app_ready() && !stain_in_game());

    using Phase = StainFrameState::Phase;
    auto gl = env->FindClass("com/roblox/engine/jni/NativeGLJavaInterface");
    auto start = [&] { env->CallVoidMethod(helper, method(helper, "gameActivity_onExperienceStart", "()V")); };
    auto stop = [&] { env->CallVoidMethod(helper, method(helper, "gameActivity_onExperienceStop", "(D)V"), 0.5); };
    auto helper_load = method(helper, "gameActivity_onGameLoaded", "(J)V");
    auto gl_load = env->GetStaticMethodID(gl, "gameLoadedCallback", "(J)V");
    auto loaded = [&] { env->CallVoidMethod(helper, helper_load, jlong(1)); };
    auto leave = [&] { env->CallStaticVoidMethod(gl, env->GetStaticMethodID(gl, "gameDidLeave", "()V")); };
    loaded(); // No pending attempt.
    assert(stain_frame_state().phase == Phase::Menu);
    auto manager = call(activity, "getWindowManager", "()Landroid/view/WindowManager;");
    auto window = [&] { call(manager, "getMaximumWindowMetrics", "()Landroid/view/WindowMetrics;"); };
    stain_ime_focus(env, 4, nullptr);
    start();
    assert(!stain_ime_active());
    window();
    stain_ime_focus(env, 9, nullptr);
    stop();
    assert(!stain_ime_active());
    assert(!stain_frame_state().flags && !stain::join::snapshot().duration_ms);
    stain::join::enabled = true;
    // A menu load can overlap a join or a return to the app. Neither
    // callback should finish the attempt until it reports a real place.
    auto menu_load = [&] {
        env->CallVoidMethod(helper, helper_load, jlong(0));
        env->CallStaticVoidMethod(gl, gl_load, jlong(0));
        auto pending = stain::join::snapshot();
        assert(pending.status.phase == Phase::Joining && !pending.duration_ms);
    };
    start();
    menu_load();
    env->CallVoidMethodA(helper, helper_load, nullptr);
    env->CallStaticVoidMethodA(gl, gl_load, nullptr);
    env->CallVoidMethod(helper, helper_load, jlong(-1));
    env->CallStaticVoidMethod(gl, gl_load, jlong(-1));
    stop();
    assert(stain::join::snapshot().outcome == Phase::Left);
    auto cm = stain_object("android/net/ConnectivityManager");
    auto caps = stain_object("android/net/NetworkCapabilities");
    auto query = [&] { call(cm, "getActiveNetwork", "()Landroid/net/Network;"); };
    query();
    assert(!stain_frame_state().flags);
    start();
    assert(stain_frame_state().phase == Phase::Joining && !stain_in_game());
    query();
    assert(stain_frame_state().flags == stain::join::Network);
    assert(!env->CallBooleanMethod(caps, method(caps, "hasCapability", "(I)Z"), 16));
    const auto unsupported = stain::join::Network | stain::join::Unsupported;
    assert(stain_frame_state().flags == unsupported);
    env->CallStaticVoidMethod(gl, env->GetStaticMethodID(gl, "exitGameWithError", "(I)V"), 524);
    leave();
    stop();
    loaded();
    assert(stain_frame_state().phase == Phase::Failed && !stain_in_game());
    assert(stain_frame_state().flags == unsupported);
    assert(stain::join::snapshot().duration_ms.has_value());
    assert(stain::join::snapshot().outcome == Phase::Failed);
    start();
    assert(!stain_frame_state().flags && !stain::join::snapshot().duration_ms);
    env->CallBooleanMethod(cm, method(cm, "isActiveNetworkMetered", "()Z"));
    stop();
    loaded();
    assert(stain_frame_state().phase == Phase::Left && !stain_in_game());
    assert(stain_frame_state().flags == unsupported);
    start();
    env->CallVoidMethod(helper, method(helper, "gameActivity_onGameLoaded", "()V"));
    assert(stain_frame_state().phase == Phase::Joining);
    menu_load();
    query();
    loaded();
    assert(stain_app_ready() && stain_in_game());
    assert(stain_frame_state().flags == stain::join::Network);
    auto previous = stain_frame_state();
    auto duration = stain::join::snapshot().duration_ms;
    assert(duration);
    env->CallStaticVoidMethod(gl, gl_load, jlong(1));
    window();
    assert(stain_frame_state() == previous);
    leave();
    assert(stain_frame_state().phase == Phase::Left);
    assert(stain::join::snapshot().duration_ms == duration);
    assert(stain::join::snapshot().outcome == Phase::Game);
    start();
    menu_load();
    env->CallStaticVoidMethod(gl, gl_load, jlong(1));
    assert(stain_in_game() && previous.attempt != stain_frame_state().attempt);
    stop();
    assert(stain_app_ready() && !stain_in_game());

    start();
    // Neither an implemented method nor a lookalike on another class or
    // with a different signature may count as an unsupported SDK call.
    call(manager, "getCurrentWindowMetrics", "()Landroid/view/WindowMetrics;");
    call(activity, "getMaximumWindowMetrics", "()Landroid/view/WindowMetrics;");
    call(manager, "getMaximumWindowMetrics", "()Ljava/lang/Object;");
    auto configuration = stain_java_configuration();
    auto direction = method(configuration, "getLayoutDirection", "()I");
    assert(env->CallIntMethod(configuration, direction) == 0);
    // Only explicit RTL changes the result. Size and other layout bits are independent.
    auto copy = stain_object("android/content/res/Configuration");
    auto layout = env->GetFieldID(env->GetObjectClass(copy), "screenLayout", "I");
    for (jint bits : {0, 0x40, 0x80, 0xc0}) {
        env->SetIntField(copy, layout, bits | 0x23);
        assert(env->CallIntMethod(copy, direction) == (bits == 0x80));
    }
    assert(!stain_frame_state().flags);
    window();
    window();
    assert(stain_frame_state().flags == stain::join::Window);
    auto resources = call(activity, "getResources", "()Landroid/content/res/Resources;");
    auto identifier = method(resources, "getIdentifier", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)I");
    env->CallIntMethod(resources, identifier, jobject{}, jobject{}, jobject{});
    assert(stain_frame_state().flags == (stain::join::Window | stain::join::Resources));
    auto attempt = stain_frame_state().attempt;
    start();
    assert(!stain::join::note(stain::join::Resources, attempt));
    assert(!stain_frame_state().flags && !stain::join::snapshot().duration_ms);
    assert(stain::join::snapshot().outcome == Phase::Startup);
    stop();
    auto stopped = stain::join::snapshot();
    assert(stopped.status.phase == Phase::Left && stopped.duration_ms);
    env->CallStaticVoidMethod(gl, env->GetStaticMethodID(gl, "exitGameWithError", "(I)V"), 524);
    auto failed = stain::join::snapshot();
    assert(failed.status.phase == Phase::Failed && failed.outcome == Phase::Left);
    assert(failed.duration_ms == stopped.duration_ms);
}
} // namespace

int main() {
    char directory[] = "/tmp/stain-java-XXXXXX";
    if (!mkdtemp(directory)) return 1;
    namespace fs = std::filesystem;
    const fs::path root = directory, data = root / "linked", package = root / "package";
    fs::create_directory(root / "data");
    fs::create_directory_symlink(root / "data", data);
    fs::create_directory(package);
    std::ofstream(package / "base.apk") << "fixture";
    setenv("STAIN_VERSION_CODE", "42", 1);
    setenv("STAIN_VERSION_NAME", "2.3.4", 1);
    stain_java_config((package / "base.apk").c_str(), (data / "files").c_str(), package.c_str(), 1200, 800);
    env = stain_env();
    auto activity = stain_object("com/roblox/client/startup/MainGameActivity");
    check_context(activity, data.string(), package.string());
    check_file_paths(activity, data, package);
    check_network(activity);
    check_display(activity);
    check_snapshot_lifetime(activity);
    check_java();
    check_local_results(activity);
    check_uptime();
    check_bytes();
    check_fixed_strings(activity);
    check_android_version();
    check_account(activity);
    check_join_clock();
    check_callbacks(activity);
    check_fmod(activity);
    assert(!env->ExceptionCheck());
    fs::remove_all(root);
}
