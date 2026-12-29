#pragma once

#include <jni.h>
union SDL_Event;

// Optional engine callbacks. GameActivity handles input until these are ready.
struct StainDirectInput {
    jclass graphics, input;
    void (*move)(JNIEnv*, jclass, jfloat, jfloat, jfloat, jfloat);
    void (*button)(JNIEnv*, jclass, jfloat, jfloat, jboolean, jint);
    void (*wheel)(JNIEnv*, jclass, jfloat, jfloat, jfloat);
    void (*key)(JNIEnv*, jclass, jboolean, jint, jint, jboolean);
    void (*pan)(JNIEnv*, jclass, jfloat, jfloat, jfloat, jfloat) = nullptr;
};

// Pass every event, including key releases consumed by an active text editor.
void stain_direct_input(const SDL_Event& event, jobject activity, jlong handle,
                        const StainDirectInput* direct, bool ime_consumed);
// On the SDL thread, advance arrow turns and mirror the engine's camera lock.
void stain_input_camera(bool locked_center, const StainDirectInput* direct = nullptr);
bool stain_input_call(jobject receiver, const char* name, const char* signature,
                      const jvalue* args, jvalue& result);
