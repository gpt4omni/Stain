#include "web_bus.h"

#include "jni_vm.h"
#include "loader.h"
#include "rejoin.h"

#include <glib.h>
#include <json-c/json.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <type_traits>
#include <utility>

namespace stain::web {
namespace {
constexpr char protocol[] = "com/roblox/protocols/webview/WebViewProtocol";
constexpr char bus[] = "com/roblox/universalapp/messagebus/MessageBus";
constexpr char listener[] = "com/roblox/universalapp/messagebus/RawCallback";
constexpr char connection[] = "com/roblox/universalapp/messagebus/Connection";
using Getter = jstring (*)(JNIEnv*, jclass);
using MessageId = jstring (*)(JNIEnv*, jclass, jstring, jstring);
using Subscribe = jobject (*)(JNIEnv*, jclass, jstring, jobject, jboolean);
using Publish = void (*)(JNIEnv*, jclass, jstring, jstring);
using String = std::unique_ptr<std::remove_pointer_t<jstring>, decltype(&stain_release_string)>;

// Only the activity thread enters the native bus. The two receivers and
// the URL key are shared with guest threads. Never lock across a native call.
struct Engine {
    bool tried{};
    jclass type{};
    Publish publish{};
    jstring closed{};
    jobject opened{}, dismissed{};
} engine;
std::mutex mutex;
struct Listeners {
    jobject open{}, close{};
    std::string key;
} listeners;

template<class T> T lookup(void* handle, std::string_view cls, std::string_view method) {
    // The eight fixed class/method pairs fit on the stack. Leave room for
    // the separator and the terminating zero in the initialized tail.
    char name[128] = "Java_";
    constexpr size_t prefix = sizeof("Java_") - 1;
    if (prefix + cls.size() + 1 + method.size() >= sizeof(name)) return nullptr;
    auto out = std::replace_copy(cls.begin(), cls.end(), name + prefix, '/', '_');
    *out++ = '_';
    std::copy(method.begin(), method.end(), out);
    return reinterpret_cast<T>(stain_symbol(handle, name));
}

bool failed(JNIEnv* env) {
    if (!env->ExceptionCheck()) return false;
    env->ExceptionClear();
    return true;
}

// JNI's modified UTF-8 would corrupt supplementary characters, including
// emoji in a title elsewhere in the same JSON object.
std::string utf8(JNIEnv* env, jstring value, int limit) {
    auto length = value ? env->GetStringLength(value) : 0;
    if (length <= 0 || length > limit) return {};
    // Equal byte and UTF-16 lengths imply non-NUL ASCII. Read that directly
    // without materializing a second, wide buffer for the lifetime of value.
    if (env->GetStringUTFLength(value) == length) {
        std::string text(length, '\0');
        env->GetStringUTFRegion(value, 0, length, text.data());
        return text;
    }
    auto chars = env->GetStringChars(value, nullptr);
    if (!chars) return {};
    glong read{}, bytes{};
    g_autofree auto text = g_utf16_to_utf8(chars, length, &read, &bytes, nullptr);
    env->ReleaseStringChars(value, chars);
    if (!text || read != length || bytes > limit) return {};
    return std::string(text, bytes);
}

std::string address(JNIEnv* env, jstring message, const char* key) {
    auto text = utf8(env, message, 128 * 1024);
    if (text.empty()) return {};
    std::unique_ptr<json_tokener, decltype(&json_tokener_free)> parser(json_tokener_new_ex(16), json_tokener_free);
    if (!parser) return {};
    json_tokener_set_flags(parser.get(), JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    std::unique_ptr<json_object, decltype(&json_object_put)> root(
        json_tokener_parse_ex(parser.get(), text.data(), int(text.size())), json_object_put);
    if (!json_object_is_type(root.get(), json_type_object)) return {};
    auto url = json_object_object_get(root.get(), key);
    if (!json_object_is_type(url, json_type_string)) return {};
    auto size = json_object_get_string_len(url);
    if (size <= 0 || size > 16 * 1024) return {};
    std::string result(json_object_get_string(url), size);
    if (std::any_of(result.begin(), result.end(), [](unsigned char c) { return c < 32 || c == 127; }))
        return {};
    return result;
}

bool subscribe(JNIEnv* env, void* handle) {
    auto join = lookup<MessageId>(handle, bus, "getMessageId");
    auto listen = lookup<Subscribe>(handle, bus, "doSubscribeRaw");
    auto send = lookup<Publish>(handle, bus, "publishRaw");
    if (!join || !listen || !send) return false;
    auto cls = env->FindClass(protocol);
    auto type = env->FindClass(bus);
    auto get = [&](const char* name) {
        auto fn = lookup<Getter>(handle, protocol, name);
        String value(fn ? fn(env, cls) : nullptr, stain_release_string);
        if (failed(env) || !value || !env->GetStringLength(value.get())) value.reset();
        return value;
    };
    auto name = get("getProtocolName");
    auto key = utf8(env, get("getUrlKey").get(), 256);
    if (!name || key.empty()) return false;
    auto message_id = [&](const char* getter) {
        auto method = get(getter);
        String id(method ? join(env, type, name.get(), method.get()) : nullptr, stain_release_string);
        if (failed(env) || !id || !env->GetStringLength(id.get())) id.reset();
        return id;
    };
    auto open = message_id("getOpenWindowId");
    auto closed = message_id("getHandleWindowCloseId");
    if (!open || !closed) return false;
    auto close = message_id("getCloseWindowId");

    // Install both receivers first. doSubscribeRaw can call run immediately.
    // Ordinary host objects have stable identities, even after shutdown.
    auto show = stain_object(listener);
    auto hide = close ? stain_object(listener) : nullptr;
    {
        std::lock_guard lock(mutex);
        listeners = {show, hide, std::move(key)};
    }
    engine.type = type;
    engine.publish = send;
    engine.closed = closed.release();
    auto bind = [&](jstring id, jobject receiver) -> jobject {
        auto result = listen(env, type, id, receiver, JNI_FALSE);
        return failed(env) || !result ? nullptr : env->NewGlobalRef(result);
    };
    engine.opened = bind(open.get(), show);
    if (!engine.opened) return false;
    if (close) {
        engine.dismissed = bind(close.get(), hide);
        if (!engine.dismissed) {
            std::lock_guard lock(mutex);
            listeners.close = nullptr;
        }
    }
    return true;
}
} // namespace

void arm(JNIEnv* env, void* handle) {
    if (!env || !handle || engine.tried || env->ExceptionCheck()) return;
    engine.tried = true;
    if (!subscribe(env, handle)) {
        shutdown_bus();
        engine.tried = true;
        std::fputs("stain: web windows unavailable in this client.\n", stderr);
    }
}

bool callback(JNIEnv* env, jobject receiver, const char* method, const char* signature, const jvalue* args) {
    if (!env || !receiver || !method || !signature) return false;
    using namespace std::literals;
    if (method == "<init>"sv && signature == "(J)V"sv && args &&
        std::string_view(stain_class(receiver)) == connection) {
        auto ptr = env->GetFieldID(env->GetObjectClass(receiver), "ptr", "J");
        env->SetLongField(receiver, ptr, args[0].j);
        return true;
    }
    if (method != "run"sv || signature != "(Ljava/lang/String;)V"sv) return false;
    std::lock_guard lock(mutex);
    if (receiver == listeners.open)
        request(address(env, args ? static_cast<jstring>(args[0].l) : nullptr, listeners.key.c_str()));
    else if (receiver == listeners.close)
        dismiss();
    else return false;
    return true;
}

void report_closed(JNIEnv* env) {
    if (!env || !engine.closed || env->ExceptionCheck()) return;
    String payload(env->NewStringUTF("{}"), stain_release_string);
    engine.publish(env, engine.type, engine.closed, payload.get());
    if (failed(env)) std::fputs("stain: failed to report web window closure.\n", stderr);
}

bool join_server(JNIEnv* env, std::string_view selection) {
    // Only accept a place followed by a specific server. The child cannot
    // choose a protocol, publish arbitrary messages or select another URL.
    if (!env || !engine.closed || env->ExceptionCheck() || selection.size() > 1024 ||
        !selection.starts_with("placeId=")) return false;
    auto parts = selection.substr(8);
    auto place = parts.substr(0, parts.find('&'));
    if (place.empty() || place.front() == '0' || place.size() > 19 ||
        place.find_first_not_of("0123456789") != std::string_view::npos) return false;
    parts.remove_prefix(place.size());
    unsigned seen = 0;
    while (!parts.empty()) {
        parts.remove_prefix(1);
        auto item = parts.substr(0, parts.find('&'));
        auto delim = item.find('=');
        if (delim == std::string_view::npos) return false;
        auto key = item.substr(0, delim);
        auto value = item.substr(delim + 1);
        unsigned field = key == "gameInstanceId" ? 1 : key == "accessCode" ? 2 :
                         key == "linkCode" ? 4 : key == "reservedServerAccessCode" ? 8 : 0;
        if (!field || (seen & field) || value.empty() || value.size() > 256 ||
            !std::all_of(value.begin(), value.end(), [](unsigned char c) {
                return g_ascii_isalnum(c) || c == '-' || c == '_';
            })) return false;
        seen |= field;
        parts.remove_prefix(item.size());
    }
    if (!seen) return false;
    // Reserve before copying a private selection. Zero the sole buffer below.
    constexpr std::string_view prefix = R"({"url":"roblox://experiences/start?)";
    std::string data;
    data.reserve(prefix.size() + selection.size() + 2);
    data.append(prefix).append(selection).append(R"("})");
    String message(env->NewStringUTF("Linking.detectURL"), stain_release_string);
    String payload(env->NewStringUTF(data.c_str()), stain_release_string);
    explicit_bzero(data.data(), data.size());
    if (failed(env) || !message || !payload) return false;
    // A successful publication alone does not mean that a place loaded.
    // The start and load callbacks may arrive before publish returns.
    rejoin::requested(selection);
    engine.publish(env, engine.type, message.get(), payload.get());
    const bool sent = !failed(env);
    rejoin::published(sent);
    return sent;
}

void shutdown_bus() {
    {
        std::lock_guard lock(mutex);
        listeners = {};
    }
    if (engine.opened) stain_env()->DeleteGlobalRef(engine.opened);
    if (engine.dismissed) stain_env()->DeleteGlobalRef(engine.dismissed);
    stain_release_string(engine.closed);
    engine = {};
}
} // namespace stain::web
