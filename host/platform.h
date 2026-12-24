#pragma once
void stain_configure(const char* files, int width, int height);
void* stain_resolve(const char* lib, const char* name);
void stain_exports();
// Configure before starting the renderer. Smoke runs leave game.json alone.
void stain_record(const char* output, bool save_game = true);
void stain_checkpoint(bool finish);
void stain_present();
unsigned long long stain_frames();
