// Exercise the web protocol through the real JNI tables, without an APK or browser.
#include "web_bus.h"
#include "jni_vm.h"
#include "loader.h"

#include <cassert>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
using std::string_view;
constexpr char bus[] = "com/roblox/universalapp/messagebus/MessageBus";
constexpr char raw[] = "com/roblox/universalapp/messagebus/RawCallback";
constexpr char connection[] = "com/roblox/universalapp/messagebus/Connection";
constexpr char message[] = R"({"title":"🌕","url":"ignored","target":"https:\/\/example.invalid\/servers?a=1\u0026b=2"})";

int library;
jobject open_cb, close_cb;
std::vector<std::string> requests;
int dismissals, reports;
std::string join_message;
string_view missing, fail_subscription;
bool fail_id, fail_report, immediate;

std::string text(JNIEnv* env, jstring s) {
    assert(s);
    auto p = env->GetStringUTFChars(s, nullptr);
    assert(p);
    std::string value(p);
    env->ReleaseStringUTFChars(s, p);
    return value;
}

void deliver(jobject receiver, const char* data) {
    auto env = stain_env();
    auto method = env->GetMethodID(env->GetObjectClass(receiver), "run", "(Ljava/lang/String;)V");
    auto payload = data ? env->NewStringUTF(data) : nullptr;
    env->CallVoidMethod(receiver, method, payload);
    stain_release_string(payload);
    assert(!env->ExceptionCheck());
}

// Use a different vocabulary and opaque bus IDs to catch hardcoded names.
template<unsigned i> jstring getter(JNIEnv* env, jclass cls) {
    assert(cls == env->FindClass("com/roblox/protocols/webview/WebViewProtocol"));
    constexpr const char* values[] = {"TestProtocol", "show", "hide", "done", "target"};
    return env->NewStringUTF(values[i]);
}

void raise_error(JNIEnv* env) {
    env->ThrowNew(env->FindClass("java/lang/IllegalStateException"), "synthetic failure");
}

jstring message_id(JNIEnv* env, jclass cls, jstring protocol, jstring action) {
    assert(cls == env->FindClass(bus) && text(env, protocol) == "TestProtocol");
    if (fail_id) {
        raise_error(env);
        return nullptr;
    }
    auto name = text(env, action);
    if (name == "show") return env->NewStringUTF("id1");
    if (name == "hide") return env->NewStringUTF("id2");
    assert(name == "done");
    return env->NewStringUTF("id3");
}

jobject subscribe(JNIEnv* env, jclass cls, jstring id, jobject receiver, jboolean replay) {
    assert(cls == env->FindClass(bus) && !replay);
    assert(receiver && env->GetObjectClass(receiver) == env->FindClass(raw));
    auto key = text(env, id);
    assert(key == "id1" || key == "id2");
    auto& slot = key == "id1" ? open_cb : close_cb;
    assert(!slot);
    slot = receiver;
    if (fail_subscription == key) {
        raise_error(env);
        return nullptr;
    }
    if (immediate && receiver == open_cb) deliver(receiver, message);
    auto c = env->FindClass(connection);
    jlong ptr = key == "id1" ? 0x100000011LL : 0x100000022LL;
    auto result = env->NewObject(c, env->GetMethodID(c, "<init>", "(J)V"), ptr);
    assert(result && env->GetLongField(result, env->GetFieldID(c, "ptr", "J")) == ptr);
    return result;
}

void publish(JNIEnv* env, jclass cls, jstring id, jstring data) {
    if (text(env, id) == "Linking.detectURL") {
        assert(cls == env->FindClass(bus));
        join_message = text(env, data);
        return;
    }
    assert(cls == env->FindClass(bus) && text(env, id) == "id3" && text(env, data) == "{}");
    ++reports;
    if (fail_report) raise_error(env);
}
} // namespace

void* stain_symbol(void* handle, const char* symbol) {
    assert(handle == &library);
    constexpr string_view protocol = "Java_com_roblox_protocols_webview_WebViewProtocol_";
    constexpr string_view message_bus = "Java_com_roblox_universalapp_messagebus_MessageBus_";
    string_view s(symbol);
    if (!missing.empty() && s.ends_with(missing)) return nullptr;
    if (s.starts_with(protocol)) {
        auto method = s.substr(protocol.size());
        if (method == "getProtocolName") return reinterpret_cast<void*>(getter<0>);
        if (method == "getOpenWindowId") return reinterpret_cast<void*>(getter<1>);
        if (method == "getCloseWindowId") return reinterpret_cast<void*>(getter<2>);
        if (method == "getHandleWindowCloseId") return reinterpret_cast<void*>(getter<3>);
        if (method == "getUrlKey") return reinterpret_cast<void*>(getter<4>);
    }
    if (s.starts_with(message_bus)) {
        auto method = s.substr(message_bus.size());
        if (method == "getMessageId") return reinterpret_cast<void*>(message_id);
        if (method == "doSubscribeRaw") return reinterpret_cast<void*>(subscribe);
        if (method == "publishRaw") return reinterpret_cast<void*>(publish);
    }
    return nullptr;
}

jvalue stain_call(JNIEnv* env, jobject receiver, const char* type, const char* name,
                  const char* sig, const jvalue* args) {
    assert(string_view(type) == raw || string_view(type) == connection);
    stain::web::callback(env, receiver, name, sig, args);
    return {};
}

