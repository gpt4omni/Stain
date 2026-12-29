#include "jni_vm.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>

struct Member {
    std::string owner, name, signature;
    bool is_static;

    using Key = std::tuple<std::string_view, std::string_view, std::string_view, bool>;
    operator Key() const { return {owner, name, signature, is_static}; }
    struct Less {
        using is_transparent = void;
        bool operator()(Key a, Key b) const { return a < b; }
    };
};

struct _jmethodID { const Member* member; };
struct _jfieldID { const Member* member; };

namespace {
// A lookup retains its object even if the host releases a temporary string
// concurrently. No registry lock is held while running adapter code.
struct Object {
    explicit Object(std::string_view type) : name(type) {}
    std::string name;
    bool is_class = false;
    std::shared_ptr<void> payload;
    jsize length = -1;
    void* address = nullptr;
    jlong capacity = -1;
    std::recursive_mutex monitor;
};

struct TemporaryBytes {
    jstring source;
    size_t globals = 0, borrows = 0;
};

struct Registry {
    std::mutex lock;
    std::unordered_map<jobject, std::shared_ptr<Object>> objects;
    std::unordered_map<jobject, TemporaryBytes> temporary_bytes;
    struct Refs { size_t locals = 1, globals = 0, borrows = 0; };
    std::unordered_map<jobject, Refs> snapshots;
    std::unordered_map<std::string_view, jclass> classes;
    std::map<Member, _jmethodID, Member::Less> methods;
    std::map<Member, _jfieldID, Member::Less> fields;
    std::map<std::pair<jobject, jfieldID>, jvalue> values;
    std::map<std::tuple<std::string, std::string, std::string>, void*> natives;

    template<class Handle>
    Handle create(std::string_view name) {
        // Keeping the typed JNI handle in the object preserves its address
        // for every outstanding lookup without a second allocation.
        struct Entry : Object {
            using Object::Object;
            std::remove_pointer_t<Handle> handle;
        };
        auto o = std::make_shared<Entry>(name);
        auto h = &o->handle;
        objects.emplace(h, std::move(o));
        return h;
    }
};

Registry& registry() {
    static Registry instance;
    return instance;
}

thread_local bool attached;
thread_local jthrowable pending;
// Only snapshots and temporary byte arrays have local cleanup. These
// flags avoid locking for ordinary handles. Registry updates are serialized
// and precede handing each reference to its caller.
std::atomic<bool> has_snapshots{}, has_temporary_bytes{};
struct Monitor {
    std::shared_ptr<Object> object;
    size_t depth = 0;
};
// A pthread key may call DetachCurrentThread after C++ thread-local
// destructors. Retire the frames while they are still alive and make that
// later detach a no-op for reference cleanup.
struct ThreadRefs;
thread_local ThreadRefs* active_refs;
struct ThreadRefs {
    std::vector<std::unordered_map<jobject, size_t>> frames{1};
    std::unordered_map<jobject, Monitor> held;

