#include "android_api.h"
#include "profile.h"
#include "configuration.h"
#include "connectivity.h"
#include "fmod.h"
#include "java.h"
#include "jni_vm.h"
#include "input.h"
#include "ime.h"
#include "activity.h"
#include "looper.h"
#include "rejoin.h"
#include "session.h"
#include "web_bus.h"

#include <SDL3/SDL_touch.h>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <limits>
#include <strings.h>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
using std::string;
using std::string_view;
constexpr char package[] = "com.roblox.client";
// The callbacks can run on different workers. Order each successful phase
// transition with its matching server selection, outside the frame path.
std::mutex experience_events;
struct alignas(8) Pixels {
    jint width, height;
};
struct Platform {
    fs::path apk, files, lib, data, data_root, resources;
    string version_name;
    std::atomic<Pixels> pixels{};
    std::atomic<jobject> focused{};
    jint version;
    bool trace, touchscreen;
} app{};

// Count exact, unimplemented Android SDK calls. Only a category bit
// reaches the meter. Arguments and return values never enter this path.
void note_missing_sdk_call(string_view type, string_view name, string_view sig) {
    using namespace stain::join;
    const auto current = state.load();
    if (current.phase != StainFrameState::Phase::Joining) return;
    static constexpr struct { string_view type, name, sig; Flag flag; } calls[] = {
        {"android/content/res/AssetManager", "open", "(Ljava/lang/String;)Ljava/io/InputStream;", Resources},
        {"android/content/res/AssetManager", "open", "(Ljava/lang/String;I)Ljava/io/InputStream;", Resources},
        {"android/content/res/AssetManager", "list", "(Ljava/lang/String;)[Ljava/lang/String;", Resources},
        {"android/content/res/Resources", "getIdentifier",
         "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)I", Resources},
        {"android/view/WindowManager", "getMaximumWindowMetrics", "()Landroid/view/WindowMetrics;", Window},
        {"android/view/WindowMetrics", "getWindowInsets", "()Landroid/view/WindowInsets;", Window}
    };
    for (const auto& call : calls) {
        if (call.type == type && call.name == name && call.sig == sig) {
            note(call.flag, current.attempt);
            return;
        }
    }
}

void unsupported(string_view type, string_view name, string_view sig) {
    if (stain::join::enabled) note_missing_sdk_call(type, name, sig);
    if (!app.trace || type.size() + name.size() + sig.size() > 512) return;
    static std::mutex mutex;
    static std::unordered_set<string> seen;
    std::lock_guard lock(mutex);
    if (seen.size() >= 128) return;
    string key = string(type) + "." + string(name) + " " + string(sig);
    if (key.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
                              "0123456789_$./<>[](); ") != string::npos) return;
    if (seen.insert(key).second)
        std::fprintf(stderr, "stain: unsupported Java member %s\n", key.c_str());
}

// Initialize all 64 bits even when the caller expects an unknown return type.
constexpr jvalue none{.j = 0};
jvalue ref(jobject obj) { return {.l = obj}; }
jvalue integer(jint i) { return {.i = i}; }
jvalue boolean(bool b) { return {.z = static_cast<jboolean>(b)}; }

string utf(JNIEnv* env, jobject obj) {
    if (!obj) return {};
    auto s = static_cast<jstring>(obj);
    auto p = env->GetStringUTFChars(s, nullptr);
    if (!p) return {};
    string text(p);
    env->ReleaseStringUTFChars(s, p);
    return text;
}

// Java String.getBytes uses standard UTF-8. JNI's modified UTF-8 differs
// for NUL and supplementary characters. Size first, then write directly
// into the managed result to avoid making another copy of editor text.
size_t encode_utf8(const jchar* chars, jsize length, jbyte* out) {
    size_t count = 0;
    auto emit = [&](unsigned b) {
        if (out) out[count] = static_cast<jbyte>(b);
        ++count;
    };
    for (jsize i = 0; i < length; ++i) {
        unsigned c = chars[i];
        if (c >= 0xd800 && c <= 0xdfff) {
            if (c < 0xdc00 && i + 1 < length && chars[i + 1] >= 0xdc00 && chars[i + 1] <= 0xdfff)
                c = 0x10000 + ((c - 0xd800) << 10) + (chars[++i] - 0xdc00);
            else
                c = '?';
        }
        if (c < 0x80) {
            emit(c);
            continue;
        }
        if (c < 0x800) {
            emit(0xc0 | (c >> 6));
        } else {
            if (c < 0x10000) emit(0xe0 | (c >> 12));
            else {
                emit(0xf0 | (c >> 18));
                emit(0x80 | ((c >> 12) & 63));
            }
            emit(0x80 | ((c >> 6) & 63));
        }
        emit(0x80 | (c & 63));
    }
    return count;
}

// Login JSON may contain supplementary characters in a display name.
// GetStringUTFChars would give the JSON parser modified UTF-8.
string login_data(JNIEnv* env, jobject obj) {
    auto s = static_cast<jstring>(obj);
    if (!s || env->GetStringLength(s) > 32 * 1024) return {};
    auto chars = env->GetStringChars(s, nullptr);
    if (!chars) return {};
    auto length = env->GetStringLength(s);
    string data(encode_utf8(chars, length, nullptr), '\0');
    encode_utf8(chars, length, reinterpret_cast<jbyte*>(data.data()));
    env->ReleaseStringChars(s, chars);
    return data;
}

jbyteArray string_bytes(JNIEnv* env, jstring source) {
    auto chars = env->GetStringChars(source, nullptr);
    if (!chars) return nullptr;
    auto length = env->GetStringLength(source);
    auto size = encode_utf8(chars, length, nullptr);
    jbyteArray result = nullptr;
    if (size <= std::numeric_limits<jsize>::max())
        result = stain_temporary_byte_array(static_cast<jsize>(size), source);
    if (result && size) {
        if (auto bytes = env->GetByteArrayElements(result, nullptr)) {
            encode_utf8(chars, length, bytes);
            env->ReleaseByteArrayElements(result, bytes, 0);
        } else {
            env->DeleteLocalRef(result);
            result = nullptr;
        }
    }
    env->ReleaseStringChars(source, chars);
    return result;
}

