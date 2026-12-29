#pragma once

// SDK_INT is the API level. RELEASE is the human-readable platform version.
// DeviceParams uses a decimal SDK level even though the field type is String.
namespace stain::android {
inline constexpr int sdk = 35;
inline constexpr char sdk_text[] = "35";
inline constexpr char release[] = "15";

// Linux and Java report the machine name. Android uses the NDK ABI name
// for Build.CPU_ABI and the corresponding system properties.
#if defined(__aarch64__)
inline constexpr char arch[] = "aarch64";
inline constexpr char abi[] = "arm64-v8a";
inline constexpr char device[] = "Linux aarch64";
#else
inline constexpr char arch[] = "x86_64";
inline constexpr char abi[] = "x86_64";
inline constexpr char device[] = "Linux x86_64";
#endif
}
