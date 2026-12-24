#pragma once

// Resolve libOpenSLES.so functions and addresses of exported SL_IID_* pointers.
void* stain_audio(const char* name);

// Register the same symbols for guest code using dlopen and dlsym.
void stain_audio_exports(void (*provide)(const char*, const char*, void*));
