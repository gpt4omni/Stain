#pragma once

#include <jni.h>
#include <string>
#include <string_view>

namespace stain::web {
// Activity thread. Arm once the engine is ready, and detach before teardown.
void arm(JNIEnv*, void* handle);
void report_closed(JNIEnv*);
bool join_server(JNIEnv*, std::string_view selection);
void shutdown_bus();

// The client can deliver a callback on a worker or during subscription.
bool callback(JNIEnv*, jobject receiver, const char* method, const char* signature, const jvalue* args);

// Implemented by the window host. Only enqueue work here. An empty URL
// requests a close report without opening a window.
void request(std::string url);
void dismiss();
} // namespace stain::web