void stain::web::request(std::string url) { requests.push_back(std::move(url)); }
void stain::web::dismiss() { ++dismissals; }

int main() {
    using namespace stain::web;
    auto env = stain_env();
    for (auto symbol : {"doSubscribeRaw", "publishRaw", "getMessageId", "getUrlKey",
                        "getProtocolName", "getOpenWindowId", "getHandleWindowCloseId"}) {
        missing = symbol;
        arm(env, &library);
        report_closed(env);
        assert(!open_cb && !close_cb && !reports && !env->ExceptionCheck());
        shutdown_bus();
    }
    missing = {};
    fail_id = true;
    arm(env, &library);
    assert(!open_cb && !close_cb && !env->ExceptionCheck());
    shutdown_bus();
    fail_id = false;

    // Subscription can fail after the engine has already seen the receiver.
    fail_subscription = "id1";
    arm(env, &library);
    assert(open_cb && !close_cb && !env->ExceptionCheck());
    auto stale = std::exchange(open_cb, nullptr);
    deliver(stale, message);
    report_closed(env);
    assert(requests.empty() && !reports);
    shutdown_bus();
    fail_subscription = {};

    raise_error(env);
    auto pending = env->ExceptionOccurred();
    arm(env, &library);
    assert(!open_cb && !close_cb && env->ExceptionOccurred() == pending);
    env->ExceptionClear();
    arm(env, &library);
    arm(env, &library);
    assert(open_cb && close_cb && open_cb != close_cb && !env->ExceptionCheck());
    for (auto bad : {"", "placeId=0&gameInstanceId=x", "placeId=123", "placeId=1&linkCode=",
                     "placeId=22&gameInstanceId=job&foo=x", "placeId=1&linkCode=x&linkCode=y",
                     "placeId=1&accessCode=x%0a", "placeId=1&linkCode=\"x\"", "file://other"})
        assert(!join_server(env, bad) && join_message.empty());
    assert(join_server(env, "placeId=123&gameInstanceId=abc-01"));
    assert(join_message == R"({"url":"roblox://experiences/start?placeId=123&gameInstanceId=abc-01"})");
    assert(join_server(env, "placeId=123&accessCode=demo&linkCode=sample_2"));
    assert(join_message == R"({"url":"roblox://experiences/start?placeId=123&accessCode=demo&linkCode=sample_2"})");
    deliver(stain_object(raw), message);
    deliver(stale, message);
    env->CallVoidMethod(open_cb, env->GetMethodID(env->FindClass(raw), "run", "()V"));
    assert(requests.empty() && !dismissals);
    std::thread([] { deliver(open_cb, message); }).join();
    assert(requests.size() == 1 && requests.back() == "https://example.invalid/servers?a=1&b=2");
    // Exercise the single-byte path right up to the byte limit. The same
    // number of UTF-16 units can still encode too many UTF-8 bytes.
    std::string ascii = R"({"target":"https://example.invalid/servers"})";
    ascii.insert(0, 128 * 1024 - ascii.size(), ' ');
    deliver(open_cb, ascii.c_str());
    assert(requests.size() == 2 && requests.back() == "https://example.invalid/servers");
    deliver(close_cb, "{}");
    assert(dismissals == 1 && reports == 0);
    report_closed(env);
    assert(reports == 1 && !env->ExceptionCheck());

    // A rejected open still has to unblock the engine's waiting page.
    auto rejected = [](const char* data) {
        auto before = requests.size();
        deliver(open_cb, data);
        assert(requests.size() == before + 1 && requests.back().empty());
    };
    rejected(nullptr);
    rejected(R"({"url":"https://example.invalid"})");
    rejected(R"({"target":123})");
    rejected(R"({"target":"https://example.invalid\u0000suffix"})");
    rejected(R"({"target":"https://example.invalid"} trailing)");
    rejected((R"({"target":"https://example.invalid/)" + std::string(16384, 'x') + R"("})").c_str());
    rejected((" " + ascii).c_str());
    std::string wide = R"({"title":"🌕","target":"https://example.invalid/"})";
    wide.insert(0, 128 * 1024 + 2 - wide.size(), ' ');
    rejected(wide.c_str());
    fail_report = true;
    report_closed(env);
    assert(reports == 2 && !env->ExceptionCheck());
    fail_report = false;

    auto count = requests.size();
    shutdown_bus();
    deliver(open_cb, message);
    deliver(close_cb, "{}");
    report_closed(env);
    assert(requests.size() == count && dismissals == 1 && reports == 2);
    // A broken optional close subscription must not disable open or keep
    // a stale close callback that can dismiss a subsequent window.
    immediate = true;
    for (bool exported : {true, false}) {
        open_cb = close_cb = nullptr;
        missing = exported ? "" : "getCloseWindowId";
        fail_subscription = "id2";
        auto before = reports;
        count = requests.size();
        arm(env, &library);
        assert(open_cb && bool(close_cb) == exported && !env->ExceptionCheck());
        if (close_cb) deliver(close_cb, "{}");
        assert(dismissals == 1 && requests.size() == count + 1 && !requests.back().empty());
        report_closed(env);
        assert(reports == before + 1);
        shutdown_bus();
    }
}
