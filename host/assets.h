#pragma once

#include <cstddef>

// Initialize once before starting guest threads. Views borrow immutable bytes
// for the lifetime of this process. Names are relative to the APK's assets/.
bool stain_assets_init(const char* absolute_apk);
bool stain_asset_view(const char* name, const void** data, size_t* bytes);
void* stain_assets(const char* symbol);
int stain_assets_benchmark(bool zip_only);
