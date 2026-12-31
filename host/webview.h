#pragma once

#include <atomic>
#include <jni.h>
#include <string_view>

namespace stain::web {
// Only the main activity thread starts or reaps the optional web UI.
void enable();
void ready(JNIEnv*, void* handle);
void process(JNIEnv*);
void stop();
extern std::atomic<bool> pending;
inline void poll(JNIEnv* env) {
    if (pending.load(std::memory_order_acquire)) process(env);
}
bool trusted_site(std::string_view url);
} // namespace stain::web
