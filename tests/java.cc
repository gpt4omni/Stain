// Exercise the Java adapter through the JNI method and field tables.
#include "activity.h"
#include "connectivity.h"
#include "ime.h"
#include "input.h"
#include "java.h"
#include "jni_vm.h"
#include "looper.h"

#include <SDL3/SDL_events.h>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

static unsigned notifications;
static stain::Link fixture;
stain::Link stain::default_link() { return fixture; }
void stain_activity_bootstrap() { notifications |= 1; }
void stain_activity_flags_loaded() { notifications |= 8; }
void stain_activity_flags_failed() { notifications |= 2; }
void stain_activity_engine_ready() { notifications |= 4; }
bool stain_input_call(jobject, const char*, const char*, const jvalue*, jvalue&) { return false; }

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

void check_context(jobject activity, const std::string& files) {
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
    auto window = call(activity, "getWindow", "()Landroid/view/Window;");
    auto view = call(window, "getDecorView", "()Landroid/view/View;");
    auto surface_view = stain_object("android/view/SurfaceView");
    auto holder = call(surface_view, "getHolder", "()Landroid/view/SurfaceHolder;");
    auto surface = call(holder, "getSurface", "()Landroid/view/Surface;");
    auto point = stain_object("android/graphics/Point");
    auto real = stain_object("android/util/DisplayMetrics");
    auto init = stain_object("com/roblox/engine/jni/autovalue/InitParams");
    auto platform = call(init, "platformParams", "()Lcom/roblox/engine/jni/model/PlatformParams;");
    auto device = call(init, "deviceParams", "()Lcom/roblox/engine/jni/model/DeviceParams;");
    auto dimension = [](jobject obj, const char* name) {
        return env->CallIntMethod(obj, method(obj, name, "()I"));
    };
    auto check = [&](int w, int h, int size_class) {
        assert(surface == stain_java_surface());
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
        for (auto obj : {display, view, surface_view, surface})
            assert(dimension(obj, "getWidth") == w && dimension(obj, "getHeight") == h);
        auto current = call(manager, "getCurrentWindowMetrics", "()Landroid/view/WindowMetrics;");
        auto bounds = call(current, "getBounds", "()Landroid/graphics/Rect;");
        auto frame = call(holder, "getSurfaceFrame", "()Landroid/graphics/Rect;");
        for (auto rect : {frame, bounds}) {
            assert(number(rect, "left") == 0 && number(rect, "top") == 0);
            assert(dimension(rect, "width") == w && dimension(rect, "height") == h);
        }
        assert(number(platform, "viewportWidthMm") == int(w * 25.4 / 160));
        assert(number(platform, "viewportHeightMm") == int(h * 25.4 / 160));
        assert(number(device, "displayPhysicalWidthPixels") == w);
        assert(number(device, "displayPhysicalHeightPixels") == h);
    };
    check(1200, 800, 4);
    stain_java_resize(500, 900);
    check(500, 900, 3);
    stain_java_resize(0, 0); // Minimized. Keep the last usable framebuffer.
    check(500, 900, 3);
    stain_java_resize(600, 400);
    check(600, 400, 2);
    stain_java_resize(1920, 1080);
    check(1920, 1080, 4);
}

void check_java() {
    auto cls = env->FindClass("java/lang/Long");
    auto value_of = env->GetStaticMethodID(cls, "valueOf", "(J)Ljava/lang/Long;");
    constexpr jlong value = 12345678901;
    auto box = env->CallStaticObjectMethod(cls, value_of, value);
    assert(env->CallLongMethod(box, method(box, "longValue", "()J")) == value);
    assert(text(call(cls, "getName", "()Ljava/lang/String;")) == "java.lang.Long");
    assert(!call(box, "unknown", "()Ljava/lang/Object;"));
    assert(!env->CallLongMethod(box, method(box, "unknown", "()J")));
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
    auto device = call(init, "deviceParams", "()Lcom/roblox/engine/jni/model/DeviceParams;");
    auto gl = env->FindClass("com/roblox/engine/jni/NativeGLJavaInterface");
    auto getter = env->GetStaticMethodID(gl, "getDeviceStaticParams",
                                         "()Lcom/roblox/engine/jni/model/DeviceStaticParams;");
    auto static_device = env->CallStaticObjectMethod(gl, getter);
    assert(device && static_device && device != static_device);
    for (auto params : {device, static_device}) {
        auto field = env->GetFieldID(env->GetObjectClass(params), "osVersion", "Ljava/lang/String;");
        assert(text(env->GetObjectField(params, field)) == sdk);
    }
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
    auto loaded = [&] { env->CallVoidMethod(helper, method(helper, "gameActivity_onGameLoaded", "(J)V"), jlong(1)); };
    auto leave = [&] { env->CallStaticVoidMethod(gl, env->GetStaticMethodID(gl, "gameDidLeave", "()V")); };
    loaded(); // Menu startup can send the same callback as a completed join.
    assert(stain_frame_state().phase == Phase::Menu);
    stain::join::enabled = true;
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
    start();
    assert(!stain_frame_state().flags);
    env->CallBooleanMethod(cm, method(cm, "isActiveNetworkMetered", "()Z"));
    stop();
    loaded();
    assert(stain_frame_state().phase == Phase::Left && !stain_in_game());
    assert(stain_frame_state().flags == unsupported);
    start();
    env->CallVoidMethod(helper, method(helper, "gameActivity_onGameLoaded", "()V"));
    assert(stain_frame_state().phase == Phase::Joining);
    query();
    loaded();
    assert(stain_app_ready() && stain_in_game());
    assert(stain_frame_state().flags == stain::join::Network);
    auto previous = stain_frame_state();
    leave();
    assert(stain_frame_state().phase == Phase::Left);
    start();
    env->CallStaticVoidMethod(gl, env->GetStaticMethodID(gl, "gameLoadedCallback", "(J)V"), jlong(1));
    assert(stain_in_game() && previous.attempt != stain_frame_state().attempt);
    stop();
    assert(stain_app_ready() && !stain_in_game());
}
} // namespace

int main() {
    char directory[] = "/tmp/stain-java-XXXXXX";
    if (!mkdtemp(directory)) return 1;
    std::string files = std::string(directory) + "/files";
    setenv("STAIN_VERSION_CODE", "42", 1);
    stain_java_config("base.apk", files.c_str(), directory, 1200, 800);
    env = stain_env();
    auto activity = stain_object("com/roblox/client/startup/MainGameActivity");
    check_context(activity, files);
    check_network(activity);
    check_display(activity);
    check_java();
    check_bytes();
    check_android_version();
    check_callbacks(activity);
    assert(!env->ExceptionCheck());
    std::filesystem::remove(files);
    std::filesystem::remove(directory);
}