// The VM owns all framework handles for the host's lifetime.
jobject singleton(const char* type) {
    static std::mutex mutex;
    static std::unordered_map<string_view, jobject> objects;
    std::lock_guard lock(mutex);
    if (auto it = objects.find(type); it != objects.end()) return it->second;
    auto obj = stain_object(type);
    objects.emplace(stain_class(obj), obj);
    return obj;
}

jfieldID field(JNIEnv* env, jobject obj, const char* name, const char* type) {
    return env->GetFieldID(env->GetObjectClass(obj), name, type);
}

void set_path(JNIEnv* env, jobject obj, const fs::path& path) {
    auto id = field(env, obj, "path", "Ljava/lang/String;");
    auto value = env->NewStringUTF(path.c_str());
    env->SetObjectField(obj, id, value);
    stain_release_string(value);
}

fs::path path_of(JNIEnv* env, jobject obj) {
    if (!obj) return {};
    auto id = field(env, obj, "path", "Ljava/lang/String;");
    auto value = env->GetObjectField(obj, id);
    auto path = utf(env, value);
    env->DeleteLocalRef(value);
    return path;
}

jvalue file(JNIEnv* env, const fs::path& path) {
    if (path.empty()) return none;
    auto obj = stain_local_object("java/io/File");
    set_path(env, obj, path);
    return ref(obj);
}

jvalue directory(JNIEnv* env, const fs::path& path) {
    std::error_code error;
    fs::create_directories(path, error);
    return error ? none : file(env, path);
}

bool leaf_name(const string& name) {
    return !name.empty() && name != "." && name != ".." && name.find('/') == string::npos;
}

bool within(const fs::path& path, const fs::path& root) {
    return !root.empty() && std::mismatch(root.begin(), root.end(), path.begin(), path.end()).first == root.end();
}

jlong nanos(clockid_t clock) {
    timespec ts{};
    clock_gettime(clock, &ts);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

void set_int(JNIEnv* env, jobject obj, const char* name, jint value) {
    env->SetIntField(obj, field(env, obj, name, "I"), value);
}

using stain::android::surface_metrics;
int millimeters(int pixels) { return int(pixels * 25.4 / (160 * surface_metrics().density)); }

void metrics(JNIEnv* env, jobject obj, Pixels pixels, const surface_Metrics& m) {
    if (!obj) return;
    set_int(env, obj, "widthPixels", pixels.width);
    set_int(env, obj, "heightPixels", pixels.height);
    set_int(env, obj, "densityDpi", m.density_dpi);
    for (auto name : {"density", "scaledDensity"})
        env->SetFloatField(obj, field(env, obj, name, "F"), m.density);
    for (auto name : {"xdpi", "ydpi"})
        env->SetFloatField(obj, field(env, obj, name, "F"), 160.f * m.density);
}

void frame(JNIEnv* env, jobject rect, Pixels pixels) {
    set_int(env, rect, "left", 0);
    set_int(env, rect, "top", 0);
    set_int(env, rect, "right", pixels.width);
    set_int(env, rect, "bottom", pixels.height);
}

jint get_int(JNIEnv* env, jobject obj, const char* name) {
    return env->GetIntField(obj, field(env, obj, name, "I"));
}

// The host has one resource locale. Reuse its immutable strings across
// configuration callbacks instead of allocating new VM handles on resize.
struct ResourceLocale {
    jstring language, country, name, tag, empty;
};
const ResourceLocale& resource_locale(JNIEnv* env) {
    static const ResourceLocale locale{env->NewStringUTF("en"), env->NewStringUTF("US"),
                                       env->NewStringUTF("en_US"), env->NewStringUTF("en-US"),
                                       env->NewStringUTF("")};
    return locale;
}

// Only compile-time constants may back permanent string_view keys.
struct Literal {
    const char* value;
    consteval Literal(const char* text) : value(text) {}
};

struct Service {
    string_view constant;
    Literal key;
    const char* type;
};
constexpr Service services[] = {
    {"CONNECTIVITY_SERVICE", "connectivity", "android/net/ConnectivityManager"},
    {"WINDOW_SERVICE", "window", "android/view/WindowManager"},
    {"DISPLAY_SERVICE", "display", "android/hardware/display/DisplayManager"},
    {"ACTIVITY_SERVICE", "activity", "android/app/ActivityManager"},
};

// Keep one set of JNI handles per observed default link. Callers retaining
// an old Network must not query its replacement.
struct Network {
    stain::Link link;
    jobject network{}, info{}, capabilities{};
};

Network active_network() {
    static std::mutex mutex;
    static Network active;
    std::lock_guard lock(mutex);
    auto link = stain::default_link();
    if (link != active.link) {
        active = {link};
        if (!link.device.empty()) {
            active.network = stain_object("android/net/Network");
            active.capabilities = stain_object("android/net/NetworkCapabilities");
            if (link.transport != stain::Transport::Unknown)
                active.info = stain_object("android/net/NetworkInfo");
        }
    }
    return active;
}

jvalue network_query(jobject obj, string_view type, string_view name,
                     string_view sig, const jvalue* args) {
    constexpr jint wifi = 1, ethernet = 9;
    constexpr jint wifi_transport = 1, ethernet_transport = 3;
    if (type == "android/net/ConnectivityManager") {
        if (name == "TYPE_WIFI") return integer(wifi);
        if (name == "TYPE_ETHERNET") return integer(ethernet);
    }
    if (type == "android/net/NetworkCapabilities") {
        if (name == "TRANSPORT_WIFI") return integer(wifi_transport);
        if (name == "TRANSPORT_ETHERNET") return integer(ethernet_transport);
    }
    const auto attempt = sig.starts_with('(') && name != "<init>" ?
        stain::join::note(stain::join::Network) : 0;
    if (type == "android/net/NetworkCapabilities" && name == "hasCapability") {
        if (attempt) stain::join::note(stain::join::Unsupported, attempt);
        return boolean(false);
    }
    if (app.trace && app.data.filename() == "smoke" && type == "android/net/ConnectivityManager" &&
        (name == "getActiveNetwork" || name == "getActiveNetworkInfo" ||
         name == "getNetworkInfo" || name == "getNetworkCapabilities")) {
        static std::once_flag notice;
        std::call_once(notice, [] { std::fputs("stain: ConnectivityManager queried\n", stderr); });
    }
    auto active = active_network();
    auto transport = active.link.transport;
    auto legacy_type = transport == stain::Transport::Wifi ? wifi :
                       transport == stain::Transport::Ethernet ? ethernet : -1;
    if (type == "android/net/ConnectivityManager") {
        if (name == "getActiveNetwork") return ref(active.network);
        if (name == "getActiveNetworkInfo") return ref(active.info);
        if (name == "getNetworkCapabilities" && args)
            return args[0].l == active.network ? ref(active.capabilities) : none;
        if (name == "getNetworkInfo" && args) {
            if (sig == "(I)Landroid/net/NetworkInfo;")
                return args[0].i == legacy_type ? ref(active.info) : none;
            if (sig == "(Landroid/net/Network;)Landroid/net/NetworkInfo;")
                return args[0].l == active.network ? ref(active.info) : none;
        }
    } else if (type == "android/net/NetworkInfo") {
        bool current = active.info && obj == active.info;
        if (name == "isConnected" || name == "isConnectedOrConnecting" || name == "isAvailable")
            return boolean(current);
        if (name == "getType") return integer(current ? legacy_type : -1);
        if (name == "getTypeName" && current)
            return ref(stain_local_string_utf(legacy_type == wifi ? "WIFI" : "ETHERNET"));
    } else if (type == "android/net/NetworkCapabilities" && name == "hasTransport" && args) {
        return boolean(active.capabilities && obj == active.capabilities &&
            ((transport == stain::Transport::Wifi && args[0].i == wifi_transport) ||
             (transport == stain::Transport::Ethernet && args[0].i == ethernet_transport)));
    }
    if (attempt) stain::join::note(stain::join::Unsupported, attempt);
    unsupported(type, name, sig);
    return none;
}

struct Box {
    const char *type, *descriptor, *unbox;
};
constexpr Box boxes[] = {
    {"java/lang/Boolean", "Z", "booleanValue"},
    {"java/lang/Byte", "B", "byteValue"},
    {"java/lang/Character", "C", "charValue"},
    {"java/lang/Short", "S", "shortValue"},
    {"java/lang/Integer", "I", "intValue"},
    {"java/lang/Long", "J", "longValue"},
    {"java/lang/Float", "F", "floatValue"},
    {"java/lang/Double", "D", "doubleValue"},
};

jvalue boxed(JNIEnv* env, jobject obj, const Box& box, const jvalue* input) {
    auto id = field(env, obj, "value", box.descriptor);
    jvalue result{};
#define PRIMITIVE(code, name, member) \
    case code: \
        if (input) env->Set##name##Field(obj, id, input->member); \
        else result.member = env->Get##name##Field(obj, id); \
        break
    switch (*box.descriptor) {
        PRIMITIVE('Z', Boolean, z);
        PRIMITIVE('B', Byte, b);
        PRIMITIVE('C', Char, c);
        PRIMITIVE('S', Short, s);
        PRIMITIVE('I', Int, i);
        PRIMITIVE('J', Long, j);
        PRIMITIVE('F', Float, f);
        PRIMITIVE('D', Double, d);
    }
#undef PRIMITIVE
    return result;
}
}  // namespace

