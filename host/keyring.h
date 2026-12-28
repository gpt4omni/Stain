#pragma once

#include <string>

namespace stain::keyring {
enum class Result { ok, missing, unavailable };

// Blocking operations for the session worker. The profile key is public
// metadata. Only the value belongs in the secret part of the keyring item.
Result load(const std::string& profile, std::string& value);
bool save(const std::string& profile, const std::string& value);
bool erase(const std::string& profile);
} // namespace stain::keyring
