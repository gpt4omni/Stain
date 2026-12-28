#pragma once

#include <cstdint>
#include <memory>
#include <span>

namespace stain {
// Return a same-size opaque BC1 KTX1 image. Unsupported or malformed
// inputs leave the caller's original asset intact and return nullptr.
std::unique_ptr<uint8_t[]> etc1_to_bc1(std::span<const uint8_t> input);
}
