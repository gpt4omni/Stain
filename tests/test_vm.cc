#include "jni_vm.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <pthread.h>
#include <string>
#include <string_view>
#include <thread>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "line %d failed %s\n", __LINE__, #expr); \
    std::abort(); \
} } while (false)

using std::string_view;
constexpr auto fixture = "test/Fixture";
static jobject failed_constructor;

jvalue stain_call(JNIEnv* e, jobject obj, const char* owner, const char* method,
                  const char* sig, const jvalue* args) {
    CHECK(string_view(owner) == fixture);
    auto cls = e->FindClass(fixture);
    string_view name(method);
    if (name == "initial") {
        CHECK(args == nullptr && string_view(sig) == "I");
        return {.i = 19};
    }
    if (name == "<init>") {
        if (args[0].i == -1) {
            failed_constructor = obj;
            e->ThrowNew(cls, "fixture");
            return {.j = 0};
        }
        e->SetIntField(obj, e->GetFieldID(cls, "initial", "I"), args[0].i);
        return {.j = 0};
    }
    if (name == "mix") {
        CHECK(obj == cls);
        CHECK(args[0].z && args[1].b == -1 && args[2].c == 65535 && args[3].s == -2);
        CHECK(args[4].i == 37 && args[5].j == (jlong(1) << 42));
        CHECK(args[6].f == 2.5 && args[7].d == -0.5);
        CHECK(string_view(stain_class(args[8].l)) == "[[I");
        CHECK(args[9].l == cls);
        return {.d = 3.25};
    }
    if (name == "many") {
        for (int i = 0; i < 17; ++i) CHECK(args[i].i == i);
        return {.i = args[16].i};
    }
    CHECK(name == "self");
    CHECK(!args);
    return {.l = obj};
}

static void check_dispatch(JNIEnv* e, jclass c) {
    auto init = e->GetMethodID(c, "<init>", "(I)V");
    auto obj = e->NewObject(c, init, 71);
    CHECK(e->GetObjectClass(obj) == c && e->IsInstanceOf(obj, c));
    CHECK(e->GetObjectClass(c) == e->FindClass("java/lang/Class"));
    auto field = e->GetFieldID(c, "initial", "I");
    CHECK(e->FromReflectedField(e->ToReflectedField(c, field, JNI_FALSE)) == field);
    CHECK(e->FromReflectedMethod(e->ToReflectedMethod(c, init, JNI_FALSE)) == init);
    CHECK(e->GetIntField(obj, field) == 71);
    CHECK(e->GetIntField(stain_object(fixture), field) == 19);
    auto ref = e->GetStaticFieldID(c, "instance", "Ljava/lang/Object;");
    e->SetStaticObjectField(c, ref, obj);
    CHECK(e->GetStaticObjectField(c, ref) == obj);
    auto self = e->GetMethodID(c, "self", "()Ljava/lang/Object;");
    CHECK(e->CallObjectMethodA(obj, self, nullptr) == obj);
    CHECK(e->CallNonvirtualObjectMethod(obj, c, self) == obj);
    CHECK(e->functions->CallObjectMethod(e, obj, self) == obj);
    auto mix = e->GetStaticMethodID(c, "mix", "(ZBCSIJFD[[ILjava/lang/Class;)D");
    auto matrix = e->NewObjectArray(1, e->FindClass("[I"), nullptr);
    CHECK(e->CallStaticDoubleMethod(c, mix, 1, -1, 65535, -2, 37, jlong(1) << 42,
                                    2.5f, -0.5, matrix, c) == 3.25);
    // Call the C table directly with narrow JNI values and default promotions.
    CHECK(e->functions->CallStaticDoubleMethod(e, c, mix, jboolean(1), jbyte(-1),
        jchar(65535), jshort(-2), jint(37), jlong(1) << 42, jfloat(2.5), jdouble(-0.5),
        jobject(matrix), jobject(c)) == 3.25);
    auto many = e->GetMethodID(c, "many", "(IIIIIIIIIIIIIIIII)I");
    CHECK(e->CallIntMethod(obj, many, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,
                           10, 11, 12, 13, 14, 15, 16) == 16);
}

