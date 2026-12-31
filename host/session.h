#pragma once

#include <filesystem>
#include <jni.h>
#include <string>
#include <string_view>

namespace stain::session {
struct User {
    jlong id{};
    std::string username, display_name;
    jint membership{};
    bool under13{true}, subscribed{};
    bool operator==(const User&) const = default;
};

// The player owns one session. Smoke runs leave persistence disconnected.
void open(const std::filesystem::path& profile, void* handle);
void restore(JNIEnv*);
void poll(JNIEnv*, bool closing = false);
void close();

// Engine threads may call these while the activity thread is in a native.
User user();
// Only for the active account in the ephemeral first-party window.
std::string web_session(jlong& account);
void login(std::string_view data, bool switching = false);
void logout();
void changed();
} // namespace stain::session
