// Exercise the host's real JNI registration and activity looper without an APK.
#include "activity.h"
#include "display.h"
#include "ime.h"
#include "input.h"
#include "java.h"
#include "jni_vm.h"
#include "loader.h"
#include "looper.h"

#include <SDL3/SDL_events.h>
#undef NDEBUG
#include <cassert>
#include <string>
#include <string_view>
#include <thread>

namespace {
std::string trace;
void (*dispatch)(const SDL_Event&);
bool wrong_signature = true;
jobject activity;
constexpr jlong token = 0x123456789LL;

template <char event, class... Args> void record(JNIEnv* env, jobject self, jlong code, Args...) {
    assert(env == stain_env() && self == activity && code == token);
    trace += event;
}

void focus(JNIEnv* env, jobject self, jlong code, jboolean focused) {
    if (focused)
        record<'+'>(env, self, code);
    else
        record<'-'>(env, self, code);
}

void resize(JNIEnv* env, jobject self, jlong code, jobject surface, jint format, jint w, jint h) {
    assert(surface == stain_java_surface() && format == 1);
    assert((w == 1280 && h == 720) || (w == 960 && h == 540));
    record<'W'>(env, self, code);
}

jlong initialize(JNIEnv* env, jobject self, jstring internal, jstring obb, jstring external, jobject assets,
                 jbyteArray saved, jobject config) {
    assert(ALooper_forThread() && internal && obb && external);
    assert(!saved && config == stain_java_configuration() && assets == stain_java_assets());
    activity = self;
    auto cls = env->FindClass("com/google/androidgamesdk/GameActivity");
    auto add = [&](const char* name, const char* signature, auto fn) {
        JNINativeMethod entry{const_cast<char*>(name), const_cast<char*>(signature),
                              reinterpret_cast<void*>(fn)};
        assert(env->RegisterNatives(cls, &entry, 1) == JNI_OK);
    };
    add("terminateNativeCode", "(J)V", record<'T'>);
    add("onStartNative", "(J)V", record<'S'>);
    add("onResumeNative", "(J)V", record<'R'>);
    add("onPauseNative", "(J)V", record<'P'>);
    add("onStopNative", "(J)V", record<'E'>);
    add("onConfigurationChangedNative", "(JLandroid/content/res/Configuration;)V", record<'G', jobject>);
    add("onWindowFocusChangedNative", "(JZ)V", focus);
    add("onSurfaceCreatedNative", "(JLandroid/view/Surface;)V", record<'C', jobject>);
    add("onSurfaceChangedNative", "(JLandroid/view/Surface;III)V", resize);
    add("onContentRectChangedNative", "(JIIII)V", record<'B', jint, jint, jint, jint>);
    add("onSurfaceRedrawNeededNative", "(JLandroid/view/Surface;)V", record<'D', jobject>);
    add("onSurfaceDestroyedNative", wrong_signature ? "(I)V" : "(J)V", record<'X'>);
    trace += 'I';
    return token;
}

template <class T> void configure(JNIEnv*, jclass cls, T argument) {
    assert(cls && argument);
}

void retry(JNIEnv*, jclass) {
    trace += 'F';
}
void messages(JNIEnv*, jclass) {
    trace += 'M';
}
void init_params(JNIEnv*, jclass, jobject params) {
    assert(std::string_view(stain_class(params)) == "com/roblox/engine/jni/autovalue/InitParams");
    trace += 'A';
}
void configure_pair(JNIEnv*, jclass, jstring a, jstring b) {
    assert(a && b);
}

void sync_text(JNIEnv* env, jclass, jstring s, jint position) {
    assert(env->GetStringLength(s) == 3 && position == 3);
    trace += 'U';
}
void commit(JNIEnv*, jclass, jlong, jstring, jboolean, jint) {
    trace += 'K';
}

template <class... Args> void unexpected_input(JNIEnv*, jclass, Args...) {
    assert(false);
}

void test_editor() {
    auto* env = stain_env();
    static jint count, position;
    auto edit = [](JNIEnv* env, jclass, jlong id, jstring s, jboolean submit, jint pos) {
        assert(id == 0 && !submit);
        count = env->GetStringLength(s);
        position = pos;
    };
    SDL_Event e{};
    auto send = [&] { return stain_ime_event(e, env, nullptr, edit); };
    e.type = SDL_EVENT_TEXT_INPUT;
    e.text.text = "A\U0001F311B";
    assert(!send());
    stain_ime_focus(env, 0, nullptr);
    assert(send() && count == 4 && position == 4);
    e = {};
    e.type = SDL_EVENT_KEY_DOWN;
    e.key.scancode = SDL_SCANCODE_LEFT;
    assert(send() && count == 4 && position == 3);
    e.key.scancode = SDL_SCANCODE_BACKSPACE;
    assert(send() && count == 2 && position == 1);
    e.key.scancode = SDL_SCANCODE_DELETE;
    assert(send() && count == 1 && position == 1);
    e.key.scancode = SDL_SCANCODE_A;
    e.key.mod = SDL_KMOD_CTRL;
    assert(send());
    e = {};
    e.type = SDL_EVENT_TEXT_INPUT;
    e.text.text = "xy";
    assert(send() && count == 2 && position == 2);
    stain_ime_blur();
    assert(!send());
}

int start() {
    return stain_activity_start(&trace, "/package/base.apk", "/profile/files", "/package", 1280, 720,
                                &dispatch);
}
} // namespace