static void check_allocations(JNIEnv* e, jclass c) {
    auto init = e->GetMethodID(c, "<init>", "(I)V");
    auto data = e->GetFieldID(c, "payload", "[B");
    auto value = e->GetFieldID(c, "initial", "I");
    auto raw = e->AllocObject(c);
    CHECK(e->GetObjectClass(raw) == c);
    e->DeleteLocalRef(raw);
    CHECK(e->GetObjectRefType(raw) == JNIInvalidRefType && !e->GetObjectClass(raw));

    CHECK(e->PushLocalFrame(3) == JNI_OK);
    auto object = e->NewObject(c, init, 37);
    auto bytes = e->NewByteArray(4096);
    e->SetObjectField(object, data, bytes);
    auto global = e->NewGlobalRef(object);
    jvalue args[]{{.i = 42}};
    auto local = e->NewObjectA(c, init, args);
    CHECK(e->GetIntField(local, value) == 42);
    e->PopLocalFrame(nullptr);
    CHECK(e->GetObjectRefType(local) == JNIInvalidRefType);
    CHECK(e->GetIntField(global, value) == 37 && e->GetArrayLength(bytes) == 4096);
    e->DeleteGlobalRef(global);
    CHECK(e->GetObjectRefType(object) == JNIInvalidRefType);
    CHECK(e->GetObjectRefType(bytes) == JNIInvalidRefType);

    args[0].i = -1;
    CHECK(!e->NewObjectA(c, init, args) && e->ExceptionCheck());
    CHECK(failed_constructor && e->GetObjectRefType(failed_constructor) == JNIInvalidRefType);
    e->ExceptionClear();
    failed_constructor = nullptr;
    CHECK(!e->NewObject(c, init, -1) && e->ExceptionCheck());
    CHECK(failed_constructor && e->GetObjectRefType(failed_constructor) == JNIInvalidRefType);
    e->ExceptionClear();

    auto singleton = stain_object(fixture);
    e->DeleteLocalRef(singleton);
    CHECK(e->GetObjectClass(singleton) == c);
    auto mixer = e->FindClass("org/fmod/AudioDevice");
    auto device = e->AllocObject(mixer);
    e->DeleteLocalRef(device);
    CHECK(e->GetObjectClass(device) == mixer);
}

static void check_handle_storage(JNIEnv* e) {
    // Class names are caller-owned. A lookup held by a monitor also pins
    // its handle address after the registry retires the local reference.
    std::string type = "test/WindowMetrics";
    auto obj = stain_local_object(type.c_str());
    type[0] = 'X';
    CHECK(string_view(stain_class(obj)) == "test/WindowMetrics");
    CHECK(e->GetObjectClass(obj) == e->FindClass("test/WindowMetrics"));
    CHECK(e->MonitorEnter(obj) == JNI_OK);
    e->DeleteLocalRef(obj);
    CHECK(e->GetObjectRefType(obj) == JNIInvalidRefType);
    CHECK(!e->GetObjectClass(obj));
    auto next = stain_local_object("test/WindowMetrics");
    CHECK(next != obj);
    CHECK(e->MonitorExit(obj) == JNI_OK);
    e->DeleteLocalRef(next);

    std::string ascii(4096, 'x');
    ascii.back() = 127;
    auto s = e->NewStringUTF(ascii.c_str());
    ascii[0] = 'z';
    auto utf = e->GetStringUTFChars(s, nullptr);
    // Both region APIs must work before the first full UTF-16 view.
    jchar region[2]{};
    char bytes[2]{};
    e->GetStringRegion(s, 4094, 2, region);
    e->GetStringUTFRegion(s, 4094, 2, bytes);
    CHECK(region[0] == 'x' && region[1] == 127 && bytes[0] == 'x' && bytes[1] == 127);
    auto chars = e->GetStringChars(s, nullptr);
    CHECK(e->GetStringLength(s) == 4096 && e->GetStringUTFLength(s) == 4096);
    CHECK(utf[0] == 'x' && chars[0] == 'x' && chars[4095] == 127);
    CHECK(std::strlen(utf) == 4096 && utf[4095] == 127);
    e->ReleaseStringChars(s, chars);
    e->ReleaseStringUTFChars(s, utf);
    stain_release_string(s);
}

static void check_local_wrappers(JNIEnv* e, jclass c) {
    CHECK(e->PushLocalFrame(3) == JNI_OK);
    auto init = e->GetMethodID(c, "<init>", "(I)V");
    auto field = e->GetFieldID(c, "initial", "I");
    auto method = e->ToReflectedMethod(c, init, JNI_FALSE);
    auto reflected = e->ToReflectedField(c, field, JNI_FALSE);
    jint data[] = {1, 2};
    auto buffer = e->NewDirectByteBuffer(data, sizeof(data));
    auto global = e->NewGlobalRef(buffer);
    CHECK(e->PopLocalFrame(method) == method);
    CHECK(e->GetObjectRefType(reflected) == JNIInvalidRefType);
    CHECK(e->FromReflectedMethod(method) == init);
    e->DeleteLocalRef(method);
    CHECK(e->GetObjectRefType(method) == JNIInvalidRefType);
    CHECK(e->GetFieldID(c, "initial", "I") == field);
    CHECK(e->GetDirectBufferAddress(global) == data);
    CHECK(e->GetDirectBufferCapacity(global) == sizeof(data));
    e->DeleteGlobalRef(global);
    CHECK(e->GetObjectRefType(buffer) == JNIInvalidRefType);
    CHECK(data[0] == 1 && data[1] == 2);
}

