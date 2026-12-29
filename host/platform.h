#pragma once
void stain_configure(const char* files);
void* stain_resolve(const char* lib, const char* name);
void stain_exports();
// Configure before starting the renderer. Smoke runs leave game.json alone.
void stain_record(const char* output, bool save_game = true);
void stain_checkpoint(bool finish);
void stain_present();
// Meter only, configured before renderer startup. Report a successful present
// with zero dimensions when the native buffer extent cannot be established.
enum class StainPresenter { Vulkan, EGL, Unknown };
inline void (*stain_meter_present)(unsigned revision, unsigned width, unsigned height, StainPresenter){};
unsigned long long stain_frames();
