#pragma once

#include <jni.h>

JavaVM* stain_vm();
JNIEnv* stain_env();  // Attaches the calling thread.

// Handles have stable identity for the host's lifetime. For class objects,
// stain_class returns the name of the represented type.
jobject stain_object(const char* slash_class);
const char* stain_class(jobject object);

// Primitive-field snapshots returned directly to JNI callers. The VM
// retires these once the last local and global references are released.
// Do not use for objects stored in other Java fields or arrays.
jobject stain_local_object(const char* slash_class);
// A float[] snapshot for synchronous native calls. Delete the local ref
// after the call. Globals and borrowed array elements pin its storage.
jfloatArray stain_local_float_array(jsize n);

// Name-only lookup fails for overloaded native methods.
void* stain_native(const char* slash_class, const char* name);
void* stain_native(const char* slash_class, const char* name, const char* signature);

// Supplied by the platform adapter. Static receivers are jclass handles.
// Constructors receive the allocated object. An unset field read uses the
// field descriptor as signature and has no arguments.
jvalue stain_call(JNIEnv*, jobject receiver, const char* slash_class,
                  const char* name, const char* signature, const jvalue* args);

// Drop the host's temporary string after a textbox update. NewGlobalRef and
// borrowed JNI character buffers keep it alive until their matching releases.
void stain_release_string(jstring value);

// Java String.getBytes result. Release on DeleteLocalRef or when the source
// temporary string retires, after any global refs and borrows are released.
jbyteArray stain_temporary_byte_array(jsize n, jstring source);