    ThreadRefs() { active_refs = this; }
    ~ThreadRefs() { clear(); active_refs = nullptr; }
    void clear();
    void pop_locked(Registry& r);
};
thread_local ThreadRefs thread_refs;

std::shared_ptr<Object> lookup(jobject obj) {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto it = r.objects.find(obj);
    return it == r.objects.end() ? nullptr : it->second;
}

template<class Handle, bool local = false>
Handle make(std::string_view name, std::shared_ptr<void> payload = {}, jsize length = -1) {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto h = r.create<Handle>(name);
    auto& o = *r.objects.at(h);
    o.payload = std::move(payload);
    o.length = length;
    if constexpr (local) {
        r.snapshots.try_emplace(h);
        has_snapshots.store(true, std::memory_order_relaxed);
        ++thread_refs.frames.back()[h];
    }
    return h;
}

void raise(const char* type) {
    pending = make<jthrowable>(type);
}

jclass find_class(JNIEnv*, const char* name) {
    if (!name || !*name) return nullptr;
    // Only interned classes and IDs enter these bounded per-thread caches.
    // Never retain caller-owned names or temporary object handles.
    struct Hit { std::string_view name; jclass cls; };
    thread_local Hit recent[8]{};
    thread_local unsigned next;
    const std::string_view key(name);
    for (const auto& h : recent) if (h.name == key) return h.cls;
    auto& r = registry();
    std::lock_guard guard(r.lock);
    if (auto it = r.classes.find(key); it != r.classes.end()) {
        recent[next++ % std::size(recent)] = {it->first, it->second};
        return it->second;
    }
    auto cls = r.create<jclass>(name);
    auto& o = *r.objects.at(cls);
    o.is_class = true;
    // Class names are immutable and owned by the interned class object.
    r.classes.emplace(o.name, cls);
    recent[next++ % std::size(recent)] = {o.name, cls};
    return cls;
}

jclass object_class(JNIEnv* env, jobject obj) {
    auto o = lookup(obj);
    return o ? find_class(env, o->is_class ? "java/lang/Class" : o->name.c_str()) : nullptr;
}

jboolean assignable(JNIEnv* env, jclass sub, jclass parent) {
    return sub && (sub == parent || parent == find_class(env, "java/lang/Object"));
}

template<class Id>
Id member_id(jclass cls, const char* name, const char* sig, bool is_static) {
    if (!cls || !name || !sig) return nullptr;
    struct Hit { jclass cls; Id id; };
    thread_local Hit recent[8]{};
    thread_local unsigned next;
    const std::string_view method(name), signature(sig);
    for (const auto& h : recent) {
        if (h.cls == cls && h.id->member->is_static == is_static &&
            h.id->member->name == method && h.id->member->signature == signature)
            return h.id;
    }
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto c = r.objects.find(cls);
    if (c == r.objects.end()) return nullptr;
    const auto& owner = c->second->name;
    Member::Key key{owner, name, sig, is_static};
    auto insert = [&](auto& table) {
        auto it = table.lower_bound(key);
        if (it == table.end() || table.key_comp()(key, it->first)) {
            it = table.try_emplace(it, Member{owner, name, sig, is_static});
            it->second.member = &it->first;
        }
        if (c->second->is_class) recent[next++ % std::size(recent)] = {cls, &it->second};
        return &it->second;
    };
    if constexpr (std::is_same_v<Id, jfieldID>) return insert(r.fields);
    else return insert(r.methods);
}

jvalue read_field(JNIEnv* env, jobject obj, jfieldID id) {
    if (!obj || !id) return {.j = 0};
    auto& r = registry();
    {
        std::lock_guard guard(r.lock);
        auto it = r.values.find({obj, id});
        if (it != r.values.end()) return it->second;
    }
    const auto& m = *id->member;
    return stain_call(env, obj, m.owner.c_str(), m.name.c_str(), m.signature.c_str(), nullptr);
}

void write_field(jobject obj, jfieldID id, jvalue value) {
    if (!obj || !id) return;
    auto& r = registry();
    std::lock_guard guard(r.lock);
    r.values[{obj, id}] = value;
}

jvalue invoke(JNIEnv* env, jobject obj, jmethodID id, const jvalue* args) {
    if (!obj || !id) return {.j = 0};
    const auto& m = *id->member;
    return stain_call(env, obj, m.owner.c_str(), m.name.c_str(), m.signature.c_str(), args);
}

// Each array descriptor consumes a single reference, regardless of rank.
// Narrow integers and floats undergo C's default argument promotions.
jvalue invoke_v(JNIEnv* env, jobject obj, jmethodID id, va_list args) {
    if (!id) return {.j = 0};
    const char* p = id->member->signature.c_str();
    if (*p++ != '(') return {.j = 0};
    // JNI signatures cannot contain more than 255 arguments. Keep the
    // common path small, including for nested calls on native threads.
    constexpr size_t max_args = 255;
    jvalue local[16];
    std::unique_ptr<jvalue[]> overflow;
    jvalue* values = local;
    size_t count = 0;
    while (*p && *p != ')') {
        if (count == max_args) return {.j = 0};
        if (count == std::size(local)) {
            overflow = std::make_unique_for_overwrite<jvalue[]>(max_args);
            values = overflow.get();
            std::copy_n(local, count, values);
        }
        jvalue v{.j = 0};
        bool array = *p == '[';
        while (*p == '[') ++p;
        char type = *p++;
        if (type == 'L') {
            p = std::strchr(p, ';');
            if (!p) return {.j = 0};
            ++p;
        }
        if (!type) return {.j = 0};
        switch (array ? 'L' : type) {
            case 'L': v.l = va_arg(args, jobject); break;
            case 'Z': v.z = va_arg(args, int); break;
            case 'B': v.b = va_arg(args, int); break;
            case 'S': v.s = va_arg(args, int); break;
            case 'C': v.c = va_arg(args, int); break;
            case 'I': v.i = va_arg(args, jint); break;
            case 'J': v.j = va_arg(args, jlong); break;
            case 'F': v.f = va_arg(args, double); break;
            case 'D': v.d = va_arg(args, double); break;
            default: return {.j = 0};
        }
        values[count++] = v;
    }
    return *p == ')' ? invoke(env, obj, id, count ? values : nullptr) : jvalue{.j = 0};
}

template<typename T, auto Slot, typename Receiver>
struct Calls {
    static T result(jvalue value) {
        if constexpr (!std::is_void_v<T>) return value.*Slot;
    }
    static T array(JNIEnv* e, Receiver o, jmethodID m, const jvalue* args) {
        return result(invoke(e, o, m, args));
    }
    static T list(JNIEnv* e, Receiver o, jmethodID m, va_list args) {
        return result(invoke_v(e, o, m, args));
    }
    static T variadic(JNIEnv* e, Receiver o, jmethodID m, ...) {
        va_list args;
        va_start(args, m);
        auto value = invoke_v(e, o, m, args);
        va_end(args);
        return result(value);
    }
    static T nonvirtual(JNIEnv* e, jobject o, jclass, jmethodID m, ...) {
        va_list args;
        va_start(args, m);
        auto value = invoke_v(e, o, m, args);
        va_end(args);
        return result(value);
    }
};

jobject construct_v(JNIEnv* e, jclass c, jmethodID m, va_list args) {
    auto obj = e->AllocObject(c);
    invoke_v(e, obj, m, args);
    return pending ? nullptr : obj;
}

jobject construct(JNIEnv* e, jclass c, jmethodID m, ...) {
    va_list args;
    va_start(args, m);
    auto obj = construct_v(e, c, m, args);
    va_end(args);
    return obj;
}

// Modified UTF-8 encodes NUL in two bytes and surrogate halves separately.
template<class Output>
void encode(const jchar* chars, jsize length, Output out) {
    for (jsize i = 0; i < length; ++i) {
        unsigned c = chars[i];
        if (c && c < 128) *out++ = char(c);
        else {
            if (c < 2048) *out++ = char(192 | (c >> 6));
            else {
                *out++ = char(224 | (c >> 12));
                *out++ = char(128 | ((c >> 6) & 63));
            }
            *out++ = char(128 | (c & 63));
        }
    }
}

struct Text {
    std::vector<jchar> chars;
    std::string utf;