static void check_exception_lifetime(JNIEnv* e) {
    auto error = e->FindClass("test/TemporaryError");
    CHECK(e->PushLocalFrame(2) == JNI_OK);
    CHECK(e->ThrowNew(error, "fixture") == JNI_OK);
    auto thrown = e->ExceptionOccurred();
    CHECK(thrown && e->GetObjectClass(thrown) == error);
    e->PopLocalFrame(nullptr);
    // The pending exception survives frame cleanup. Each inspection creates
    // a local reference that survives clearing or rethrowing the exception.
    auto first = e->ExceptionOccurred();
    auto second = e->ExceptionOccurred();
    CHECK(first == thrown && second == thrown);
    e->ExceptionClear();
    e->DeleteLocalRef(first);
    CHECK(e->GetObjectClass(second) == error);
    CHECK(e->Throw(second) == JNI_OK);
    e->DeleteLocalRef(second);
    CHECK(e->ExceptionCheck() && e->GetObjectClass(thrown) == error);
    CHECK(e->ThrowNew(error, "replacement") == JNI_OK);
    CHECK(e->GetObjectRefType(thrown) == JNIInvalidRefType);
    auto replacement = e->ExceptionOccurred();
    e->DeleteLocalRef(replacement);
    e->ExceptionClear();
    CHECK(e->GetObjectRefType(replacement) == JNIInvalidRefType);

    for (bool detach : {false, true}) {
        std::thread worker([&] {
            auto env = stain_env();
            CHECK(!env->NewByteArray(-1));
            thrown = env->ExceptionOccurred();
            CHECK(thrown);
            env->DeleteLocalRef(thrown);
            if (detach) CHECK(stain_vm()->DetachCurrentThread() == JNI_OK);
        });
        worker.join();
        CHECK(e->GetObjectRefType(thrown) == JNIInvalidRefType);
        CHECK(!e->ExceptionCheck());
    }
}

static void check_temporary_string(JNIEnv* e) {
    auto s = e->NewStringUTF("sample text for fixture €");
    auto first = static_cast<jstring>(e->NewGlobalRef(s));
    auto second = static_cast<jstring>(e->NewGlobalRef(s));
    stain_release_string(s);
    e->DeleteGlobalRef(first);
    CHECK(e->GetObjectRefType(second) == JNIGlobalRefType);
    auto utf = e->GetStringUTFChars(second, nullptr);
    auto wide = e->GetStringChars(second, nullptr);
    auto critical = e->GetStringCritical(second, nullptr);
    std::thread worker([=] {
        auto env = stain_env();
        CHECK(env->GetStringLength(second) == 25);
        CHECK(env->GetStringUTFLength(second) == 27);
#ifdef JNI_VERSION_24
        CHECK(env->GetStringUTFLengthAsLong(second) == 27);
#endif
        env->DeleteGlobalRef(second);
        CHECK(stain_vm()->DetachCurrentThread() == JNI_OK);
    });
    worker.join();
    CHECK(string_view(utf) == "sample text for fixture €");
    e->ReleaseStringUTFChars(s, utf);
    CHECK(wide[24] == 0x20ac);
    e->ReleaseStringChars(s, wide);
    CHECK(critical[0] == 's');
    e->ReleaseStringCritical(s, critical);
    CHECK(e->GetObjectRefType(s) == JNIInvalidRefType);

    s = e->NewStringUTF("x");
    utf = e->GetStringUTFChars(s, nullptr);
    stain_release_string(s);
    CHECK(utf[0] == 'x');
    e->ReleaseStringUTFChars(s, utf);
    CHECK(e->GetObjectRefType(s) == JNIInvalidRefType);

    s = e->NewStringUTF("");
    stain_release_string(s);
    CHECK(e->GetObjectRefType(s) == JNIInvalidRefType);
}

