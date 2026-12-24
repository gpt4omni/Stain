#pragma once

// Register additional Android exports before stain_load, including APIs the
// guest only requests dynamically through dlopen/dlsym. Names are copied.
void stain_provide(const char* lib, const char* name, void* addr);

// Load one Android shared object per process. A null callback result asks the
// loader to try the Linux ABI. Failures return nullptr and report to stderr.
void* stain_load(const char* absolute_so, void* (*resolve)(const char* lib, const char* name));
void* stain_symbol(void* handle, const char* name);
