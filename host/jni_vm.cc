#include "jni_vm.h"

#include <algorithm>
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
#include <variant>
#include <vector>

struct Member {
    const std::string& owner;
    std::string name, signature;
    bool is_static;

    bool reference_field() const { return signature.starts_with('[') || signature.starts_with('L'); }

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
// An owner pins an object independently of explicit references. Arrays,
// snapshots and conversions in a nested frame start with a local reference.
// The host owns temporary strings. At the root their conversions last
// until the source retires or DeleteLocalRef drops the original result.
enum class Owner : unsigned char { Permanent, Host, Source, None };

// Only root-frame String.getBytes results use this index. Iterators are
// stable across insertions, so deleting one result needs no sibling scan.
using Conversions = std::multimap<jobject, jbyteArray>;

using Handle = std::variant<_jobject, _jclass, _jthrowable, _jstring, _jobjectArray,
                            _jbooleanArray, _jbyteArray, _jcharArray, _jshortArray,
                            _jintArray, _jlongArray, _jfloatArray, _jdoubleArray>;

// A lookup retains its object even if the host releases a temporary string
// concurrently. No registry lock is held while running adapter code.
struct Object {
    Object(std::string_view type, Handle ref) : name(type), handle(ref) {}
    std::string name;
    Handle handle;
    Owner owner = Owner::Permanent; // Mutable under the registry lock.
    jsize length = -1;
    bool is_string() const { return std::holds_alternative<_jstring>(handle); }
    bool is_class() const { return std::holds_alternative<_jclass>(handle); }
    bool is_object_array() const { return std::holds_alternative<_jobjectArray>(handle); }

    // The type of a jstring is implicit. Reuse the literal instead of
    // allocating another class name with each string payload.
    const char* class_name() const { return is_string() ? "java/lang/String" : name.c_str(); }

    // Only read or write these fields while holding the registry lock.
    Conversions::iterator conversion; // Valid only while owned by the source.
    size_t locals = 0, globals = 0, stored = 0, borrows = 0, utf_borrows = 0;
    bool unreferenced() const {
        return owner == Owner::None && !locals && !globals && !stored && !borrows && !utf_borrows;
    }

    std::shared_ptr<void> payload;
    void* address = nullptr;
    jlong capacity = -1;
    std::unique_ptr<std::recursive_mutex> monitor;
};

struct Registry {
    std::mutex lock;

    // Class objects are never retired, so the class table and member IDs
    // can reference each class name without keeping separate string copies.
    std::unordered_map<std::string_view, jclass> classes;
    using Objects = std::unordered_map<jobject, std::shared_ptr<Object>>;
    Objects objects;
    Conversions conversions;

    // The two JNI APIs have distinct pointer types, but the same member
    // descriptor can serve both. Keep the IDs stable in one map node.
    struct Ids {
        _jmethodID method;
        _jfieldID field;
    };
    std::map<Member, Ids, Member::Less> members;
    std::map<std::pair<jobject, jfieldID>, jvalue> values;
    std::map<std::tuple<std::string, std::string, std::string>, void*> natives;

    Object* find(jobject obj) {
        auto it = objects.find(obj);
        return it == objects.end() ? nullptr : it->second.get();
    }

    // All JNI reference classes are empty. Keep a real instance of the
    // right type in its object but share allocation and registration code.
    std::pair<jobject, Object&> create(std::string_view name, Handle type) {
        auto o = std::make_shared<Object>(name, type);
        auto h = std::visit([](auto& ref) -> jobject { return &ref; }, o->handle);
        return {h, *objects.emplace(h, std::move(o)).first->second};
    }
};

Registry& registry() {
    static Registry instance;
    return instance;
}

thread_local bool attached;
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
    // The pending exception is a strong reference independent of all frames.
    jobject exception = nullptr;