static void check_temporary_bytes(JNIEnv* e) {
    auto text = e->NewStringUTF("abc");
    auto a = stain_temporary_byte_array(3, text);
    auto p = e->GetByteArrayElements(a, nullptr);
    std::memcpy(p, "abc", 3);
    e->ReleaseByteArrayElements(a, p, 0);
    auto global = static_cast<jbyteArray>(e->NewGlobalRef(a));
    e->DeleteLocalRef(a);
    auto critical = e->GetPrimitiveArrayCritical(global, nullptr);
    auto b = stain_temporary_byte_array(1, text);
    auto c = stain_temporary_byte_array(0, text);
    auto d = stain_temporary_byte_array(1, text);
    auto bytes = e->GetByteArrayElements(d, nullptr);
    stain_release_string(text);
    CHECK(e->GetObjectRefType(text) == JNIInvalidRefType);
    CHECK(e->GetObjectRefType(b) == JNIInvalidRefType);
    CHECK(e->GetObjectRefType(c) == JNIInvalidRefType);
    CHECK(e->GetObjectRefType(global) == JNIGlobalRefType);
    CHECK(e->GetArrayLength(global) == 3);
    jbyte out[3]{};
    e->GetByteArrayRegion(global, 0, 3, out);
    CHECK(!std::memcmp(out, "abc", 3));
    e->DeleteGlobalRef(global);
    CHECK(!std::memcmp(critical, "abc", 3));
    e->ReleasePrimitiveArrayCritical(global, critical, 0);
    CHECK(e->GetObjectRefType(global) == JNIInvalidRefType);
    CHECK(bytes[0] == 0);
    e->ReleaseByteArrayElements(d, bytes, 0);
    CHECK(e->GetObjectRefType(d) == JNIInvalidRefType);

    auto persistent = e->NewStringUTF("fixture");
    auto local = stain_temporary_byte_array(7, persistent);
    e->DeleteLocalRef(local);
    CHECK(e->GetObjectRefType(local) == JNIInvalidRefType);
    CHECK(e->GetStringLength(persistent) == 7);
    stain_release_string(persistent);
}

static void check_conversion_sources(JNIEnv* e) {
    auto left = e->NewStringUTF("left");
    auto right = e->NewStringUTF("right €");
    auto a = stain_temporary_byte_array(4, left);
    auto b = stain_temporary_byte_array(9, right);
    auto c = stain_temporary_byte_array(4, left);
    auto d = stain_temporary_byte_array(9, right);
    e->DeleteLocalRef(b);
    e->DeleteLocalRef(c);
    CHECK(e->GetObjectRefType(b) == JNIInvalidRefType);
    CHECK(e->GetObjectRefType(c) == JNIInvalidRefType);
    stain_release_string(left);
    CHECK(e->GetObjectRefType(a) == JNIInvalidRefType);
    CHECK(e->GetArrayLength(d) == 9);
    auto utf = e->GetStringUTFChars(right, nullptr);
    stain_release_string(right);
    CHECK(string_view(utf) == "right €");
    CHECK(e->GetArrayLength(d) == 9);
    e->ReleaseStringUTFChars(right, utf);
    CHECK(e->GetObjectRefType(right) == JNIInvalidRefType);
    CHECK(e->GetObjectRefType(d) == JNIInvalidRefType);

    // A local adapter response is independent of the array it yields.
    auto local = stain_local_string_utf("right €");
    auto bytes = stain_temporary_byte_array(9, local);
    e->DeleteLocalRef(local);
    CHECK(e->GetObjectRefType(local) == JNIInvalidRefType);
    CHECK(e->GetArrayLength(bytes) == 9);
    e->DeleteLocalRef(bytes);
    CHECK(e->GetObjectRefType(bytes) == JNIInvalidRefType);
}

