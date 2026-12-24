#pragma once

// SDK_INT is the API level. RELEASE is the human-readable platform version.
// DeviceParams uses a decimal SDK level even though the field type is String.
namespace stain::android {
inline constexpr int sdk = 35;
inline constexpr char sdk_text[] = "35";
inline constexpr char release[] = "15";
}