    // Counters and registry removal are serialized by Registry::lock.
    size_t globals = 0, wide_borrows = 0, utf_borrows = 0;
    bool released = false;

    ~Text() {
        if (!utf.empty()) explicit_bzero(utf.data(), utf.size());
        if (!chars.empty()) explicit_bzero(chars.data(), chars.size() * sizeof(jchar));
    }
};

std::shared_ptr<Text> text_locked(Registry& r, jobject obj) {
    auto it = r.objects.find(obj);
    if (it == r.objects.end() || it->second->name != "java/lang/String") return {};
    return std::static_pointer_cast<Text>(it->second->payload);
}

// A shared snapshot keeps region and length reads safe. Raw buffers returned
// to callers additionally pin the registry entry until JNI Release*.
std::shared_ptr<Text> text(jstring str, size_t Text::*borrow = nullptr) {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto s = text_locked(r, str);
    if (s && borrow) ++(s.get()->*borrow);
    return s;
}

enum class Drop { Host, Global, Wide, Utf, Local, Bytes };

// Only host snapshots opt into local frame management. Retire their
// fields too, before a later allocation can reuse the address.
void drop_snapshot_locked(Registry& r, jobject obj, Drop kind, size_t count = 1) {
    auto it = r.snapshots.find(obj);
    if (it == r.snapshots.end()) return;
    auto& refs = it->second;
    if (kind == Drop::Local) refs.locals -= count;
    if (kind == Drop::Global && refs.globals) --refs.globals;
    if (kind == Drop::Bytes && refs.borrows) --refs.borrows;
    if (refs.locals || refs.globals || refs.borrows) return;
    auto field = r.values.lower_bound({obj, nullptr});
    while (field != r.values.end() && field->first.first == obj) field = r.values.erase(field);
    r.snapshots.erase(it);
    if (r.snapshots.empty()) has_snapshots.store(false, std::memory_order_relaxed);
    r.objects.erase(obj);
}

void ThreadRefs::pop_locked(Registry& r) {
    for (auto [obj, count] : frames.back()) drop_snapshot_locked(r, obj, Drop::Local, count);
    if (frames.size() > 1) frames.pop_back();
    else frames.back().clear();
}

void ThreadRefs::clear() {
    for (auto& [obj, monitor] : held)
        for (size_t i = 0; i < monitor.depth; ++i) monitor.object->monitor.unlock();
    held.clear();
    if (frames.size() == 1 && frames.back().empty()) return;
    auto& r = registry();
    std::lock_guard guard(r.lock);
    while (frames.size() > 1) pop_locked(r);
    pop_locked(r);
}

// A local conversion belongs to the synchronous call that supplied the
// source. Explicit DeleteLocalRef may end it earlier. A retained array or
// character pointer can outlive both the source string and that call.
void drop_bytes_locked(Registry& r, jobject obj, Drop kind, const void* data = nullptr) {
    auto it = r.temporary_bytes.find(obj);
    if (it == r.temporary_bytes.end()) return;
    auto& b = it->second;
    if (kind == Drop::Local) b.source = nullptr;
    if (kind == Drop::Global && b.globals) --b.globals;
    if (kind == Drop::Bytes && b.borrows && data == r.objects.at(obj)->payload.get()) --b.borrows;
    if (!b.source && !b.globals && !b.borrows) {
        r.temporary_bytes.erase(it);
        if (r.temporary_bytes.empty()) has_temporary_bytes.store(false, std::memory_order_relaxed);
        r.objects.erase(obj);
    }
}

void drop_string(jobject obj, Drop kind, const void* data = nullptr) {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto s = text_locked(r, obj);
    if (!s) {
        if (kind == Drop::Global) drop_snapshot_locked(r, obj, kind);
        if (kind == Drop::Local && r.snapshots.contains(obj)) {
            for (auto frame = thread_refs.frames.rbegin(); frame != thread_refs.frames.rend(); ++frame) {
                auto local = frame->find(obj);
                if (local == frame->end()) continue;
                if (!--local->second) frame->erase(local);
                drop_snapshot_locked(r, obj, kind);
                break;
            }
        }
        drop_bytes_locked(r, obj, kind, data);
        return;
    }
    switch (kind) {
        case Drop::Host: s->released = true; break;
        case Drop::Global:
            if (s->globals) --s->globals;
            break;
        case Drop::Wide:
            if (s->wide_borrows && data == s->chars.data()) --s->wide_borrows;
            break;
        case Drop::Utf:
            if (s->utf_borrows && data == s->utf.data()) --s->utf_borrows;
            break;
        case Drop::Bytes:
        case Drop::Local: return;
    }
    if (s->released && !s->globals && !s->wide_borrows && !s->utf_borrows) {
        for (auto it = r.temporary_bytes.begin(); it != r.temporary_bytes.end();) {
            auto current = it++;
            if (current->second.source == obj) drop_bytes_locked(r, current->first, Drop::Local);
        }
        r.objects.erase(obj);
    }
}

jstring finish_string(const std::shared_ptr<Text>& s) {
    auto length = static_cast<jsize>(s->chars.size());
    s->chars.push_back(0);
    // Reserve before writing to avoid leaving copies in old allocations.
    s->utf.reserve(size_t(length) * 3);
    encode(s->chars.data(), length, std::back_inserter(s->utf));
    return make<jstring>("java/lang/String", s, length);
}

jstring new_string(JNIEnv*, const jchar* chars, jsize length) {
    if (length < 0 || (!chars && length)) return nullptr;
    auto s = std::make_shared<Text>();
    s->chars.reserve(size_t(length) + 1);
    if (length) s->chars.insert(s->chars.end(), chars, chars + length);
    return finish_string(s);
}

jstring new_utf(JNIEnv*, const char* utf) {
    if (!utf) return nullptr;
    auto s = std::make_shared<Text>();
    auto& out = s->chars;
    const size_t length = std::strlen(utf);
    auto* p = reinterpret_cast<const unsigned char*>(utf);
    if (std::all_of(p, p + length, [](unsigned char c) { return c < 128; })) {
        // ASCII needs only widening and already matches modified UTF-8.
        out.assign(p, p + length + 1);
        s->utf.assign(utf, length);
        return make<jstring>("java/lang/String", s, static_cast<jsize>(length));
    }
    out.reserve(length + 1);
    while (*p) {
        unsigned c = *p++;
        if (c >= 128) {
            int remaining = c < 192 || c >= 245 ? 0 : c < 224 ? 1 : c < 240 ? 2 : 3;
            c = remaining ? c & (63 >> remaining) : 0xfffd;
            while (remaining--) {
                if ((*p & 192) != 128) { c = 0xfffd; break; }
                c = (c << 6) | (*p++ & 63);
            }
        }
        if (c > 0x10ffff) c = 0xfffd;
        if (c > 0xffff) {
            c -= 0x10000;
            out.push_back(0xd800 | (c >> 10));
            c = 0xdc00 | (c & 1023);
        }
        out.push_back(c);
    }
    return finish_string(s);
}

bool in_bounds(jsize size, jsize offset, jsize count, const char* error) {
    if (offset >= 0 && count >= 0 && offset <= size && count <= size - offset) return true;
    raise(error);
    return false;
}

template<class T, class Array, bool local = false>
Array new_array(jsize n, std::string_view name, T initial = {}) {
    if (n < 0) {
        raise("java/lang/NegativeArraySizeException");
        return nullptr;
    }
    std::shared_ptr<T[]> data(new T[n]);
    std::fill_n(data.get(), n, initial);
    return make<Array, local>(name, data, n);
}

void* primitive_elements(jarray array, jboolean* copy, const char* expected = nullptr) {
    if (copy) *copy = JNI_FALSE;
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto it = r.objects.find(array);
    if (it == r.objects.end()) return nullptr;
    auto& o = *it->second;
    if (o.name.size() != 2 || o.name[0] != '[' || (expected && o.name != expected)) return nullptr;
    if (auto b = r.temporary_bytes.find(array); b != r.temporary_bytes.end()) ++b->second.borrows;
    if (auto s = r.snapshots.find(array); s != r.snapshots.end()) ++s->second.borrows;
    return o.payload.get();
}

void release_elements(jarray array, void* data) {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    drop_bytes_locked(r, array, Drop::Bytes, data);
    if (r.snapshots.contains(array) && r.objects.at(array)->payload.get() == data)
        drop_snapshot_locked(r, array, Drop::Bytes);
}

template<class T>
std::shared_ptr<T> region(jarray a, jsize offset, jsize count, const char* expected = nullptr) {
    auto o = lookup(a);
    if (!o || !o->payload || !o->name.starts_with('[')) return nullptr;
    if (expected ? o->name != expected : o->name.size() <= 2) return nullptr;
    if (!in_bounds(o->length, offset, count, "java/lang/ArrayIndexOutOfBoundsException")) return nullptr;
    return {o->payload, static_cast<T*>(o->payload.get()) + offset};
}

jint register_natives(JNIEnv*, jclass cls, const JNINativeMethod* methods, jint count) {
    if (!cls || count < 0 || (count && !methods)) return JNI_ERR;
    for (jint i = 0; i < count; ++i)
        if (!methods[i].name || !methods[i].signature || !methods[i].fnPtr) return JNI_ERR;
    const char* name = stain_class(cls);
    auto& r = registry();
    std::lock_guard guard(r.lock);
    for (jint i = 0; i < count; ++i) {
        auto& m = methods[i];
        r.natives[{name, m.name, m.signature}] = m.fnPtr;
    }
    return JNI_OK;
}

jint unregister_natives(JNIEnv*, jclass cls) {
    const char* name = stain_class(cls);
    auto& r = registry();
    std::lock_guard guard(r.lock);
    std::erase_if(r.natives, [&](const auto& item) { return std::get<0>(item.first) == name; });
    return JNI_OK;
}

JNINativeInterface_ build_table() {
    JNINativeInterface_ t{};
    t.GetVersion = [](JNIEnv*) { return JNI_VERSION_1_6; };
    t.DefineClass = [](JNIEnv*, const char*, jobject, const jbyte*, jsize) -> jclass {
        raise("java/lang/UnsupportedOperationException");
        return nullptr;
    };
#ifdef JNI_VERSION_9
    t.GetModule = [](JNIEnv*, jclass) -> jobject { return nullptr; };
#endif
#ifdef JNI_VERSION_21
    t.IsVirtualThread = [](JNIEnv*, jobject) -> jboolean { return JNI_FALSE; };
#endif
#ifdef JNI_VERSION_24
    t.GetStringUTFLengthAsLong = [](JNIEnv*, jstring s) -> jlong {
        auto p = text(s);
        return p ? p->utf.size() : 0;
    };
#endif
    t.FindClass = find_class;
    t.GetObjectClass = object_class;
    t.GetSuperclass = [](JNIEnv* e, jclass c) -> jclass {
        auto root = e->FindClass("java/lang/Object");
        return !c || c == root ? nullptr : root;
    };
    t.IsAssignableFrom = assignable;
    t.IsInstanceOf = [](JNIEnv* e, jobject o, jclass c) -> jboolean {
        return !o || assignable(e, object_class(e, o), c);
    };
    t.IsSameObject = [](JNIEnv*, jobject a, jobject b) -> jboolean { return a == b; };
    t.NewGlobalRef = [](JNIEnv*, jobject obj) -> jobject {
        auto& r = registry();
        std::lock_guard guard(r.lock);
        if (auto s = text_locked(r, obj)) ++s->globals;
        if (auto it = r.temporary_bytes.find(obj); it != r.temporary_bytes.end()) ++it->second.globals;
        if (auto it = r.snapshots.find(obj); it != r.snapshots.end()) ++it->second.globals;
        return r.objects.contains(obj) ? obj : nullptr;
    };
    t.DeleteGlobalRef = [](JNIEnv*, jobject obj) { drop_string(obj, Drop::Global); };
    t.NewWeakGlobalRef = [](JNIEnv*, jobject o) { return o; };
    t.NewLocalRef = [](JNIEnv*, jobject o) {
        if (!has_snapshots.load(std::memory_order_relaxed)) return o;
        auto& r = registry();
        std::lock_guard guard(r.lock);
        if (auto it = r.snapshots.find(o); it != r.snapshots.end()) {
            ++it->second.locals;
            ++thread_refs.frames.back()[o];
        }
        return o;
    };
    t.DeleteWeakGlobalRef = [](JNIEnv*, jobject) {};
    t.DeleteLocalRef = [](JNIEnv*, jobject obj) {
        if (has_snapshots.load(std::memory_order_relaxed) || has_temporary_bytes.load(std::memory_order_relaxed))
            drop_string(obj, Drop::Local);
    };
    t.GetObjectRefType = [](JNIEnv*, jobject o) {
        auto& r = registry();
        std::lock_guard guard(r.lock);
        if (auto s = text_locked(r, o); s && s->globals) return JNIGlobalRefType;
        if (auto it = r.temporary_bytes.find(o); it != r.temporary_bytes.end() && it->second.globals)
            return JNIGlobalRefType;
        if (auto it = r.snapshots.find(o); it != r.snapshots.end() && it->second.globals)
            return JNIGlobalRefType;
        return r.objects.contains(o) ? JNILocalRefType : JNIInvalidRefType;
    };
    t.EnsureLocalCapacity = [](JNIEnv*, jint n) { return n < 0 ? JNI_ERR : JNI_OK; };
    t.PushLocalFrame = [](JNIEnv*, jint n) {
        if (n < 0) return JNI_ERR;
        thread_refs.frames.emplace_back();
        return JNI_OK;
    };
    t.PopLocalFrame = [](JNIEnv*, jobject result) {
        if (thread_refs.frames.size() == 1) return result;
        if (thread_refs.frames.back().empty() && (!result || !has_snapshots.load(std::memory_order_relaxed))) {
            thread_refs.frames.pop_back();
            return result;
        }
        auto& r = registry();
        std::lock_guard guard(r.lock);
        if (auto it = r.snapshots.find(result); it != r.snapshots.end()) {
            ++it->second.locals;
            ++thread_refs.frames[thread_refs.frames.size() - 2][result];
        }
        thread_refs.pop_locked(r);
        return result;
    };
    t.Throw = [](JNIEnv*, jthrowable obj) { pending = obj; return obj ? JNI_OK : JNI_ERR; };
    t.ThrowNew = [](JNIEnv*, jclass c, const char*) { raise(stain_class(c)); return JNI_OK; };
    t.ExceptionOccurred = [](JNIEnv*) { return pending; };
    t.ExceptionCheck = [](JNIEnv*) -> jboolean { return pending != nullptr; };
    t.ExceptionClear = [](JNIEnv*) { pending = nullptr; };
    t.ExceptionDescribe = [](JNIEnv*) {
        if (pending) std::fprintf(stderr, "JNI exception %s\n", stain_class(pending));
        pending = nullptr;
    };
    t.FatalError = [](JNIEnv*, const char* msg) {
        std::fprintf(stderr, "JNI fatal error %s\n", msg ? msg : "");
        std::abort();
    };
    t.AllocObject = [](JNIEnv*, jclass c) { return stain_object(stain_class(c)); };
    t.NewObject = construct;
    t.NewObjectV = construct_v;
    t.NewObjectA = [](JNIEnv* e, jclass c, jmethodID m, const jvalue* args) {
        auto o = e->AllocObject(c);
        invoke(e, o, m, args);
        return pending ? nullptr : o;
    };
    t.GetMethodID = [](JNIEnv*, jclass c, const char* name, const char* sig) {
        return member_id<jmethodID>(c, name, sig, false);
    };
    t.GetStaticMethodID = [](JNIEnv*, jclass c, const char* name, const char* sig) {
        return member_id<jmethodID>(c, name, sig, true);
    };
    t.GetFieldID = [](JNIEnv*, jclass c, const char* name, const char* sig) {
        return member_id<jfieldID>(c, name, sig, false);
    };
    t.GetStaticFieldID = [](JNIEnv*, jclass c, const char* name, const char* sig) {
        return member_id<jfieldID>(c, name, sig, true);
    };
    t.ToReflectedMethod = [](JNIEnv*, jclass, jmethodID id, jboolean) -> jobject {
        if (!id) return nullptr;
        const char* type = id->member->name == "<init>" ? "java/lang/reflect/Constructor"
                                                        : "java/lang/reflect/Method";
        return make<jobject>(type, std::make_shared<jmethodID>(id));
    };
    t.ToReflectedField = [](JNIEnv*, jclass, jfieldID id, jboolean) {
        return id ? make<jobject>("java/lang/reflect/Field", std::make_shared<jfieldID>(id)) : nullptr;
    };
    t.FromReflectedMethod = [](JNIEnv*, jobject obj) -> jmethodID {
        auto o = lookup(obj);
        if (!o || !o->payload || (o->name != "java/lang/reflect/Method" &&
                                  o->name != "java/lang/reflect/Constructor")) return nullptr;
        return *static_cast<jmethodID*>(o->payload.get());
    };
    t.FromReflectedField = [](JNIEnv*, jobject obj) -> jfieldID {
        auto o = lookup(obj);
        if (!o || !o->payload || o->name != "java/lang/reflect/Field") return nullptr;
        return *static_cast<jfieldID*>(o->payload.get());
    };

#define CALLS(Name, T, slot) \
    t.Call##Name##Method = Calls<T, slot, jobject>::variadic; \
    t.Call##Name##MethodA = Calls<T, slot, jobject>::array; \
    t.Call##Name##MethodV = Calls<T, slot, jobject>::list; \
    t.CallStatic##Name##Method = Calls<T, slot, jclass>::variadic; \
    t.CallStatic##Name##MethodA = Calls<T, slot, jclass>::array; \
    t.CallStatic##Name##MethodV = Calls<T, slot, jclass>::list; \
    t.CallNonvirtual##Name##Method = Calls<T, slot, jobject>::nonvirtual; \
    t.CallNonvirtual##Name##MethodA = [](JNIEnv* e, jobject o, jclass, jmethodID m, const jvalue* a) { \
        return Calls<T, slot, jobject>::array(e, o, m, a); \
    }; \
    t.CallNonvirtual##Name##MethodV = [](JNIEnv* e, jobject o, jclass, jmethodID m, va_list a) { \
        return Calls<T, slot, jobject>::list(e, o, m, a); \
    }