static void check_local_copies(JNIEnv* e) {
    auto text = e->NewStringUTF("abc");
    auto bytes = stain_temporary_byte_array(3, text);
    e->DeleteLocalRef(e->NewLocalRef(bytes));
    CHECK(e->GetArrayLength(bytes) == 3);

    CHECK(e->PushLocalFrame(1) == JNI_OK);
    auto copy = static_cast<jstring>(e->NewLocalRef(text));
    stain_release_string(text);
    CHECK(e->GetStringLength(copy) == 3);
    CHECK(e->PopLocalFrame(bytes) == bytes);
    CHECK(e->GetObjectRefType(text) == JNIInvalidRefType);
    CHECK(e->GetArrayLength(bytes) == 3);
    e->DeleteLocalRef(bytes);
    CHECK(e->GetObjectRefType(bytes) == JNIInvalidRefType);

    // A persistent source must not keep a popped frame's byte arrays.
    text = e->NewStringUTF("xyz");
    CHECK(e->PushLocalFrame(2) == JNI_OK);
    bytes = stain_temporary_byte_array(3, text);
    auto sibling = stain_temporary_byte_array(3, text);
    CHECK(e->PopLocalFrame(bytes) == bytes);
    CHECK(e->GetObjectRefType(sibling) == JNIInvalidRefType);
    CHECK(e->GetArrayLength(bytes) == 3);
    e->DeleteLocalRef(bytes);
    CHECK(e->GetObjectRefType(bytes) == JNIInvalidRefType);

    // A worker may turn the last global references into its own local copies.
    bytes = stain_temporary_byte_array(3, text);
    auto string_ref = e->NewGlobalRef(text);
    auto bytes_ref = e->NewGlobalRef(bytes);
    e->DeleteLocalRef(bytes);
    stain_release_string(text);
    std::thread worker([=] {
        auto env = stain_env();
        auto s = static_cast<jstring>(env->NewLocalRef(string_ref));
        auto a = static_cast<jbyteArray>(env->NewLocalRef(bytes_ref));
        env->DeleteGlobalRef(string_ref);
        env->DeleteGlobalRef(bytes_ref);
        CHECK(env->GetStringLength(s) == 3);
        CHECK(env->GetArrayLength(a) == 3);
        CHECK(stain_vm()->DetachCurrentThread() == JNI_OK);
    });
    worker.join();
    CHECK(e->GetObjectRefType(text) == JNIInvalidRefType);
    CHECK(e->GetObjectRefType(bytes) == JNIInvalidRefType);
}

static void check_local_cleanup(JNIEnv* e) {
    auto text = e->NewStringUTF("x");
    auto ordinary = e->NewByteArray(1);
    auto release_ordinary = [&] {
        e->DeleteLocalRef(nullptr);
        e->DeleteLocalRef(e->NewLocalRef(ordinary));
        e->DeleteLocalRef(e->NewLocalRef(text));
        CHECK(e->GetArrayLength(ordinary) == 1 && e->GetStringLength(text) == 1);
    };
    release_ordinary();
    CHECK(e->PushLocalFrame(1) == JNI_OK);
    CHECK(e->PopLocalFrame(ordinary) == ordinary);
    auto first = stain_temporary_byte_array(1, text);
    auto second = stain_temporary_byte_array(1, text);
    auto snapshot = stain_local_object(fixture);
    release_ordinary();
    e->DeleteLocalRef(first);
    CHECK(e->GetObjectRefType(first) == JNIInvalidRefType);
    e->DeleteLocalRef(snapshot);
    CHECK(e->GetObjectRefType(snapshot) == JNIInvalidRefType);
    // Last temporary array remains reclaimable after the last snapshot.
    e->DeleteLocalRef(second);
    CHECK(e->GetObjectRefType(second) == JNIInvalidRefType);

    snapshot = stain_local_object(fixture);
    CHECK(e->PushLocalFrame(2) == JNI_OK);
    // Even an empty child frame can promote a live snapshot into its parent.
    CHECK(e->PushLocalFrame(1) == JNI_OK);
    CHECK(e->PopLocalFrame(snapshot) == snapshot);
    e->DeleteLocalRef(snapshot);
    auto nested = e->NewLocalRef(snapshot);
    e->DeleteLocalRef(stain_temporary_byte_array(1, text));
    e->DeleteLocalRef(nested);
    e->PopLocalFrame(nullptr);
    CHECK(e->GetObjectRefType(snapshot) == JNILocalRefType);
    e->DeleteLocalRef(snapshot);
    CHECK(e->GetObjectRefType(snapshot) == JNIInvalidRefType);
    release_ordinary();
    stain_release_string(text);
    CHECK(e->GetObjectRefType(text) == JNIInvalidRefType);
}

// A thread may detach through a pthread destructor after C++ TLS teardown.
static void check_late_detach(JNIEnv* e, jclass c) {
    pthread_key_t key;
    CHECK(!pthread_key_create(&key, [](void* vm) {
        CHECK(static_cast<JavaVM*>(vm)->DetachCurrentThread() == JNI_OK);
    }));
    jobject snapshot{};
    std::thread worker([&] {
        auto env = stain_env();
        CHECK(!pthread_setspecific(key, stain_vm()));
        CHECK(env->MonitorEnter(c) == JNI_OK);
        CHECK(env->PushLocalFrame(1) == JNI_OK);
        snapshot = stain_local_object(fixture);
    });
    worker.join();
    CHECK(!pthread_key_delete(key));
    CHECK(e->GetObjectRefType(snapshot) == JNIInvalidRefType);
    CHECK(e->MonitorEnter(c) == JNI_OK);
    CHECK(e->MonitorExit(c) == JNI_OK);
}