    ThreadRefs() { active_refs = this; }
    ~ThreadRefs() { clear(); active_refs = nullptr; }
    void clear();
    void pop_locked(Registry& r);
};
thread_local ThreadRefs thread_refs;

void start_local_locked(jobject h, Object& o) {
    o.owner = Owner::None;
    o.locals = 1;
    ++thread_refs.frames.back()[h];
}

std::shared_ptr<Object> lookup(jobject obj) {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto it = r.objects.find(obj);
    return it == r.objects.end() ? nullptr : it->second;
}

jobject make_object(std::string_view name, Handle type, std::shared_ptr<void> payload, jsize length, bool local) {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto [h, o] = r.create(name, type);
    o.payload = std::move(payload);
    o.length = length;
    if (local) start_local_locked(h, o);
    else if (o.is_string()) o.owner = Owner::Host;
    return h;
}

template<class T, bool local = false>
T make(std::string_view name, std::shared_ptr<void> payload = {}, jsize length = -1) {
    return static_cast<T>(make_object(name, std::remove_pointer_t<T>{}, std::move(payload), length, local));
}

jthrowable pending() {
    return active_refs ? static_cast<jthrowable>(active_refs->exception) : nullptr;
}

// Keep only names from the class table. The caller may immediately reuse
// the storage it passed to FindClass.
struct ClassHit { std::string_view name; jclass cls; };
thread_local ClassHit recent_classes[8]{};

jclass cached_class(std::string_view name) {
    for (const auto& h : recent_classes) if (h.name == name) return h.cls;
    return nullptr;
}

jclass intern_class_locked(Registry& r, std::string_view key) {
    thread_local unsigned next;
    auto it = r.classes.find(key);
    if (it == r.classes.end()) {
        auto [obj, o] = r.create(key, _jclass{});
        it = r.classes.emplace(o.name, static_cast<jclass>(obj)).first;
    }
    recent_classes[next++ % std::size(recent_classes)] = {it->first, it->second};
    return it->second;
}

jclass find_class(JNIEnv*, const char* name) {
    if (!name || !*name) return nullptr;
    const std::string_view key(name);
    if (auto c = cached_class(key)) return c;
    auto& r = registry();
    std::lock_guard guard(r.lock);
    return intern_class_locked(r, key);
}

jclass object_class(JNIEnv*, jobject obj) {
    if (!obj) return nullptr;
    // Framework singletons are permanent. A temporary handle may be reused
    // for a different class as soon as its last reference goes away.
    struct Hit { jobject object; jclass cls; };
    thread_local Hit recent[4]{};
    thread_local unsigned next;
    for (const auto& h : recent) if (h.object == obj) return h.cls;
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto* o = r.find(obj);
    if (!o) return nullptr;
    const std::string_view key = o->is_class() ? "java/lang/Class" : o->class_name();
    if (key.empty()) return nullptr;
    auto cls = cached_class(key);
    if (!cls) cls = intern_class_locked(r, key);
    if (o->owner == Owner::Permanent) recent[next++ % std::size(recent)] = {obj, cls};
    return cls;
}

jboolean assignable(JNIEnv* env, jclass sub, jclass parent) {
    return sub && (sub == parent || parent == find_class(env, "java/lang/Object"));
}

Registry::Ids& intern_locked(Registry& r, const std::string& owner, const char* name,
                             const char* sig, bool is_static) {
    Member::Key key{owner, name, sig, is_static};
    auto it = r.members.lower_bound(key);
    if (it == r.members.end() || r.members.key_comp()(key, it->first)) {
        it = r.members.try_emplace(it, Member{owner, name, sig, is_static});
        it->second = {{&it->first}, {&it->first}};
    }
    return it->second;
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
    // Member::owner borrows the name of an interned class.
    auto* c = r.find(cls);
    if (!c || !c->is_class()) return nullptr;
    auto& ids = intern_locked(r, c->name, name, sig, is_static);
    Id id;
    if constexpr (std::is_same_v<Id, jfieldID>) id = &ids.field;
    else id = &ids.method;
    recent[next++ % std::size(recent)] = {cls, id};
    return id;
}