#define ACCESS(Name, T, field) \
    CALLS(Name, T, &jvalue::field); \
    t.Get##Name##Field = [](JNIEnv* e, jobject o, jfieldID f) { return read_field(e,o,f).field; }; \
    t.GetStatic##Name##Field = [](JNIEnv* e, jclass c, jfieldID f) { return read_field(e,c,f).field; }; \
    t.Set##Name##Field = [](JNIEnv*, jobject o, jfieldID f, T v) { write_field(o,f,{.field=v}); }; \
    t.SetStatic##Name##Field = [](JNIEnv*, jclass c, jfieldID f, T v) { write_field(c,f,{.field=v}); }
#define PRIMITIVE(Name, T, field, code) \
    ACCESS(Name, T, field); \
    t.New##Name##Array = [](JNIEnv*, jsize n) { return new_array<T, T##Array>(n, code); }; \
    t.Get##Name##ArrayElements = [](JNIEnv*, T##Array a, jboolean* copy) { \
        return static_cast<T*>(primitive_elements(a, copy, code)); \
    }; \
    t.Release##Name##ArrayElements = [](JNIEnv*, T##Array a, T* p, jint) { \
        if constexpr (std::is_same_v<T, jbyte> || std::is_same_v<T, jfloat>) release_elements(a, p); \
    }; \
    t.Get##Name##ArrayRegion = [](JNIEnv*, T##Array a, jsize i, jsize n, T* buf) { \
        if (auto p = region<T>(a, i, n, code)) std::copy_n(p.get(), n, buf); \
    }; \
    t.Set##Name##ArrayRegion = [](JNIEnv*, T##Array a, jsize i, jsize n, const T* buf) { \
        if (auto p = region<T>(a, i, n, code)) std::copy_n(buf, n, p.get()); \
    }
    CALLS(Void, void, nullptr);
    ACCESS(Object, jobject, l);
    PRIMITIVE(Byte, jbyte, b, "[B");
    PRIMITIVE(Boolean, jboolean, z, "[Z");
    PRIMITIVE(Char, jchar, c, "[C");
    PRIMITIVE(Short, jshort, s, "[S");
    PRIMITIVE(Int, jint, i, "[I");
    PRIMITIVE(Long, jlong, j, "[J");
    PRIMITIVE(Float, jfloat, f, "[F");
    PRIMITIVE(Double, jdouble, d, "[D");
