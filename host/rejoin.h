#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace stain::rejoin {
using Clock = std::chrono::steady_clock;

// Use the locked player directory. Leave unconfigured for smoke tests.
void configure(const std::filesystem::path& profile);
std::string last(); // Validated public selection for web::join_server, or empty.
void clear();       // Logout or account switch, including any in-flight selection.

// Bracket the activity thread's publishRaw call. The engine can call back
// synchronously or on a worker. Never hold a lock while publishing.
void requested(std::string_view selection, Clock::time_point now = Clock::now());
void published(bool success);

// Report only successful lifecycle transitions, using the new join attempt.
void started(unsigned attempt, Clock::time_point now = Clock::now());
void loaded(unsigned attempt, int64_t place);
void stopped(unsigned attempt);
} // namespace stain::rejoin