static void check_data(JNIEnv* e) {
    const jchar chars[] = {'a', 0, 0x07ff, 0x20ac, 0xd83d, 0xde00};
    auto s = e->NewString(chars, 6);
    CHECK(e->GetStringLength(s) == 6 && e->GetStringUTFLength(s) == 14);
    auto utf = e->GetStringUTFChars(s, nullptr);
    CHECK(std::strlen(utf) == 14);
    auto roundtrip = e->NewStringUTF(utf);
    e->ReleaseStringUTFChars(s, utf);
    auto raw = e->GetStringCritical(roundtrip, nullptr);
    CHECK(std::memcmp(raw, chars, sizeof(chars)) == 0);
    e->ReleaseStringCritical(roundtrip, raw);
    char part[4] = {};
    e->GetStringUTFRegion(s, 3, 1, part);
    CHECK(string_view(part) == "€");

    auto a = e->NewIntArray(3);
    jint values[] = {8, -2};
    e->SetIntArrayRegion(a, 1, 2, values);
    jboolean copy = JNI_TRUE;
    auto p = e->GetIntArrayElements(a, &copy);
    CHECK(!copy && p[0] == 0 && p[1] == 8 && p[2] == -2);
    p[0] = 99;
    e->ReleaseIntArrayElements(a, p, 0);
    e->GetIntArrayRegion(a, 0, 2, values);
    CHECK(values[0] == 99 && values[1] == 8);
    e->SetIntArrayRegion(a, 2, 2, values);
    CHECK(e->ExceptionCheck());
    e->ExceptionClear();
    auto objs = e->NewObjectArray(2, e->GetObjectClass(s), s);
    e->SetObjectArrayElement(objs, 1, roundtrip);
    CHECK(e->GetObjectArrayElement(objs, 0) == s && e->GetObjectArrayElement(objs, 1) == roundtrip);
    auto buffer = e->NewDirectByteBuffer(values, sizeof(values));
    CHECK(e->GetDirectBufferAddress(buffer) == values && e->GetDirectBufferCapacity(buffer) == sizeof(values));
    CHECK(e->GetDirectBufferCapacity(s) == -1);
    e->DeleteLocalRef(buffer);
    CHECK(e->GetObjectRefType(buffer) == JNIInvalidRefType);
}

static void check_array_lifetime(JNIEnv* e) {
    auto empty = e->NewByteArray(0);
    CHECK(empty && !e->GetArrayLength(empty));
    auto ptr = e->GetByteArrayElements(empty, nullptr);
    CHECK(ptr);
    e->DeleteLocalRef(empty);
    e->ReleaseByteArrayElements(empty, ptr, 0);
    CHECK(e->GetObjectRefType(empty) == JNIInvalidRefType);

    for (int i = 0; i < 32; ++i) {
        CHECK(e->PushLocalFrame(2) == JNI_OK);
        auto first = e->NewByteArray(64 * 1024);
        auto second = e->NewByteArray(64 * 1024);
        e->DeleteLocalRef(first);
        CHECK(e->GetObjectRefType(first) == JNIInvalidRefType);
        e->PopLocalFrame(nullptr);
        CHECK(e->GetObjectRefType(second) == JNIInvalidRefType);
    }

    auto check = [e](auto array, auto borrow, auto release) {
        auto data = (e->*borrow)(array, nullptr);
        CHECK(data && data[1] == 0);
        data[1] = 1;
        auto critical = e->GetPrimitiveArrayCritical(array, nullptr);
        CHECK(critical == data);
        e->ReleasePrimitiveArrayCritical(array, critical, 0);
        e->DeleteLocalRef(array);
        CHECK(e->GetArrayLength(array) == 2 && data[1] == 1);
        (e->*release)(array, data, JNI_ABORT);
        CHECK(e->GetObjectRefType(array) == JNIInvalidRefType);
    };
#define CHECK_ELEMENTS(Name) check(e->New##Name##Array(2), &JNIEnv::Get##Name##ArrayElements, \
                                   &JNIEnv::Release##Name##ArrayElements)
    CHECK_ELEMENTS(Boolean);
    CHECK_ELEMENTS(Byte);
    CHECK_ELEMENTS(Char);
    CHECK_ELEMENTS(Short);
    CHECK_ELEMENTS(Int);
    CHECK_ELEMENTS(Long);
    CHECK_ELEMENTS(Float);
    CHECK_ELEMENTS(Double);
#undef CHECK_ELEMENTS

    auto array = e->NewLongArray(1);
    auto data = e->GetLongArrayElements(array, nullptr);
    data[0] = 87;
    auto global = static_cast<jlongArray>(e->NewGlobalRef(array));
    e->DeleteLocalRef(array);
    jbyteArray local{};
    std::thread worker([&] {
        auto env = stain_env();
        local = env->NewByteArray(8);
        jlong value{};
        env->GetLongArrayRegion(global, 0, 1, &value);
        CHECK(value == 87);
        env->DeleteGlobalRef(global);
        CHECK(stain_vm()->DetachCurrentThread() == JNI_OK);
    });
    worker.join();
    CHECK(e->GetObjectRefType(local) == JNIInvalidRefType);
    CHECK(e->GetArrayLength(array) == 1 && data[0] == 87);
    e->ReleaseLongArrayElements(array, data, 0);
    CHECK(e->GetObjectRefType(array) == JNIInvalidRefType);

    auto bytes = e->NewByteArray(8);
    auto weak = e->NewWeakGlobalRef(bytes);
    e->DeleteLocalRef(bytes);
    auto copy = static_cast<jbyteArray>(e->NewLocalRef(weak));
    e->DeleteWeakGlobalRef(weak);
    CHECK(e->GetArrayLength(copy) == 8);
    e->DeleteLocalRef(copy);
    CHECK(e->GetObjectRefType(bytes) == JNIInvalidRefType);
}