#undef PRIMITIVE
#undef ACCESS
#undef CALLS
    t.GetArrayLength = [](JNIEnv*, jarray a) {
        auto o = lookup(a);
        return o && o->length >= 0 ? o->length : 0;
    };
    t.NewObjectArray = [](JNIEnv*, jsize n, jclass cls, jobject initial) {
        std::string name = stain_class(cls);
        return new_array<jobject, jobjectArray>(n, name.starts_with('[') ? "[" + name : "[L" + name + ";", initial);
    };
    // The region pins storage after releasing the registry lock. Java
    // reference reads and writes are atomic even for ordinary array slots.
    t.GetObjectArrayElement = [](JNIEnv*, jobjectArray a, jsize i) {
        auto p = region<jobject>(a, i, 1);
        return p ? std::atomic_ref(*p).load(std::memory_order_relaxed) : nullptr;
    };
    t.SetObjectArrayElement = [](JNIEnv*, jobjectArray a, jsize i, jobject value) {
        if (auto p = region<jobject>(a, i, 1)) std::atomic_ref(*p).store(value, std::memory_order_relaxed);
    };
    t.GetPrimitiveArrayCritical = [](JNIEnv*, jarray a, jboolean* copy) -> void* {
        return primitive_elements(a, copy);
    };
    t.ReleasePrimitiveArrayCritical = [](JNIEnv*, jarray a, void* p, jint) { release_elements(a, p); };
    t.NewString = new_string;
    t.NewStringUTF = new_utf;
    t.GetStringLength = [](JNIEnv*, jstring s) -> jsize {
        auto p = text(s);
        return p ? p->chars.size() - 1 : 0;
    };
    t.GetStringUTFLength = [](JNIEnv*, jstring s) -> jsize {
        auto p = text(s);
        return p ? p->utf.size() : 0;
    };
    t.GetStringChars = t.GetStringCritical = [](JNIEnv*, jstring s, jboolean* copy) -> const jchar* {
        if (copy) *copy = JNI_FALSE;
        auto p = text(s, &Text::wide_borrows);
        return p ? p->chars.data() : nullptr;
    };
    t.GetStringUTFChars = [](JNIEnv*, jstring s, jboolean* copy) {
        if (copy) *copy = JNI_FALSE;
        auto p = text(s, &Text::utf_borrows);
        return p ? p->utf.c_str() : nullptr;
    };
    t.ReleaseStringChars = t.ReleaseStringCritical = [](JNIEnv*, jstring s, const jchar* p) {
        drop_string(s, Drop::Wide, p);
    };
    t.ReleaseStringUTFChars = [](JNIEnv*, jstring s, const char* p) {
        drop_string(s, Drop::Utf, p);
    };
    t.GetStringRegion = [](JNIEnv*, jstring s, jsize i, jsize n, jchar* buf) {
        auto p = text(s);
        if (!p || !in_bounds(p->chars.size() - 1, i, n, "java/lang/StringIndexOutOfBoundsException")) return;
        if (n) std::copy_n(p->chars.data() + i, n, buf);
    };
    t.GetStringUTFRegion = [](JNIEnv*, jstring s, jsize i, jsize n, char* buf) {
        auto p = text(s);
        if (!p || !in_bounds(p->chars.size() - 1, i, n, "java/lang/StringIndexOutOfBoundsException")) return;
        if (n) encode(p->chars.data() + i, n, buf);
    };
    t.RegisterNatives = register_natives;
    t.UnregisterNatives = unregister_natives;
    t.NewDirectByteBuffer = [](JNIEnv*, void* addr, jlong n) -> jobject {
        if (n < 0 || (!addr && n)) return nullptr;
        auto obj = stain_object("java/nio/DirectByteBuffer");
        auto o = lookup(obj);
        o->address = addr;
        o->capacity = n;
        return obj;
    };
    t.GetDirectBufferAddress = [](JNIEnv*, jobject obj) {
        auto o = lookup(obj);
        return o ? o->address : nullptr;
    };
    t.GetDirectBufferCapacity = [](JNIEnv*, jobject obj) {
        auto o = lookup(obj);
        return o ? o->capacity : -1;
    };
    t.MonitorEnter = [](JNIEnv*, jobject obj) {
        auto o = lookup(obj);
        if (!o) return JNI_ERR;
        o->monitor.lock();
        auto& monitor = thread_refs.held[obj];
        monitor.object = std::move(o);
        ++monitor.depth;
        return JNI_OK;
    };
    t.MonitorExit = [](JNIEnv*, jobject obj) {
        auto it = thread_refs.held.find(obj);
        if (it == thread_refs.held.end()) return JNI_ERR;
        it->second.object->monitor.unlock();
        if (!--it->second.depth) thread_refs.held.erase(it);
        return JNI_OK;
    };
    t.GetJavaVM = [](JNIEnv*, JavaVM** out) {
        if (!out) return JNI_ERR;
        *out = stain_vm();
        return JNI_OK;
    };
    return t;
}

