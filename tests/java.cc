// Exercise the Java adapter through the JNI method and field tables.
#include "activity.h"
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
    assert(number(metrics, "widthPixels") == 1200);
    assert(number(config, "orientation") == 2);
    stain_java_resize(500, 900);
    assert(number(metrics, "widthPixels") == 500 && number(metrics, "heightPixels") == 900);
    assert(number(config, "orientation") == 1);
    auto init = stain_object("com/roblox/engine/jni/autovalue/InitParams");
    auto platform = call(init, "platformParams", "()Lcom/roblox/engine/jni/model/PlatformParams;");
    assert(number(platform, "viewportWidthMm") == 79);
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
    env->CallVoidMethod(helper, method(helper, "gameActivity_onExperienceStart", "()V"));
    assert(stain_app_ready() && stain_in_game());
    env->CallVoidMethod(helper, method(helper, "gameActivity_onExperienceStop", "(D)V"), 0.5);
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
    check_display(activity);
    check_java();
    check_bytes();
    check_android_version();
    check_callbacks(activity);
    assert(!env->ExceptionCheck());
    std::filesystem::remove(files);
    std::filesystem::remove(directory);
}