static void check_stored_arrays(JNIEnv* e, jclass cls) {
    auto ints = e->NewIntArray(3);
    auto matrix = e->NewObjectArray(2, e->FindClass("[I"), ints);
    e->DeleteLocalRef(ints);
    // Each occupied slot holds a reference. A read creates its own local.
    e->SetObjectArrayElement(matrix, 0, nullptr);
    auto read = static_cast<jintArray>(e->GetObjectArrayElement(matrix, 1));
    CHECK(read == ints && e->GetArrayLength(read) == 3);
    e->SetObjectArrayElement(matrix, 1, nullptr);
    CHECK(e->GetArrayLength(read) == 3);
    e->DeleteLocalRef(read);
    CHECK(e->GetObjectRefType(ints) == JNIInvalidRefType);
    CHECK(!e->GetObjectArrayElement(matrix, -1) && e->ExceptionCheck());
    e->ExceptionClear();
    e->SetObjectArrayElement(matrix, 2, nullptr);
    CHECK(e->ExceptionCheck());
    e->ExceptionClear();

    auto other = e->NewIntArray(5);
    e->SetObjectArrayElement(matrix, 0, other);
    e->SetObjectArrayElement(matrix, 0, other);
    e->DeleteLocalRef(other);
    auto field = e->GetFieldID(cls, "matrix", "[[I");
    auto holder = stain_local_object(fixture);
    e->SetObjectField(holder, field, matrix);
    e->DeleteLocalRef(matrix);
    auto copy = static_cast<jobjectArray>(e->GetObjectField(holder, field));
    CHECK(copy == matrix && e->GetArrayLength(copy) == 2);
    e->DeleteLocalRef(holder);
    auto global = e->GetStaticFieldID(cls, "shared", "Ljava/lang/Object;");
    e->SetStaticObjectField(cls, global, copy);
    e->DeleteLocalRef(copy);
    CHECK(e->GetArrayLength(other) == 5);
    e->SetStaticObjectField(cls, global, nullptr);
    CHECK(e->GetObjectRefType(matrix) == JNIInvalidRefType);
    CHECK(e->GetObjectRefType(other) == JNIInvalidRefType);
}

static void check_shared_array(JNIEnv* e) {
    auto cls = e->FindClass("java/lang/Class");
    auto array = e->NewObjectArray(1, cls, e->FindClass(fixture));
    auto shared = static_cast<jobjectArray>(e->NewGlobalRef(array));
    CHECK(e->GetObjectRefType(shared) == JNIGlobalRefType);
    std::latch start(2);
    auto exchange = [&](JNIEnv* env, int offset) {
        auto first = env->FindClass(fixture);
        auto second = env->FindClass("test/Other");
        start.arrive_and_wait();
        for (int i = 0; i < 128; ++i) {
            env->SetObjectArrayElement(shared, 0, (i + offset) % 2 ? first : second);
            auto value = env->GetObjectArrayElement(shared, 0);
            CHECK(value == first || value == second);
        }
    };
    std::thread worker([&] {
        exchange(stain_env(), 1);
        CHECK(stain_vm()->DetachCurrentThread() == JNI_OK);
    });
    exchange(e, 0);
    worker.join();
    e->DeleteGlobalRef(shared);
    CHECK(e->GetObjectRefType(array) == JNILocalRefType);
}