jint attach(JavaVM*, void** out, void*) {
    if (!out) return JNI_ERR;
    *out = stain_env();
    return JNI_OK;
}

jint detach(JavaVM*) {
    if (!attached) return JNI_EDETACHED;
    if (active_refs) active_refs->clear();
    pending = nullptr;
    attached = false;
    return JNI_OK;
}

jint get_env(JavaVM*, void** out, jint version) {
    if (!out) return JNI_ERR;
    *out = nullptr;
    if (version != JNI_VERSION_1_1 && version != JNI_VERSION_1_2 &&
        version != JNI_VERSION_1_4 && version != JNI_VERSION_1_6) return JNI_EVERSION;
    if (!attached) return JNI_EDETACHED;
    *out = stain_env();
    return JNI_OK;
}
} // namespace

JavaVM* stain_vm() {
    static const JNIInvokeInterface_ table{
        nullptr, nullptr, nullptr, [](JavaVM*) { return JNI_ERR; }, attach, detach, get_env, attach
    };
    static JavaVM vm{&table};
    return &vm;
}

JNIEnv* stain_env() {
    static const auto table = build_table();
    thread_local JNIEnv env{&table};
    attached = true;
    return &env;
}

jobject stain_object(const char* name) {
    return name && *name ? make<jobject>(name) : nullptr;
}