jvalue stain_call(JNIEnv*, jobject, const char*, const char*, const char*, const jvalue*) {
    return {};
}
jobject stain_java_assets() {
    static auto o = stain_object("android/content/res/AssetManager");
    return o;
}
jobject stain_java_configuration() {
    static auto o = stain_object("android/content/res/Configuration");
    return o;
}
jobject stain_java_surface() {
    static auto o = stain_object("android/view/Surface");
    return o;
}

void stain_on_event(void (*handler)(const SDL_Event&)) {
    dispatch = handler;
}
void stain_display_client_ready(bool ready) {
    assert(dispatch);
    trace += ready ? '>' : '<';
}
void stain_java_resize(int w, int h) {
    assert(w == 960 && h == 540);
}
void stain_direct_input(const SDL_Event&, jobject self, jlong code, const StainDirectInput*, bool) {
    assert(self == activity && code == token);
}

void* stain_symbol(void*, const char* symbol) {
    std::string_view s(symbol);
    if (s.ends_with("_initializeNativeCode")) return reinterpret_cast<void*>(initialize);
    if (s.ends_with("_nativePassText")) return reinterpret_cast<void*>(commit);
    if (s.ends_with("_syncTextboxTextAndCursorPosition2")) return reinterpret_cast<void*>(sync_text);
    if (s.ends_with("_nativePassKeyEvent"))
        return reinterpret_cast<void*>(unexpected_input<jboolean, jint, jint, jboolean>);
    if (s.ends_with("_nativePassMouseMove"))
        return reinterpret_cast<void*>(unexpected_input<jfloat, jfloat, jfloat, jfloat>);
    if (s.ends_with("_nativePassMouseButton"))
        return reinterpret_cast<void*>(unexpected_input<jfloat, jfloat, jboolean, jint>);
    if (s.ends_with("_nativePassMouseWheel"))
        return reinterpret_cast<void*>(unexpected_input<jfloat, jfloat, jfloat>);
    if (s.ends_with("_nativeRetryInit")) return reinterpret_cast<void*>(retry);
    if (s.ends_with("_nativeCallMessagesFromMainThread")) return reinterpret_cast<void*>(messages);
    if (s.ends_with("_nativeAppBridgeSetInitParams")) return reinterpret_cast<void*>(init_params);
    if (s.ends_with("_nativeSetBaseDataDirectories") || s.ends_with("_nativeSetBaseUrl"))
        return reinterpret_cast<void*>(configure_pair);
    if (s.ends_with("_initNative") || s.ends_with("_nativeSetDeviceInfo"))
        return reinterpret_cast<void*>(configure<jobject>);
    if (s.ends_with("Directory") || s.ends_with("_nativeSetAssetPath") ||
        s.ends_with("_nativeSetRobloxVersion"))
        return reinterpret_cast<void*>(configure<jstring>);
    return nullptr;
}

int main() {
    test_editor();
    assert(start() != 0 && !dispatch && trace == "IT");
    trace.clear();
    wrong_signature = false;
    assert(start() == 0 && dispatch && trace == "ISRCWBD+");
    assert(start() != 0);
    trace.clear();

    SDL_Event e{};
    e.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
    e.window.data1 = 960;
    e.window.data2 = 540;
    dispatch(e);
    dispatch(e);
    for (auto type : {SDL_EVENT_WINDOW_MINIMIZED, SDL_EVENT_WINDOW_MINIMIZED, SDL_EVENT_WINDOW_RESTORED,
                      SDL_EVENT_WINDOW_FOCUS_GAINED}) {
        e.type = type;
        dispatch(e);
    }
    assert(trace == "GWBD-PR+");
    trace.clear();

    std::thread(stain_activity_flags_failed).join();
    assert(trace.empty());
    stain_activity_tick();
    stain_activity_flags_failed();
    stain_activity_tick();
    assert(trace == "F");
    std::thread(stain_activity_flags_loaded).join();
    assert(trace == "F");
    stain_activity_tick();
    assert(trace == "FAD");
    std::thread(stain_activity_engine_ready).join();
    assert(trace == "FAD");
    stain_activity_tick();
    assert(trace == "FAD>M");
    stain_activity_engine_ready();
    stain_activity_tick();
    stain_ime_focus(stain_env(), 0, nullptr);
    e = {};
    e.type = SDL_EVENT_TEXT_INPUT;
    e.text.text = "abc";
    dispatch(e);
    assert(trace == "FAD>MMU");
    stain_activity_stop();
    stain_activity_stop();
    stain_activity_tick();
    assert(!dispatch && trace == "FAD>MMU<-PXET");
}