void stain_java_config(const char* apk, const char* files, const char* libdir,
                       int width, int height) {
    app.apk = apk;
    app.files = files;
    app.lib = libdir;
    app.data = app.files.parent_path();
    // Keep the configured strings for Context, but compare resolved paths
    // against the same physical profile even when XDG_DATA_HOME is a link.
    std::error_code ec;
    app.data_root = fs::weakly_canonical(app.data, ec);
    app.resources = app.apk.parent_path() / "resources";
    stain_fmod_configure(true);
    app.focused.store(nullptr);
    stain::join::state.store({});
    // An indirect touchpad sends mouse input. Only a direct touchscreen
    // should cause the client to select the mobile controls.
    app.touchscreen = false;
    int count = 0;
    if (auto devices = SDL_GetTouchDevices(&count)) {
        for (int i = 0; i < count; ++i)
            if (SDL_GetTouchDeviceType(devices[i]) == SDL_TOUCH_DEVICE_DIRECT)
                app.touchscreen = true;
        SDL_free(devices);
    }
    stain_java_resize(width, height);
    auto trace = std::getenv("STAIN_JNI_TRACE");
    app.trace = trace && string_view(trace) == "1";
    auto name = std::getenv("STAIN_VERSION_NAME");
    app.version_name = name ? name : "";
    auto code = std::getenv("STAIN_VERSION_CODE");
    auto version = code ? string(code) : app.lib.filename().string();
    auto end = version.data() + version.size();
    auto parsed = std::from_chars(version.data(), end, app.version);
    if (parsed.ec != std::errc() || parsed.ptr != end || app.version < 0) app.version = 0;
}

bool stain_app_ready() { return stain_frame_state().phase != StainFrameState::Phase::Startup; }
bool stain_in_game() { return stain_frame_state().phase == StainFrameState::Phase::Game; }
jobject stain_java_assets() { return singleton("android/content/res/AssetManager"); }
jobject stain_java_surface() { return singleton("android/view/Surface"); }
jobject stain_java_configuration() {
    return singleton("android/content/res/Configuration");
}

void stain_java_focus(jobject activity) { app.focused.store(activity); }

void stain_java_resize(int width, int height) {
    if (width <= 0 || height <= 0) return;
    Pixels pixels{width, height};
    auto env = stain_env();
    auto obj = stain_java_configuration();
    auto m = surface_metrics(width, height);
    set_int(env, obj, "screenWidthDp", m.width_dp);
    set_int(env, obj, "screenHeightDp", m.height_dp);
    set_int(env, obj, "smallestScreenWidthDp", std::min(m.width_dp, m.height_dp));
    set_int(env, obj, "orientation", width > height ? 2 : 1);
    set_int(env, obj, "densityDpi", m.density_dpi);
    set_int(env, obj, "touchscreen", app.touchscreen ? 3 : 1);
    set_int(env, obj, "keyboard", 2);
    set_int(env, obj, "keyboardHidden", 1);
    set_int(env, obj, "hardKeyboardHidden", 1);
    set_int(env, obj, "navigation", 1);
    set_int(env, obj, "navigationHidden", 2);
    constexpr jint layout_ltr = 0x40; // SCREENLAYOUT_LAYOUTDIR_LTR for the en-US resource locale.
    set_int(env, obj, "screenLayout", layout_ltr | stain::android::screen_size_class(m.width_dp, m.height_dp));
    set_int(env, obj, "uiMode", 1);
    // Configuration.setToDefaults() uses these values for unspecified qualifiers.
    set_int(env, obj, "colorMode", 0);
    set_int(env, obj, "mcc", 0);
    set_int(env, obj, "mnc", 0);
    set_int(env, obj, "fontWeightAdjustment", std::numeric_limits<jint>::max());
    env->SetFloatField(obj, field(env, obj, "fontScale", "F"), 1.f);
    metrics(env, singleton("android/util/DisplayMetrics"), pixels, m);
    frame(env, singleton("android/graphics/Rect"), pixels);
    app.pixels.store(pixels);
}

