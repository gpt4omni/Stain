#pragma once
#include <jni.h>
union SDL_Event;

// Text goes directly to the active engine textbox. The Android callback can
// change focus on any thread. SDL emits UTF-8 on the window thread.
using StainEdit = void (*)(JNIEnv*, jclass, jlong, jstring, jboolean, jint);
// Geometry is in Android render pixels before the desktop stretches the frame.
struct StainTextBox {
    float x{}, y{}, width{}, height{}, font{};
    bool plain{};
};
void stain_ime_focus(JNIEnv*, jlong, jbyteArray, StainTextBox = {});
void stain_ime_blur();
bool stain_ime_active();
bool stain_ime_event(const SDL_Event&, JNIEnv*, jclass, StainEdit);

// Main thread. Only known plain in-game boxes may display unmasked text.
void stain_ime_present(bool focused);
// Release SDL's display reference after the engine finishes with EGL.
void stain_ime_shutdown();
