#pragma once

#include <jni.h>

JavaVM* stain_vm();
JNIEnv* stain_env();  // Attaches the calling thread.

// Ordinary objects have stable identity for the host's lifetime. For class
// objects, stain_class returns the name of the represented type.
jobject stain_object(const char* slash_class);
const char* stain_class(jobject object);

// Snapshots and JNI New*Array results start with a local reference. Fields
// and object array slots hold references until replaced or retired. Avoid
// reference cycles because the VM has no tracing garbage collector.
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

// Drop the host's temporary string. Local copies, stored references, globals
// and borrowed character buffers keep it alive until their matching releases.
void stain_release_string(jstring value);

// A Java String.getBytes result lasts until DeleteLocalRef or the current
// frame is popped. At the root, the source string stands in for the frame.
// Explicit copies, global references and borrowed buffers can outlive either.
jbyteArray stain_temporary_byte_array(jsize n, jstring source);
