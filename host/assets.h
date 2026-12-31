#pragma once

#include <atomic>
#include <cstddef>

// The selected Vulkan device determines the representation for future
// guest opens. Standalone display tests don't link the asset manager.
inline std::atomic<bool> stain_etc1_fallback{};
inline void stain_assets_set_etc1_fallback(bool enabled) { stain_etc1_fallback = enabled; }

// Opaque handles used by the Android asset API.
struct AAssetManager;
struct AAsset;
struct AAssetDir;

// Initialize once before starting guest threads. Views borrow immutable bytes
// for the lifetime of this process. Names are relative to the APK's assets/.
bool stain_assets_init(const char* absolute_apk);
// A null data output requests the indexed size without loading the payload.
// Data requests still validate the DEFLATE cache or fallback decode on first use.
bool stain_asset_view(const char* name, const void** data, size_t* bytes);
void* stain_assets(const char* symbol);
int stain_assets_benchmark(bool zip_only);