jobject stain_local_object(const char* name) {
    return name && *name ? make<jobject, true>(name) : nullptr;
}

jfloatArray stain_local_float_array(jsize n) {
    return new_array<jfloat, jfloatArray, true>(n, "[F");
}

const char* stain_class(jobject obj) {
    auto o = lookup(obj);
    if (o && o->name == "java/lang/String") return "java/lang/String";
    return o ? o->name.c_str() : "";
}

void* stain_native(const char* owner, const char* name, const char* signature) {
    if (!owner || !name) return nullptr;
    auto& r = registry();
    std::lock_guard guard(r.lock);
    if (signature) {
        auto it = r.natives.find({owner, name, signature});
        return it == r.natives.end() ? nullptr : it->second;
    }
    void* result = nullptr;
    for (const auto& [key, fn] : r.natives) {
        if (std::get<0>(key) != owner || std::get<1>(key) != name) continue;
        if (result) return nullptr;
        result = fn;
    }
    return result;
}

void* stain_native(const char* owner, const char* name) {
    return stain_native(owner, name, nullptr);
}

void stain_release_string(jstring value) {
    drop_string(value, Drop::Host);
}

jbyteArray stain_temporary_byte_array(jsize n, jstring source) {
    if (n < 0 || !source) return nullptr;
    auto bytes = std::shared_ptr<jbyte[]>(new jbyte[n](), [n](jbyte* p) {
        explicit_bzero(p, n);
        delete[] p;
    });
    auto& r = registry();
    std::lock_guard guard(r.lock);
    if (!text_locked(r, source)) return nullptr;
    auto array = r.create<jbyteArray>("[B");
    auto& o = *r.objects.at(array);
    o.length = n;
    o.payload = std::move(bytes);
    r.temporary_bytes.emplace(array, TemporaryBytes{source});
    has_temporary_bytes.store(true, std::memory_order_relaxed);
    return array;
}