void copy_local_locked(Registry& r, jobject obj, bool parent);
void replace_stored_locked(Registry& r, jobject& slot, jobject value);

jvalue read_field(JNIEnv* env, jobject obj, jfieldID id) {
    if (!obj || !id) return {.j = 0};
    auto& r = registry();
    {
        std::lock_guard guard(r.lock);
        auto it = r.values.find({obj, id});
        if (it != r.values.end()) {
            if (id->member->reference_field()) copy_local_locked(r, it->second.l, false);
            return it->second;
        }
    }
    const auto& m = *id->member;
    return stain_call(env, obj, m.owner.c_str(), m.name.c_str(), m.signature.c_str(), nullptr);
}

void write_field(jobject obj, jfieldID id, jvalue value) {
    if (!obj || !id) return;
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto& slot = r.values.try_emplace({obj, id}, jvalue{.l = nullptr}).first->second;
    if (id->member->reference_field()) replace_stored_locked(r, slot.l, value.l);
    else slot = value;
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

jobject constructed(JNIEnv* env, jobject obj) {
    if (!pending()) return obj;
    // A failed constructor never returns its local reference to the caller.
    env->DeleteLocalRef(obj);
    return nullptr;
}

jobject construct_v(JNIEnv* e, jclass c, jmethodID m, va_list args) {
    auto obj = e->AllocObject(c);
    invoke_v(e, obj, m, args);
    return constructed(e, obj);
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
    jsize length = 0;
    bool local_result = false;
    bool has_conversions = false; // A root conversion was indexed under the registry lock.

    // Only ASCII code units (except NUL) occupy one modified UTF-8 byte.
    bool ascii() const { return utf.size() == size_t(length); }

    ~Text() {
        if (!utf.empty()) explicit_bzero(utf.data(), utf.size());
        if (!chars.empty()) explicit_bzero(chars.data(), chars.size() * sizeof(jchar));
    }
};

// Length reads finish under the lock and need no shared ownership.
size_t string_length(jstring str, bool utf) {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto* o = r.find(str);
    if (!o || !o->is_string()) return 0;
    return utf ? static_cast<Text*>(o->payload.get())->utf.size() : o->length;
}

// Region copies continue after unlocking and need a shared snapshot.
std::shared_ptr<Text> text(jstring str) {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto* o = r.find(str);
    if (!o || !o->is_string()) return {};
    return std::static_pointer_cast<Text>(o->payload);
}

// A borrow pins the registry entry until the matching JNI Release*.
Text* borrow_text(jstring str, size_t Object::*borrow) {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto* o = r.find(str);
    if (!o || !o->is_string()) return nullptr;
    auto* s = static_cast<Text*>(o->payload.get());
    // NewStringUTF can keep ASCII in one buffer until the first wide
    // borrow. Publish the null-terminated view only once under the lock.
    if (borrow == &Object::borrows && s->chars.empty())
        s->chars = std::vector<jchar>(s->utf.c_str(), s->utf.c_str() + s->length + 1);
    ++(o->*borrow);
    return s;
}

enum class Drop { Host, Source, Local, Global, Stored, Wide, Utf, Elements };

// Handle identity is shared, but every explicit local copy belongs to one
// thread and frame. A copy can outlive the field or array slot it came from.
void copy_local_locked(Registry& r, jobject obj, bool parent) {
    if (!obj) return;
    auto* o = r.find(obj);
    if (!o || o->owner == Owner::Permanent) return;
    auto& frames = thread_refs.frames;
    auto& frame = parent ? frames[frames.size() - 2] : frames.back();
    ++frame[obj];
    ++o->locals;
}

// Clearing the final reference to an object array can retire its children
// in turn. Use a worklist so deep arrays don't consume the native stack.
// Erasing a registry entry leaves iterators to the other entries valid.
void retire_locked(Registry& r, Registry::Objects::iterator it) {
    std::vector<Registry::Objects::iterator> ready;
    auto release = [&](jobject child, Drop kind = Drop::Stored) {
        if (!child) return;
        auto entry = r.objects.find(child);
        if (entry == r.objects.end() || entry->second->owner == Owner::Permanent) return;
        auto& o = *entry->second;
        if (kind == Drop::Source) o.owner = Owner::None;
        else --o.stored;
        if (o.unreferenced()) ready.push_back(entry);
    };
    for (;;) {
        auto obj = it->first;
        auto& o = *it->second;
        if (o.is_string() && static_cast<Text*>(o.payload.get())->has_conversions) {
            auto [first, last] = r.conversions.equal_range(obj);
            for (auto b = first; b != last; ++b) release(b->second, Drop::Source);
            r.conversions.erase(first, last);
        } else if (o.is_object_array()) {
            auto slots = static_cast<jobject*>(o.payload.get());
            for (jsize i = 0; i < o.length; ++i) release(slots[i]);
        }
        auto field = r.values.lower_bound({obj, nullptr});
        while (field != r.values.end() && field->first.first == obj) {
            if (field->first.second->member->reference_field()) release(field->second.l);
            field = r.values.erase(field);
        }
        r.objects.erase(it);
        if (ready.empty()) return;
        it = ready.back();
        ready.pop_back();
    }
}

void drop_locked(Registry& r, jobject obj, Drop kind, const void* data = nullptr, size_t count = 1) {
    auto it = r.objects.find(obj);
    if (it == r.objects.end()) return;
    auto& o = *it->second;
    if (o.owner == Owner::Permanent && kind != Drop::Global) return;
    auto* text = o.is_string() ? static_cast<Text*>(o.payload.get()) : nullptr;
    switch (kind) {
        case Drop::Host:
            if (o.owner == Owner::Host) o.owner = Owner::None;
            break;
        case Drop::Source:
            if (o.owner != Owner::Source) return;
            r.conversions.erase(o.conversion);
            o.owner = Owner::None;
            break;
        case Drop::Local: o.locals -= count; break;
        case Drop::Stored: --o.stored; break;
        case Drop::Global:
            if (o.globals) --o.globals;
            break;
        case Drop::Wide:
            if (text && o.borrows && data == text->chars.data()) --o.borrows;
            break;
        case Drop::Utf:
            if (text && o.utf_borrows && data == text->utf.data()) --o.utf_borrows;
            break;
        case Drop::Elements:
            if (!text && o.borrows && data == o.payload.get()) --o.borrows;
            break;
    }
    if (o.unreferenced()) retire_locked(r, it);
}

void retain_stored_locked(Registry& r, jobject obj, size_t count) {
    auto* o = r.find(obj);
    if (o && o->owner != Owner::Permanent) o->stored += count;
}

void replace_stored_locked(Registry& r, jobject& slot, jobject value) {
    if (slot == value) return;
    if (value) retain_stored_locked(r, value, 1);
    auto previous = slot;
    slot = value;
    if (previous) drop_locked(r, previous, Drop::Stored);
}

void set_pending(jthrowable value) {
    if (value == pending()) return;
    auto& r = registry();
    std::lock_guard guard(r.lock);
    replace_stored_locked(r, thread_refs.exception, value);
}

void raise(const char* type) {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto [obj, o] = r.create(type, _jthrowable{});
    o.owner = Owner::None;
    replace_stored_locked(r, thread_refs.exception, obj);
}

void drop_ref(jobject obj, Drop kind, const void* data = nullptr) {
    if (!obj) return;
    auto& r = registry();
    std::lock_guard guard(r.lock);
    if (kind == Drop::Local) {
        if (active_refs) {
            auto& frames = active_refs->frames;
            for (auto frame = frames.rbegin(); frame != frames.rend(); ++frame) {
                auto local = frame->find(obj);
                if (local == frame->end()) continue;
                if (!--local->second) frame->erase(local);
                return drop_locked(r, obj, Drop::Local);
            }
        }
        // Original String.getBytes result. The caller may delete it before
        // the source goes away even if it never made an explicit local copy.
        kind = Drop::Source;
    }
    drop_locked(r, obj, kind, data);
}

void ThreadRefs::pop_locked(Registry& r) {
    for (auto [obj, count] : frames.back()) drop_locked(r, obj, Drop::Local, nullptr, count);
    if (frames.size() > 1) frames.pop_back();
    else frames.back().clear();
}

void ThreadRefs::clear() {
    for (auto& [obj, monitor] : held)
        for (size_t i = 0; i < monitor.depth; ++i) monitor.object->monitor->unlock();
    held.clear();
    if (!exception && frames.size() == 1 && frames.back().empty()) return;
    auto& r = registry();
    std::lock_guard guard(r.lock);
    while (frames.size() > 1) pop_locked(r);
    pop_locked(r);
    replace_stored_locked(r, exception, nullptr);
}

jstring make_string(const std::shared_ptr<Text>& s, bool local) {
    s->local_result = local;
    return static_cast<jstring>(make_object("", _jstring{}, s, s->length, local));
}

jstring finish_string(const std::shared_ptr<Text>& s, bool local) {
    auto length = static_cast<jsize>(s->chars.size());
    s->length = length;
    s->chars.push_back(0);
    // Reserve before writing to avoid leaving copies in old allocations.
    s->utf.reserve(size_t(length) * 3);
    encode(s->chars.data(), length, std::back_inserter(s->utf));
    return make_string(s, local);
}

jstring new_string(JNIEnv*, const jchar* chars, jsize length) {
    if (length < 0 || (!chars && length)) return nullptr;
    auto s = std::make_shared<Text>();
    s->chars.reserve(size_t(length) + 1);
    if (length) s->chars.insert(s->chars.end(), chars, chars + length);
    return finish_string(s, false);
}

jstring new_utf(const char* utf, bool local) {
    if (!utf) return nullptr;
    auto s = std::make_shared<Text>();
    auto& out = s->chars;
    const size_t length = std::strlen(utf);
    auto* p = reinterpret_cast<const unsigned char*>(utf);
    if (std::all_of(p, p + length, [](unsigned char c) { return c < 128; })) {
        s->utf.assign(utf, length);
        s->length = static_cast<jsize>(length);
        return make_string(s, local);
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
    return finish_string(s, local);
}

bool in_bounds(jsize size, jsize offset, jsize count, const char* error) {
    if (offset >= 0 && count >= 0 && offset <= size && count <= size - offset) return true;
    raise(error);
    return false;
}

template<class T, class Array>
Array new_array(jsize n, std::string_view name, T initial = {}) {
    if (n < 0) {
        raise("java/lang/NegativeArraySizeException");
        return nullptr;
    }
    auto data = std::make_shared_for_overwrite<T[]>(n);
    std::fill_n(data.get(), n, initial);
    auto array = make<Array, true>(name, data, n);
    if constexpr (std::is_same_v<T, jobject>) {
        if (initial && n) {
            auto& r = registry();
            std::lock_guard guard(r.lock);
            retain_stored_locked(r, initial, n);
        }
    }
    return array;
}

void* primitive_elements(jarray array, jboolean* copy, const char* expected = nullptr) {
    if (copy) *copy = JNI_FALSE;
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto it = r.objects.find(array);
    if (it == r.objects.end()) return nullptr;
    auto& o = *it->second;
    if (o.length < 0 || o.name.size() != 2 || o.name[0] != '[' || (expected && o.name != expected))
        return nullptr;
    if (o.owner != Owner::Permanent) ++o.borrows;
    return o.payload.get();
}

void release_elements(jarray array, void* data) {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    drop_locked(r, array, Drop::Elements, data);
}

template<class T>
std::shared_ptr<T> region(jarray a, jsize offset, jsize count, const char* expected) {
    auto o = lookup(a);
    if (!o || !o->payload || o->name != expected) return nullptr;
    if (!in_bounds(o->length, offset, count, "java/lang/ArrayIndexOutOfBoundsException")) return nullptr;
    // Reuse the lookup's pin while copying outside the registry lock.
    auto* data = static_cast<T*>(o->payload.get()) + offset;
    return {std::move(o), data};
}

// Read and pin a slot atomically with respect to other threads replacing it.
// A null replacement pointer means read. A pointer to null clears the slot.
jobject object_element(jobjectArray array, jsize index, const jobject* replacement) {
    auto& r = registry();
    {
        std::lock_guard guard(r.lock);
        auto* o = r.find(array);
        if (!o || !o->is_object_array()) return nullptr;
        if (index >= 0 && index < o->length) {
            auto& slot = static_cast<jobject*>(o->payload.get())[index];
            if (replacement) replace_stored_locked(r, slot, *replacement);
            else copy_local_locked(r, slot, false);
            return slot;
        }
    }
    // Constructing the exception also needs the registry lock.
    raise("java/lang/ArrayIndexOutOfBoundsException");
    return nullptr;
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
        return string_length(s, true);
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
        auto* o = r.find(obj);
        if (!o) return nullptr;
        ++o->globals;
        return obj;
    };
    t.DeleteGlobalRef = [](JNIEnv*, jobject obj) { drop_ref(obj, Drop::Global); };
    // The shim has no tracing collector or separate weak handles. Retain
    // the referent until release so a recycled address can't alias a new array.
    t.NewWeakGlobalRef = t.NewGlobalRef;
    t.NewLocalRef = [](JNIEnv*, jobject o) {
        if (o) {
            auto& r = registry();
            std::lock_guard guard(r.lock);
            copy_local_locked(r, o, false);
        }
        return o;
    };
    t.DeleteWeakGlobalRef = t.DeleteGlobalRef;
    t.DeleteLocalRef = [](JNIEnv*, jobject obj) { drop_ref(obj, Drop::Local); };
    t.GetObjectRefType = [](JNIEnv*, jobject o) {
        auto& r = registry();
        std::lock_guard guard(r.lock);
        auto* obj = r.find(o);
        if (!obj) return JNIInvalidRefType;
        return obj->globals ? JNIGlobalRefType : JNILocalRefType;
    };
    t.EnsureLocalCapacity = [](JNIEnv*, jint n) { return n < 0 ? JNI_ERR : JNI_OK; };
    t.PushLocalFrame = [](JNIEnv*, jint n) {
        if (n < 0) return JNI_ERR;
        thread_refs.frames.emplace_back();
        return JNI_OK;
    };
    t.PopLocalFrame = [](JNIEnv*, jobject result) {
        if (thread_refs.frames.size() == 1) return result;
        if (thread_refs.frames.back().empty() && !result) {
            thread_refs.frames.pop_back();
            return result;
        }
        auto& r = registry();
        std::lock_guard guard(r.lock);
        if (result) copy_local_locked(r, result, true);
        thread_refs.pop_locked(r);
        return result;
    };
    t.Throw = [](JNIEnv*, jthrowable obj) { set_pending(obj); return obj ? JNI_OK : JNI_ERR; };
    t.ThrowNew = [](JNIEnv*, jclass c, const char*) { raise(stain_class(c)); return JNI_OK; };
    t.ExceptionOccurred = [](JNIEnv* e) { return static_cast<jthrowable>(e->NewLocalRef(pending())); };
    t.ExceptionCheck = [](JNIEnv*) -> jboolean { return pending() != nullptr; };
    t.ExceptionClear = [](JNIEnv*) { set_pending(nullptr); };
    t.ExceptionDescribe = [](JNIEnv*) {
        if (auto value = pending()) std::fprintf(stderr, "JNI exception %s\n", stain_class(value));
        set_pending(nullptr);
    };
    t.FatalError = [](JNIEnv*, const char* msg) {
        std::fprintf(stderr, "JNI fatal error %s\n", msg ? msg : "");
        std::abort();
    };
    // AllocObject and NewObject return locals. The audio adapter also
    // uses each mixer handle as the key for a long-lived device, including
    // during an asynchronous close. Those identities must stay unique.
    t.AllocObject = [](JNIEnv*, jclass c) {
        auto name = stain_class(c);
        if (std::string_view(name) == "org/fmod/AudioDevice") return stain_object(name);
        return stain_local_object(name);
    };
    t.NewObject = construct;
    t.NewObjectV = construct_v;
    t.NewObjectA = [](JNIEnv* e, jclass c, jmethodID m, const jvalue* args) {
        auto o = e->AllocObject(c);
        invoke(e, o, m, args);
        return constructed(e, o);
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
        return make<jobject, true>(type, std::make_shared<jmethodID>(id));
    };
    t.ToReflectedField = [](JNIEnv*, jclass, jfieldID id, jboolean) {
        return id ? make<jobject, true>("java/lang/reflect/Field", std::make_shared<jfieldID>(id)) : nullptr;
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
        release_elements(a, p); \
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
        auto& r = registry();
        std::lock_guard guard(r.lock);
        auto* o = r.find(a);
        return o && o->length >= 0 ? o->length : 0;
    };
    t.NewObjectArray = [](JNIEnv*, jsize n, jclass cls, jobject initial) {
        std::string name = stain_class(cls);
        return new_array<jobject, jobjectArray>(n, name.starts_with('[') ? "[" + name : "[L" + name + ";", initial);
    };
    t.GetObjectArrayElement = [](JNIEnv*, jobjectArray a, jsize i) {
        return object_element(a, i, nullptr);
    };
    t.SetObjectArrayElement = [](JNIEnv*, jobjectArray a, jsize i, jobject value) {
        object_element(a, i, &value);
    };
    t.GetPrimitiveArrayCritical = [](JNIEnv*, jarray a, jboolean* copy) -> void* {
        return primitive_elements(a, copy);
    };
    t.ReleasePrimitiveArrayCritical = [](JNIEnv*, jarray a, void* p, jint) { release_elements(a, p); };
    t.NewString = new_string;
    t.NewStringUTF = [](JNIEnv*, const char* utf) { return new_utf(utf, false); };
    t.GetStringLength = [](JNIEnv*, jstring s) -> jsize {
        return string_length(s, false);
    };
    t.GetStringUTFLength = [](JNIEnv*, jstring s) -> jsize {
        return string_length(s, true);
    };
    t.GetStringChars = t.GetStringCritical = [](JNIEnv*, jstring s, jboolean* copy) -> const jchar* {
        if (copy) *copy = JNI_FALSE;
        auto* p = borrow_text(s, &Object::borrows);
        return p ? p->chars.data() : nullptr;
    };
    t.GetStringUTFChars = [](JNIEnv*, jstring s, jboolean* copy) {
        if (copy) *copy = JNI_FALSE;
        auto* p = borrow_text(s, &Object::utf_borrows);
        return p ? p->utf.c_str() : nullptr;
    };
    t.ReleaseStringChars = t.ReleaseStringCritical = [](JNIEnv*, jstring s, const jchar* p) {
        drop_ref(s, Drop::Wide, p);
    };
    t.ReleaseStringUTFChars = [](JNIEnv*, jstring s, const char* p) {
        drop_ref(s, Drop::Utf, p);
    };
    t.GetStringRegion = [](JNIEnv*, jstring s, jsize i, jsize n, jchar* buf) {
        auto p = text(s);
        if (!p || !in_bounds(p->length, i, n, "java/lang/StringIndexOutOfBoundsException") || !n) return;
        if (p->ascii()) std::copy_n(p->utf.data() + i, n, buf);
        else std::copy_n(p->chars.data() + i, n, buf);
    };
    t.GetStringUTFRegion = [](JNIEnv*, jstring s, jsize i, jsize n, char* buf) {
        auto p = text(s);
        if (!p || !in_bounds(p->length, i, n, "java/lang/StringIndexOutOfBoundsException") || !n) return;
        if (p->ascii()) std::copy_n(p->utf.data() + i, n, buf);
        else encode(p->chars.data() + i, n, buf);
    };
    t.RegisterNatives = register_natives;
    t.UnregisterNatives = unregister_natives;
    t.NewDirectByteBuffer = [](JNIEnv*, void* addr, jlong n) -> jobject {
        if (n < 0 || (!addr && n)) return nullptr;
        auto& r = registry();
        std::lock_guard guard(r.lock);
        auto [obj, o] = r.create("java/nio/DirectByteBuffer", _jobject{});
        o.address = addr;
        o.capacity = n;
        start_local_locked(obj, o);
        return obj;
    };
    t.GetDirectBufferAddress = [](JNIEnv*, jobject obj) {
        auto& r = registry();
        std::lock_guard guard(r.lock);
        auto* o = r.find(obj);
        return o ? o->address : nullptr;
    };
    t.GetDirectBufferCapacity = [](JNIEnv*, jobject obj) {
        auto& r = registry();
        std::lock_guard guard(r.lock);
        auto* o = r.find(obj);
        return o ? o->capacity : -1;
    };
    t.MonitorEnter = [](JNIEnv*, jobject obj) {
        auto& r = registry();
        std::shared_ptr<Object> o;
        {
            std::lock_guard guard(r.lock);
            auto it = r.objects.find(obj);
            if (it == r.objects.end()) return JNI_ERR;
            o = it->second;
            if (!o->monitor) o->monitor = std::make_unique<std::recursive_mutex>();
        }
        // Never wait for a monitor with the registry locked.
        o->monitor->lock();
        auto& monitor = thread_refs.held[obj];
        monitor.object = std::move(o);
        ++monitor.depth;
        return JNI_OK;
    };
    t.MonitorExit = [](JNIEnv*, jobject obj) {
        auto it = thread_refs.held.find(obj);
        if (it == thread_refs.held.end()) return JNI_ERR;
        it->second.object->monitor->unlock();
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

jstring stain_local_string_utf(const char* value) {
    return new_utf(value, true);
}

jfloatArray stain_local_float_array(jsize n) {
    return new_array<jfloat, jfloatArray>(n, "[F");
}

const char* stain_class(jobject obj) {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto* o = r.find(obj);
    return o ? o->class_name() : "";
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
    drop_ref(value, Drop::Host);
}

jbyteArray stain_temporary_byte_array(jsize n, jstring source) {
    if (n < 0 || !source) return nullptr;
    auto bytes = std::shared_ptr<jbyte[]>(new jbyte[n](), [n](jbyte* p) {
        explicit_bzero(p, n);
        delete[] p;
    });
    auto& r = registry();
    std::lock_guard guard(r.lock);
    auto* input = r.find(source);
    if (!input || !input->is_string()) return nullptr;
    auto* text = static_cast<Text*>(input->payload.get());
    auto [obj, o] = r.create("[B", _jbyteArray{});
    auto array = static_cast<jbyteArray>(obj);
    o.length = n;
    o.payload = std::move(bytes);
    if (text->local_result || (active_refs && active_refs->frames.size() > 1)) {
        // A local result may be deleted before its bytes are consumed.
        // An explicit frame always owns its own results.
        start_local_locked(array, o);
    } else {
        // A host callback without a local frame ends with the source.
        o.owner = Owner::Source;
        o.conversion = r.conversions.emplace(source, array);
        text->has_conversions = true;
    }
    return array;
}