static void check_interning(JNIEnv* e) {
    constexpr auto owner = "test/LongLivedActivity";
    constexpr auto member = "getActivityWindow";
    constexpr auto descriptor = "()Ljava/lang/Object;";
    std::string cls(owner), name(member), sig(descriptor);
    auto c = e->FindClass(cls.c_str());
    auto activity = stain_object(owner);
    auto m = e->GetMethodID(c, name.c_str(), sig.c_str());
    auto f = e->GetFieldID(c, name.c_str(), "I");
    // Caller-owned strings may change as soon as a lookup returns.
    cls[0] = name[0] = sig[0] = 'x';
    CHECK(e->FindClass(owner) == c);
    CHECK(e->GetMethodID(c, member, descriptor) == m);
    CHECK(e->GetStaticMethodID(c, member, descriptor) != m);
    CHECK(e->GetMethodID(c, member, "(I)Ljava/lang/Object;") != m);
    CHECK(e->GetStaticFieldID(c, member, "I") != f);
    CHECK(e->GetFieldID(c, member, "F") != f);

    // Grow the registry and evict recent entries while other threads read it.
    std::thread workers[4];
    for (auto& worker : workers) worker = std::thread([=] {
        auto env = stain_env();
        for (int i = 0; i < 128; ++i) {
            auto other = env->FindClass(("test/Other" + std::to_string(i)).c_str());
            CHECK(env->GetObjectClass(other) == env->FindClass("java/lang/Class"));
            CHECK(env->GetObjectClass(activity) == c);
            CHECK(env->GetMethodID(other, member, descriptor) != m);
            CHECK(env->GetFieldID(other, member, "I") != f);
            CHECK(env->FindClass(owner) == c);
            CHECK(env->GetMethodID(c, member, descriptor) == m);
            CHECK(env->GetFieldID(c, member, "I") == f);
        }
        CHECK(stain_vm()->DetachCurrentThread() == JNI_OK);
    });
    for (auto& worker : workers) worker.join();
}

static void check_threads(JNIEnv* e, jclass c) {
    JavaVM* vm{};
    CHECK(e->GetJavaVM(&vm) == JNI_OK && vm == stain_vm());
    e->ThrowNew(e->FindClass("test/Error"), "fixture");
    std::thread worker([=] {
        void* ptr{};
        CHECK(vm->GetEnv(&ptr, JNI_VERSION_1_6) == JNI_EDETACHED);
        CHECK(vm->AttachCurrentThread(&ptr, nullptr) == JNI_OK && ptr && ptr != e);
        auto local = static_cast<JNIEnv*>(ptr);
        CHECK(local == stain_env() && !local->ExceptionCheck());
        CHECK(local->FindClass(fixture) == c);
        CHECK(local->MonitorEnter(c) == JNI_OK);
        CHECK(local->MonitorExit(c) == JNI_OK);
        CHECK(vm->DetachCurrentThread() == JNI_OK);
        CHECK(vm->GetEnv(&ptr, JNI_VERSION_1_6) == JNI_EDETACHED);
    });
    worker.join();
    CHECK(e->ExceptionCheck());
    e->ExceptionClear();
}

int main() {
    auto e = stain_env();
    auto c = e->FindClass(fixture);
    check_dispatch(e, c);
    check_allocations(e, c);
    check_data(e);
    check_array_lifetime(e);
    check_stored_arrays(e, c);
    check_shared_array(e);
    check_handle_storage(e);
    check_local_wrappers(e, c);
    check_exception_lifetime(e);
    check_temporary_string(e);
    check_temporary_bytes(e);
    check_conversion_sources(e);
    check_interning(e);
    check_threads(e, c);
    check_local_copies(e);
    check_local_cleanup(e);
    check_late_detach(e, c);
    CHECK(!e->DefineClass(fixture, nullptr, nullptr, 0));
    CHECK(e->ExceptionCheck());
    e->ExceptionClear();
    char name[] = "foo", sig[] = "()V", other[] = "(I)V";
    auto addr = reinterpret_cast<void*>(+[](JNIEnv*, jobject) {});
    auto addr2 = reinterpret_cast<void*>(+[](JNIEnv*, jobject, jint) {});
    JNINativeMethod native[]{ {name, sig, addr}, {name, other, addr2} };
    CHECK(e->RegisterNatives(c, native, 1) == JNI_OK);
    CHECK(stain_native(fixture, name) == addr);
    CHECK(e->RegisterNatives(c, native, 2) == JNI_OK);
    CHECK(!stain_native(fixture, name));
    CHECK(stain_native(fixture, name, other) == addr2);
    CHECK(e->UnregisterNatives(c) == JNI_OK && !stain_native(fixture, name, other));
}