jvalue stain_call(JNIEnv* env, jobject obj, const char* slash_class, const char* method,
                  const char* signature, const jvalue* args) {
    const string_view type(slash_class), name(method), sig(signature);
    // Exclude the mixer's blocking writes from Java adapter timings.
    jvalue result{};
    if (type.starts_with("org/fmod/") && stain_fmod_call(env, obj, type, name, sig, args, result))
        return result;
    stain::profile::Scope java_time(stain::profile::Stage::Java);
    // Reuse immutable VM handles. Runtime values and paths stay separate.
    auto fixed = [env](Literal key) {
        static std::mutex mutex;
        static std::unordered_map<string_view, jstring> strings;
        std::lock_guard lock(mutex);
        auto& handle = strings[key.value];
        if (!handle) handle = env->NewStringUTF(key.value);
        return ref(handle);
    };
    auto text = [](const string& str) { return ref(stain_local_string_utf(str.c_str())); };
    auto one = [](const char* cls) { return ref(singleton(cls)); };
    auto arg = [args](size_t index = 0) { return args ? args[index].l : nullptr; };
    if (stain_input_call(obj, method, signature, args, result)) return result;

    if (name == "getClass" && sig == "()Ljava/lang/Class;") return ref(env->GetObjectClass(obj));
    if (name == "equals" && sig == "(Ljava/lang/Object;)Z") {
        if (type == "java/lang/String" && arg() && string_view(stain_class(arg())) == type)
            return boolean(utf(env, obj) == utf(env, arg()));
        return boolean(env->IsSameObject(obj, arg()));
    }
    if (type == "java/lang/Class" && (name == "getName" || name == "getSimpleName")) {
        string cls(stain_class(obj));
        std::replace(cls.begin(), cls.end(), '/', '.');
        if (name == "getSimpleName") return text(cls.substr(cls.find_last_of(".$") + 1));
        return text(cls);
    }
    if ((type == "java/lang/ClassLoader" && (name == "loadClass" || name == "findClass")) ||
        (type == "java/lang/Class" && name == "forName")) {
        string cls = utf(env, arg());
        std::replace(cls.begin(), cls.end(), '.', '/');
        return ref(env->FindClass(cls.c_str()));
    }
    if (type == "java/lang/String") {
        auto s = static_cast<jstring>(obj);
        if (name == "getBytes" && sig == "()[B") return ref(string_bytes(env, s));
        if (name == "getBytes" && sig == "(Ljava/lang/String;)[B") {
            auto charset = utf(env, arg());
            if (!strcasecmp(charset.c_str(), "UTF-8") || !strcasecmp(charset.c_str(), "UTF8"))
                return ref(string_bytes(env, s));
            env->ThrowNew(env->FindClass(arg() ? "java/io/UnsupportedEncodingException"
                                               : "java/lang/NullPointerException"), nullptr);
            return none;
        }
        if (name == "length") return integer(env->GetStringLength(s));
        if (name == "isEmpty") return boolean(env->GetStringLength(s) == 0);
        if (name == "toString") return ref(env->NewLocalRef(obj));
    }
    if (type.starts_with("java/lang/")) {
        for (const auto& box : boxes) {
            if (type != box.type) continue;
            if (name == box.unbox) return boxed(env, obj, box, nullptr);
            if ((name == "valueOf" || name == "<init>") && args &&
                sig.size() >= 3 && sig[1] == *box.descriptor && sig[2] == ')') {
                if (name == "valueOf") obj = stain_local_object(box.type);
                boxed(env, obj, box, args);
                return name == "<init>" ? none : ref(obj);
            }
        }
    }
    if (type == "java/lang/System") {
        if (name == "currentTimeMillis") return {.j = nanos(CLOCK_REALTIME) / 1000000};
        if (name == "nanoTime") return {.j = nanos(CLOCK_MONOTONIC)};
        if (name == "getProperty") {
            auto key = utf(env, arg());
            if (key == "os.arch") return fixed(stain::android::arch);
            if (key == "os.name") return fixed("Linux");
            if (key == "file.separator") return fixed("/");
            if (key == "path.separator") return fixed(":");
            if (key == "line.separator") return fixed("\n");
            if (key == "java.io.tmpdir") return text(app.data / "cache");
            if (sig.starts_with("(Ljava/lang/String;Ljava/lang/String;)"))
                return ref(env->NewLocalRef(arg(1)));
            return none;
        }
    }
    if (type == "java/lang/Runtime") {
        if (name == "getRuntime") return one("java/lang/Runtime");
        if (name == "availableProcessors") return integer(std::max(1u, std::thread::hardware_concurrency()));
    }
    if (type == "android/os/SystemClock") {
        if (name == "uptimeMillis") return {.j = nanos(CLOCK_MONOTONIC) / 1000000};
        if (name == "uptimeNanos" && sig == "()J") return {.j = nanos(CLOCK_MONOTONIC)};
        if (name == "elapsedRealtime") return {.j = nanos(CLOCK_BOOTTIME) / 1000000};
        if (name == "elapsedRealtimeNanos") return {.j = nanos(CLOCK_BOOTTIME)};
        if (name == "currentThreadTimeMillis") return {.j = nanos(CLOCK_THREAD_CPUTIME_ID) / 1000000};
    }
    if (type == "android/os/Process") {
        if (name == "myPid") return integer(getpid());
        if (name == "myTid") return integer(gettid());
        if (name == "myUid") return integer(getuid());
        if (name == "is64Bit") return boolean(true);
    }
    if (type == "java/io/File") {
        if (name == "<init>") {
            if (sig == "(Ljava/lang/String;)V") set_path(env, obj, utf(env, arg()));
            else if (sig == "(Ljava/io/File;Ljava/lang/String;)V")
                set_path(env, obj, path_of(env, arg()) / fs::path(utf(env, arg(1))).relative_path());
            else if (sig == "(Ljava/lang/String;Ljava/lang/String;)V")
                set_path(env, obj, fs::path(utf(env, arg())) / fs::path(utf(env, arg(1))).relative_path());
            else unsupported(type, name, sig);
            return none;
        }
        if (name == "path") return none; // Uninitialized field, e.g. AllocObject.
        auto path = path_of(env, obj);
        if (name == "getPath" || name == "toString") return text(path);
        if (name == "getName") return text(path.filename());
        if (name == "getParentFile") return file(env, path.parent_path());
        if (name == "getParent") return path.has_parent_path() ? text(path.parent_path()) : none;
        if (name == "isAbsolute") return boolean(path.is_absolute());
        if (path.is_relative()) path = app.files / path;
        if (name == "getAbsolutePath") return text(path);
        if (name == "getAbsoluteFile") return file(env, path);
        const bool resource = within(path, app.resources);
        std::error_code ec;
        path = fs::weakly_canonical(path, ec);
        if (ec) return none;
        if (resource) {
            // Only the directory tree is on disk. Assets stay in the APK.
            if (!within(path, app.resources) || !fs::is_directory(path, ec)) return none;
            if (name == "exists" || name == "isDirectory") return boolean(true);
            if (name != "getCanonicalPath" && name != "getCanonicalFile") return none;
        } else if (path != app.apk && path != app.lib && !within(path, app.data_root)) return none;
        if (name == "getCanonicalPath") return text(path);
        if (name == "getCanonicalFile") return file(env, path);
        if (name == "exists") return boolean(fs::exists(path, ec));
        if (name == "isFile") return boolean(fs::is_regular_file(path, ec));
        if (name == "isDirectory") return boolean(fs::is_directory(path, ec));
        if (name == "length") {
            auto size = fs::file_size(path, ec);
            return {.j = ec ? 0 : static_cast<jlong>(size)};
        }
    }
    if (type == "android/net/ConnectivityManager" || type == "android/net/NetworkCapabilities" ||
        type == "android/net/NetworkInfo") return network_query(obj, type, name, sig, args);
    if (type == "android/content/Context" || type == "android/content/ContextWrapper" ||
        type == "android/app/Application" || type.ends_with("Activity")) {
        if (name == "hasWindowFocus" && sig == "()Z" && type.ends_with("Activity"))
            return boolean(obj && obj == app.focused.load());
        for (const auto& service : services)
            if (name == service.constant) return fixed(service.key);
        if (name == "getSystemService") {
            if (!arg()) return none;
            bool by_class = sig.starts_with("(Ljava/lang/Class;)");
            string key = by_class ? stain_class(arg()) : utf(env, arg());
            for (const auto& s : services)
                if (key == (by_class ? s.type : s.key.value)) return one(s.type);
            return none;
        }
        if (name == "getApplicationContext" || name == "getApplication") return one("android/app/Application");
        if (name == "getPackageName") return fixed(package);
        if (name == "getPackageCodePath" || name == "getPackageResourcePath") return text(app.apk);
        if (name == "getAssets") return ref(stain_java_assets());
        if (name == "getResources") return one("android/content/res/Resources");
        if (name == "getPackageManager") return one("android/content/pm/PackageManager");
        if (name == "getApplicationInfo") return one("android/content/pm/ApplicationInfo");
        if (name == "getWindowManager") return one("android/view/WindowManager");
        if (name == "getWindow") return one("android/view/Window");
        if (name == "getDisplay") return one("android/view/Display");
        if (name == "getDisplayMetrics" && sig == "()Landroid/util/DisplayMetrics;")
            return one("android/util/DisplayMetrics");
        if (name == "getDataDir") return file(env, app.data);
        if (name == "getFilesDir") return directory(env, app.files);
        if (name == "getCacheDir") return directory(env, app.data / "cache");
        if (name == "getCodeCacheDir") return directory(env, app.data / "code_cache");
        if (name == "getNoBackupFilesDir") return directory(env, app.data / "no_backup");
        if (name == "getObbDir") return directory(env, app.data / "external/obb");
        if (name == "getExternalCacheDir") return directory(env, app.data / "external/cache");
        if (name == "getExternalFilesDir") {
            auto path = app.data / "external/files";
            auto folder = utf(env, arg());
            if (folder.empty()) return directory(env, path);
            return leaf_name(folder) ? directory(env, path / folder) : none;
        }
        if (name == "getDir" || name == "getFileStreamPath") {
            auto leaf = utf(env, arg());
            if (!leaf_name(leaf)) return none;
            return name == "getDir" ? directory(env, app.data / ("app_" + leaf)) : file(env, app.files / leaf);
        }
        if (name == "checkSelfPermission" || name == "checkCallingOrSelfPermission") return integer(-1);
    }
    if (name == "getClassLoader" && sig == "()Ljava/lang/ClassLoader;") return one("java/lang/ClassLoader");
    if (type == "android/content/pm/PackageManager" && name == "getResourcesForApplication") {
        if (sig == "(Ljava/lang/String;)Landroid/content/res/Resources;") {
            if (utf(env, arg()) == package) return one("android/content/res/Resources");
        } else if (sig == "(Landroid/content/pm/ApplicationInfo;)Landroid/content/res/Resources;") {
            if (arg() == singleton("android/content/pm/ApplicationInfo")) return one("android/content/res/Resources");
        } else {
            unsupported(type, name, sig);
            return none;
        }
        env->ThrowNew(env->FindClass("android/content/pm/PackageManager$NameNotFoundException"), nullptr);
        return none;
    }
    if (type == "android/content/pm/PackageManager" && sig.starts_with("(Ljava/lang/String;")) {
        if (utf(env, arg()) != package) return none;
        if (name == "getPackageInfo") return one("android/content/pm/PackageInfo");
        if (name == "getApplicationInfo") return one("android/content/pm/ApplicationInfo");
    }
    if (type == "android/content/pm/PackageInfo") {
        if (name == "packageName") return fixed(package);
        if (name == "versionName") return app.version_name.empty() ? none : text(app.version_name);
        if (name == "versionCode") return integer(app.version);
        if (name == "getLongVersionCode") return {.j = app.version};
        if (name == "applicationInfo") return one("android/content/pm/ApplicationInfo");
    }
    if (type == "android/content/pm/ApplicationInfo") {
        if (name == "packageName") return fixed(package);
        if (name == "dataDir") return text(app.data);
        if (name == "sourceDir" || name == "publicSourceDir") return text(app.apk);
        if (name == "nativeLibraryDir") return text(app.lib);
        if (name == "uid") return integer(getuid());
    }
    if (type == "android/content/res/Resources") {
        if (name == "getSystem") return one("android/content/res/Resources");
        if (name == "getAssets") return ref(stain_java_assets());
        if (name == "getConfiguration") return ref(stain_java_configuration());
        if (name == "getDisplayMetrics") return one("android/util/DisplayMetrics");
    }
    if (type == "android/content/res/Configuration" && name == "getLayoutDirection" && sig == "()I") {
        constexpr jint direction_mask = 0xc0, layout_rtl = 0x80;
        return integer((get_int(env, obj, "screenLayout") & direction_mask) == layout_rtl ? 1 : 0);
    }
    // Match the single en_US resource locale exposed by AConfiguration.
    if (type == "android/content/res/Configuration" && obj == stain_java_configuration()) {
        if (name == "getLocales" && sig == "()Landroid/os/LocaleList;") return one("android/os/LocaleList");
        if (name == "locale" && sig == "Ljava/util/Locale;") return one("java/util/Locale");
    }
    if (type == "android/os/LocaleList") {
        if ((name == "getDefault" || name == "getAdjustedDefault") && sig == "()Landroid/os/LocaleList;")
            return one("android/os/LocaleList");
        if (obj == singleton("android/os/LocaleList")) {
            if (name == "size" && sig == "()I") return integer(1);
            if (name == "isEmpty" && sig == "()Z") return boolean(false);
            if (name == "get" && sig == "(I)Ljava/util/Locale;" && args)
                return args[0].i == 0 ? one("java/util/Locale") : none;
            if (name == "toLanguageTags" && sig == "()Ljava/lang/String;") return ref(resource_locale(env).tag);
        }
    }
    if (type == "java/util/Locale") {
        if (name == "getDefault" && sig == "()Ljava/util/Locale;") return one("java/util/Locale");
        if (obj == singleton("java/util/Locale") && sig == "()Ljava/lang/String;") {
            const auto& locale = resource_locale(env);
            if (name == "getLanguage") return ref(locale.language);
            if (name == "getCountry") return ref(locale.country);
            if (name == "getScript" || name == "getVariant") return ref(locale.empty);
            if (name == "toString") return ref(locale.name);
            if (name == "toLanguageTag") return ref(locale.tag);
        }
    }
    if (type == "android/view/WindowManager" && name == "getDefaultDisplay")
        return one("android/view/Display");
    if (type == "android/view/WindowManager" && name == "getCurrentWindowMetrics") {
        // Capture the pair together, independently of the live SurfaceHolder frame.
        auto pixels = app.pixels.load();
        auto snapshot = stain_local_object("android/view/WindowMetrics");
        set_int(env, snapshot, "width", pixels.width);
        set_int(env, snapshot, "height", pixels.height);
        return ref(snapshot);
    }
    if (type == "android/view/WindowMetrics") {
        if (name == "getBounds") {
            auto rect = stain_local_object("android/graphics/Rect");
            frame(env, rect, {get_int(env, obj, "width"), get_int(env, obj, "height")});
            return ref(rect);
        }
        if (name == "getDensity") return {.f = surface_metrics().density};
    }
    if (type == "android/view/SurfaceView" && name == "getHolder")
        return one("android/view/SurfaceHolder");
    if (type == "android/view/SurfaceHolder") {
        if (name == "getSurface") return ref(stain_java_surface());
        if (name == "getSurfaceFrame") return one("android/graphics/Rect");
    }
    if (type == "android/graphics/Rect" && (name == "width" || name == "height")) {
        return integer(name == "width" ? get_int(env, obj, "right") - get_int(env, obj, "left")
                                       : get_int(env, obj, "bottom") - get_int(env, obj, "top"));
    }
    if (type == "android/hardware/display/DisplayManager" && name == "getDisplay" && args)
        return args[0].i == 0 ? one("android/view/Display") : none;
    if (type == "android/view/Window" && name == "getDecorView") return one("android/view/View");
    if (type == "android/view/View" && name == "hasWindowFocus" && sig == "()Z")
        return boolean(obj == singleton("android/view/View") && app.focused.load());
    if (type == "android/view/Display" && name == "getRefreshRate" && sig == "()F")
        return {.f = stain_refresh_rate()};
    if (type == "android/view/Display" || type == "android/view/View" ||
        type == "android/view/SurfaceView" || type == "android/view/Surface") {
        auto pixels = app.pixels.load();
        if (name == "getWidth" || name == "getMeasuredWidth") return integer(pixels.width);
        if (name == "getHeight" || name == "getMeasuredHeight") return integer(pixels.height);
        if (name == "getDisplayId" || name == "getRotation") return integer(0);
        if (name == "getDisplay") return one("android/view/Display");
        if (name == "getMetrics" || name == "getRealMetrics") {
            metrics(env, arg(), pixels, surface_metrics(pixels.width, pixels.height));
            return none;
        }
        if (sig == "(Landroid/graphics/Rect;)V" && arg() &&
            (name == "getWindowVisibleDisplayFrame" || (type == "android/view/Display" && name == "getRectSize"))) {
            frame(env, arg(), pixels);
            return none;
        }
        if ((name == "getSize" || name == "getRealSize") && arg()) {
            set_int(env, arg(), "x", pixels.width);
            set_int(env, arg(), "y", pixels.height);
            return none;
        }
    }
    if (type == "android/os/Build$VERSION") {
        if (name == "SDK_INT") return integer(stain::android::sdk);
        if (name == "SDK") return fixed(stain::android::sdk_text);
        if (name == "RELEASE") return fixed(stain::android::release);
    }
    if (type == "android/os/Build") {
        if (name == "CPU_ABI") return fixed(stain::android::abi);
        if (name == "CPU_ABI2") return fixed(""); // A single supported ABI has no secondary name.
        if (name == "MODEL" || name == "DEVICE") return fixed(stain::android::device);
        if (name == "BRAND" || name == "MANUFACTURER" || name == "PRODUCT") return fixed("Stain");
        if (name == "SUPPORTED_ABIS" || name == "SUPPORTED_64_BIT_ABIS")
            return ref(env->NewObjectArray(1, env->FindClass("java/lang/String"), fixed(stain::android::abi).l));
        if (name == "SUPPORTED_32_BIT_ABIS")
            return ref(env->NewObjectArray(0, env->FindClass("java/lang/String"), nullptr));
    }
    // Both sign-in during play and a restored session update these answers.
    if (type == "com/roblox/engine/jni/user/NativeUserJavaInterface") {
        auto user = stain::session::user();
        if (name == "getUserId" && sig == "()J") return {.j = user.id};
        if (name == "getIsUnder13" && sig == "()Z") return boolean(user.under13);
        if (name == "getMembershipType" && sig == "()I") return integer(user.membership);
        if (name == "getHasRobloxSubscription" && sig == "()Z") return boolean(user.subscribed);
        if (sig == "()Ljava/lang/String;") {
            if (name == "getUsername") return text(user.username);
            if (name == "getDisplayName") return text(user.display_name);
            if (name == "getPlatformName") return fixed("Android");
            return ref(resource_locale(env).empty);
        }
    }
    if (type == "com/roblox/engine/jni/autovalue/StartAppParams" ||
        type == "com/roblox/engine/jni/autovalue/StartGameParams") {
        auto user = stain::session::user();
        if (name == "username") return text(user.username);
        if (name == "appUserId" || name == "userId") return {.j = user.id};
        if (name == "isUnder13") return boolean(user.under13);
        if (name == "membershipType") return integer(user.membership);
    }
    // Use the resource locale when no app or experience preference is available.
    if (type == "com/roblox/engine/jni/locale/NativeLocaleJavaInterface" && sig == "()Ljava/lang/String;" &&
        (name == "getLocale" || name == "getRobloxLocale" || name == "getGameLocale"))
        return ref(resource_locale(env).name);
    if (type == "com/roblox/universalapp/logging/LoggingProtocol" && name=="getProcessTimestamp") {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC,&ts);
        return {.j=ts.tv_sec*1000+ts.tv_nsec/1000000};
    }
    if ((type == "com/roblox/universalapp/messagebus/RawCallback" ||
         type == "com/roblox/universalapp/messagebus/Connection") &&
        stain::web::callback(env, obj, method, signature, args)) return none;
    const bool gl = type == "com/roblox/engine/jni/NativeGLJavaInterface";
    const bool helper = type == "com/roblox/client/startup/NativeHelper";
    if (gl && name == "onDataModelNotificationCallback" &&
        sig == "(Ljava/lang/String;Ljava/lang/String;)V") {
        auto event = utf(env, arg());
        if (event == "DID_LOG_OUT" || event == "LUA_UNAUTHORIZED_LOG_OUT")
            stain::session::logout();
        if (event == "DID_LOG_IN" || event == "DID_SIGN_UP" || event == "DID_SWITCH_ACCOUNT")
            stain::session::login(login_data(env, arg(1)), event == "DID_SWITCH_ACCOUNT");
        return none;
    }
    if (gl && name == "getDeviceStaticParams")
        return one("com/roblox/engine/jni/model/DeviceStaticParams");
    // The player leaves the focused field blank for the Android editor.
    // These constructor versions share their first five floats and input type.
    static constexpr const char* geometry[] = {"x", "y", "width", "height", "fontSize"};
    if (type == "com/roblox/engine/jni/model/NativeTextBoxInfo" && name == "<init>" && args &&
        (sig == "(FFFFFZIIIIIIZZ)V" || sig == "(FFFFFZIIIIIIZZZ)V" ||
         sig == "(FFFFFZIIIIIIZZZFFFF)V")) {
        for (size_t i = 0; i < std::size(geometry); ++i)
            env->SetFloatField(obj, field(env, obj, geometry[i], "F"), args[i].f);
        set_int(env, obj, "inputType", args[10].i);
        set_int(env, obj, "hasLayout", 1);
        return none;
    }
    // Both Java entry points use the same editor. A zero text box ID is valid.
    if ((gl && name == "showKeyboard") || (helper && name == "gameActivity_showKeyboard")) {
        if (sig == "(JZ[BLcom/roblox/engine/jni/model/NativeTextBoxInfo;)V" && args) {
            auto info = args[3].l;
            StainTextBox box;
            if (info && get_int(env, info, "hasLayout") == 1) {
                auto metric = [&](size_t n) {
                    return env->GetFloatField(info, field(env, info, geometry[n], "F"));
                };
                box = {metric(0), metric(1), metric(2), metric(3), metric(4),
                       stain_in_game() && get_int(env, info, "inputType") == 0};
                // A zero-size transfer field can arrive before hideKeyboard.
                // It must not steal the next gameplay press if hide is delayed.
                if (box.width == 0 && box.height == 0) {
                    stain_ime_blur();
                    return none;
                }
                if (!(box.x >= 0 && box.x < 32768 && box.y >= 0 && box.y < 32768 &&
                      box.width > 0 && box.width <= 32768 && box.height > 0 && box.height <= 32768 &&
                      box.font > 0 && box.font <= 2048))
                    box = {};
            }
            stain_ime_focus(env, args[0].j, static_cast<jbyteArray>(args[2].l), box);
            return none;
        }
    }
    if (sig == "()V" && ((gl && name == "hideKeyboard") ||
                        (helper && name == "gameActivity_hideKeyboard"))) {
        stain_ime_blur();
        return none;
    }
    if (type == "com/roblox/client/startup/MainGameActivity") {
        if (name == "syncCookiesFromEngine" && sig == "()V") {
            stain::session::changed();
            return none;
        }
        if (name == "getNativeHelper") return one("com/roblox/client/startup/NativeHelper");
        if (name == "bootstrapTheApp") {
            stain_activity_bootstrap();
            return none;
        }
    }
    using Phase = StainFrameState::Phase;
    // The menu loads place zero, sometimes while a join is pending.
    // Only a positive place can confirm a pending public server selection.
    if (sig == "(J)V" && ((helper && name == "gameActivity_onGameLoaded") ||
                         (gl && name == "gameLoadedCallback"))) {
        if (!args || args[0].j <= 0) return none;
        std::lock_guard guard(experience_events);
        auto state = stain::join::state.load();
        const auto attempt = state.attempt;
        while (state.phase == Phase::Joining && state.attempt == attempt) {
            if (stain::join::transition(state, {Phase::Game, state.flags, attempt})) {
                stain::rejoin::loaded(attempt, args[0].j);
                break;
            }
        }
        return none;
    }
    const bool failed = gl && name == "exitGameWithError" && sig == "(I)V";
    if (failed || (helper && name == "gameActivity_onExperienceStop" && sig == "(D)V") ||
        (gl && name == "gameDidLeave" && sig == "()V")) {
        std::unique_lock guard(experience_events);
        auto state = stain::join::state.load();
        const auto attempt = state.attempt;
        const auto result = failed ? Phase::Failed : Phase::Left;
        while (state.phase == Phase::Joining || state.phase == Phase::Game ||
               (failed && state.phase == Phase::Left)) {
            if (stain::join::transition(state, {result, state.flags, attempt})) {
                stain::rejoin::stopped(attempt);
                guard.unlock();
                stain_ime_blur();
                break;
            }
            if (state.attempt != attempt) break;
        }
        return none;
    }
    if (helper) {
        if ((name == "gameActivity_onDidLogInReceived" || name == "gameActivity_onDidSignUp") &&
            sig == "(Ljava/lang/String;)V") {
            stain::session::login(login_data(env, arg()));
            return none;
        }
        if ((name == "gameActivity_onDidLogOutReceived" || name == "gameActivity_onDidSwitchAccountReceived") &&
            sig == "()V") {
            stain::session::logout();
            return none;
        }
        if (name == "gameActivity_onAppReady" && sig == "(Ljava/lang/String;)V") {
            StainFrameState startup{};
            stain::join::state.compare_exchange_strong(startup, {Phase::Menu});
            return none;
        }
        if (name == "gameActivity_onExperienceStart" && sig == "()V") {
            std::unique_lock guard(experience_events);
            auto state = stain::join::state.load();
            while (state.phase != Phase::Startup) {
                if (stain::join::transition(state, {Phase::Joining, 0, state.attempt + 1})) {
                    stain::rejoin::started(state.attempt + 1);
                    guard.unlock();
                    // The previous screen can disappear without hiding its editor.
                    stain_ime_blur();
                    break;
                }
            }
            return none;
        }
        if (name == "gameActivity_onFlagsLoaded") { stain_activity_flags_loaded(); return none; }
        if (name == "gameActivity_onFlagsFailed") {
            stain_activity_flags_failed();
            return none;
        }
        if (name == "gameActivity_onEngineInitialized") {
            stain_activity_engine_ready();
            return none;
        }
        if (name == "gameActivity_getShellFlagKeys")
            return ref(env->NewObjectArray(0, env->FindClass("java/lang/String"), nullptr));
    }
    if (type == "com/roblox/engine/jni/autovalue/InitParams" ||
        type == "com/roblox/engine/jni/autovalue/StartAppParams") {
        if (name == "deviceParams") return one("com/roblox/engine/jni/model/DeviceParams");
        if (name == "platformParams") return one("com/roblox/engine/jni/model/PlatformParams");
        if (name == "surface") return ref(stain_java_surface());
        if (name == "baseURL") return fixed("https://www.roblox.com/");
        if (name == "userAgent") return text("RobloxApp/" + app.version_name + "(GlobalDist; Stain)");
        if (name == "buildVariant") return fixed("release");
        if (name == "appStarterPlace" ||
            name == "appStarterScript" || name == "selectedTheme") return ref(resource_locale(env).empty);
        if (name == "isTablet" || name == "isVrDevice" || name == "isPotato" ||
            name == "pioneerPlaceId" || name == "vrContext") return none;
    }
    if (type == "com/roblox/engine/jni/model/PlatformParams") {
        if (name == "assetFolderPath") return text(app.apk.parent_path() / "resources/content/");
        if (name == "dpiScale") return {.f = surface_metrics().density};
        if (name == "isKeyboardDevice" || name == "isMouseDevice") return boolean(true);
        if (name == "isTouchDevice") return boolean(app.touchscreen);
        if (name == "viewportWidthMm") return integer(millimeters(app.pixels.load().width));
        if (name == "viewportHeightMm") return integer(millimeters(app.pixels.load().height));
    }
    if (type == "com/roblox/engine/jni/model/DeviceParams" ||
        type == "com/roblox/engine/jni/model/DeviceStaticParams") {
        if (name == "osVersion") return fixed(stain::android::sdk_text);
        if (name == "appVersion") return text(app.version_name);
        if (name == "country") return ref(resource_locale(env).country);
        if (name == "manufacturer") return fixed("Stain");
        if (name == "socModel") return fixed(stain::android::arch);
        if (name == "cpu64Bit") return boolean(true);
        if (name == "networkType") {
            auto transport = stain::default_link().transport;
            if (transport == stain::Transport::Wifi) return fixed("wifi");
            if (transport == stain::Transport::Ethernet) return fixed("ethernet");
            return ref(resource_locale(env).empty);
        }
        if (name == "appBuildVariant") return fixed("release");
        auto pixels = app.pixels.load();
        if (name == "displayResolution")
            return text(std::to_string(pixels.width) + "x" + std::to_string(pixels.height));
        if (name == "displayPhysicalWidthPixels") return integer(pixels.width);
        if (name == "displayPhysicalHeightPixels") return integer(pixels.height);
        if (name == "memoryClass" || name == "largeMemoryClass") return integer(512);
        if (name.starts_with("lowMemoryKiller")) return none;
        if (name == "deviceName") return fixed(stain::android::device);
        if (name == "deviceSku" || name == "testDeviceName") return ref(resource_locale(env).empty);
        if (name == "deviceTotalMemoryMB" || name == "isLowRamDevice") {
            auto pages = sysconf(_SC_PHYS_PAGES);
            auto size = sysconf(_SC_PAGESIZE);
            long mb = pages > 0 && size > 0 ? pages * size / (1024 * 1024) : 0;
            return name == "deviceTotalMemoryMB" ? integer(mb) : boolean(mb < 2048);
        }
    }
    if (name != "<init>" || sig != "()V") unsupported(type, name, sig);
    if (type.starts_with("com/roblox/") && (sig=="Ljava/lang/String;" || sig.ends_with(")Ljava/lang/String;"))) return ref(resource_locale(env).empty);
    return none;
}
