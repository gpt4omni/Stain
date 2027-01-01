#include "android_api.h"
#include "bionic.h"
#include "join.h"
#include "profile.h"

#include <atomic>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <limits>
#include <locale.h>
#include <malloc.h>
#include <netdb.h>
#include <new>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <string_view>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <type_traits>
#include <unistd.h>

#ifdef __SSE2__
#include <emmintrin.h>
#endif

extern "C" int __xpg_strerror_r(int, char*, size_t);

#if defined(__x86_64__) && !__HAVE_FLOAT128
// Older glibc headers hide these binary128 declarations from Clang. Android
// x86-64 long double still needs the binary128 ABI provided by libc and libm.
extern "C" {
__float128 fmaf128(__float128, __float128, __float128) noexcept;
__float128 powf128(__float128, __float128) noexcept;
__float128 roundf128(__float128) noexcept;
long long llroundf128(__float128) noexcept;
__float128 strtof128_l(const char*, char**, locale_t) noexcept;
}
#endif

namespace {
// ABI constants follow AOSP bionic libc/include (LP64).
static_assert(sizeof(void*) == 8 && sizeof(pthread_t) == 8);
static_assert(sizeof(pthread_mutexattr_t) <= 8 && sizeof(pthread_rwlockattr_t) <= 8 &&
              sizeof(pthread_condattr_t) <= 8 && sizeof(pthread_once_t) == 4);
static_assert(PTHREAD_MUTEX_RECURSIVE == 1 && PTHREAD_MUTEX_ERRORCHECK == 2);

#if defined(__aarch64__)
// Bionic supplies 56 bytes for pthread_attr_t, whereas AArch64 glibc needs
// 64. Keep the native object out of line for its entire init/destroy lifetime.
struct ThreadAttr { pthread_attr_t* native; };

template<auto Init, class... Args>
int init_thread_attr(ThreadAttr* attr, Args... args) {
    auto* native = new (std::nothrow) pthread_attr_t;
    if (!native) return ENOMEM;
    int rc = Init(args..., native);
    if (rc) delete native;
    else attr->native = native;
    return rc;
}

int get_thread_attr(pthread_t thread, ThreadAttr* attr) {
    return init_thread_attr<pthread_getattr_np>(attr, thread);
}

int destroy_thread_attr(ThreadAttr* attr) {
    int rc = pthread_attr_destroy(attr->native);
    if (!rc) {
        delete attr->native;
        attr->native = nullptr;
    }
    return rc;
}

template<auto Fn, class Attr, class... Args>
auto attr_adapter(int (*)(Attr, Args...)) {
    return +[](ThreadAttr* attr, Args... args) { return Fn(attr->native, args...); };
}

int create_thread(pthread_t* thread, const ThreadAttr* attr, void* (*start)(void*), void* arg) {
    return pthread_create(thread, attr ? attr->native : nullptr, start, arg);
}
#else
static_assert(sizeof(pthread_attr_t) <= 56);
#endif

// Mutexes, conditions, rwlocks, and semaphores have only 4-byte alignment
// and at least 16 bytes each. Keep the initializer word intact and store an
// aligned pointer to a native object in the remaining opaque bytes. Race only
// on first use of static objects, never take a global lock on a hot path.
template<class T>
std::atomic_ref<T*> slot(void* object) {
    uintptr_t p = reinterpret_cast<uintptr_t>(object);
    return std::atomic_ref<T*>(*reinterpret_cast<T**>((p + 11) & ~uintptr_t(7)));
}

int init_static(pthread_mutex_t* m, uint32_t flags) {
    const int type = (flags >> 14) & 3;
    if (!type) return pthread_mutex_init(m, nullptr);
    pthread_mutexattr_t attr;
    int rc = pthread_mutexattr_init(&attr);
    if (rc) return rc;
    rc = pthread_mutexattr_settype(&attr, type);
    if (!rc) rc = pthread_mutex_init(m, &attr);
    pthread_mutexattr_destroy(&attr);
    return rc;
}

int init_static(pthread_cond_t* c, uint32_t flags) {
    if (!(flags & 2)) return pthread_cond_init(c, nullptr);
    pthread_condattr_t attr;
    int rc = pthread_condattr_init(&attr);
    if (rc) return rc;
    rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (!rc) rc = pthread_cond_init(c, &attr);
    pthread_condattr_destroy(&attr);
    return rc;
}

int init_static(pthread_rwlock_t* rw, uint32_t) {
    return pthread_rwlock_init(rw, nullptr);
}

// Native pthread and semaphore objects have C init/destroy APIs. Allocate
// their storage directly, without the C++ new-handler or exception path.
template<class T>
T* sync_storage() {
    static_assert(std::is_trivial_v<T> && alignof(T) <= alignof(std::max_align_t));
    return static_cast<T*>(std::malloc(sizeof(T)));
}

template<class T, class Attr, auto Init, auto Destroy>
struct Sync {
    static int init(void* obj, const Attr* attr) {
        auto* native = sync_storage<T>();
        if (!native) return ENOMEM;
        int rc = Init(native, attr);
        if (rc) std::free(native);
        else slot<T>(obj).store(native, std::memory_order_release);
        return rc;
    }

    static int destroy(void* obj) {
        T* native = slot<T>(obj).load(std::memory_order_acquire);
        if (!native) return 0;  // Unused static initializer.
        int rc = Destroy(native);
        if (!rc) {
            slot<T>(obj).store(nullptr, std::memory_order_relaxed);
            std::free(native);
        }
        return rc;
    }

    struct Result { T* native; int error; };
    static Result get(void* obj) {
        if (T* native = slot<T>(obj).load(std::memory_order_acquire)) return {native, 0};
        return first_use(obj);
    }

    // Keep allocation and initializer setup out of ordinary lock and wait calls.
    [[gnu::cold]] static Result first_use(void* obj) {
        uint32_t flags;
        std::memcpy(&flags, obj, sizeof(flags));
        auto* fresh = sync_storage<T>();
        if (!fresh) return {nullptr, ENOMEM};
        int rc = init_static(fresh, flags);
        if (rc) {
            std::free(fresh);
            return {nullptr, rc};
        }
        T* native = nullptr;
        if (slot<T>(obj).compare_exchange_strong(native, fresh)) return {fresh, 0};
        Destroy(fresh);
        std::free(fresh);
        return {native, 0};
    }

    template<auto Op, class... Args>
    static int apply(void* obj, Args... args) {
        auto [native, rc] = get(obj);
        return rc ? rc : Op(native, args...);
    }
};

using Mutex = Sync<pthread_mutex_t, pthread_mutexattr_t, pthread_mutex_init, pthread_mutex_destroy>;
using Cond = Sync<pthread_cond_t, pthread_condattr_t, pthread_cond_init, pthread_cond_destroy>;
using Rw = Sync<pthread_rwlock_t, pthread_rwlockattr_t, pthread_rwlock_init, pthread_rwlock_destroy>;

// Bionic allows null pthread deadlines. Route those to the untimed operation,
// and always use the same native object as the ordinary lock/unlock pair.
// Share the deadline checks and first-use paths across the clock variants.
template<class SyncType, auto Lock, auto ClockLock>
struct TimedLock {
    [[gnu::noinline]] static int clocklock(void* obj, clockid_t clock, const timespec* deadline) {
        if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC) return EINVAL;
        if (!deadline) return SyncType::template apply<Lock>(obj);
        return SyncType::template apply<ClockLock>(obj, clock, deadline);
    }
    template<clockid_t Clock>
    static int timedlock(void* obj, const timespec* deadline) {
        return clocklock(obj, Clock, deadline);
    }
};
using MutexLock = TimedLock<Mutex, pthread_mutex_lock, pthread_mutex_clocklock>;
using ReadLock = TimedLock<Rw, pthread_rwlock_rdlock, pthread_rwlock_clockrdlock>;
using WriteLock = TimedLock<Rw, pthread_rwlock_wrlock, pthread_rwlock_clockwrlock>;

template<auto Pulse>
int cond_pulse(void* cond) {
    // A waiter publishes its native condition before releasing the mutex.
    // An unused static initializer has nobody to wake and needs no allocation.
    auto* c = slot<pthread_cond_t>(cond).load(std::memory_order_acquire);
    return c ? Pulse(c) : 0;
}

[[gnu::noinline]]
int wait_impl(void* cond, void* mutex, const timespec* deadline, const clockid_t* clock) {
    auto [c, cond_error] = Cond::get(cond);
    if (cond_error) return cond_error;
    auto [m, mutex_error] = Mutex::get(mutex);
    if (mutex_error) return mutex_error;
    if (!deadline) return pthread_cond_wait(c, m);
    return clock ? pthread_cond_clockwait(c, m, *clock, deadline)
                 : pthread_cond_timedwait(c, m, deadline);
}

int cond_clockwait(void* cond, void* mutex, clockid_t clock, const timespec* deadline) {
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC) return EINVAL;
    return wait_impl(cond, mutex, deadline, &clock);
}

int cond_monotonic(void* cond, void* mutex, const timespec* deadline) {
    return cond_clockwait(cond, mutex, CLOCK_MONOTONIC, deadline);
}

int cond_timedwait(void* cond, void* mutex, const timespec* deadline) {
    return wait_impl(cond, mutex, deadline, nullptr);
}

int cond_wait(void* cond, void* mutex) {
    return cond_timedwait(cond, mutex, nullptr);
}

int semaphore_init(void* obj, int shared, unsigned value) {
    if (shared) {
        errno = ENOTSUP;
        return -1;
    }
    auto* s = sync_storage<sem_t>();
    if (!s) {
        errno = ENOMEM;
        return -1;
    }
    if (sem_init(s, 0, value) < 0) {
        const int error = errno;
        std::free(s);
        errno = error;
        return -1;
    }
    // Publish the initialized semaphore just like Sync::init. The native
    // semaphore itself synchronizes posts and waits.
    slot<sem_t>(obj).store(s, std::memory_order_release);
    return 0;
}

int semaphore_destroy(void* obj) {
    sem_t* s = slot<sem_t>(obj).load(std::memory_order_acquire);
    if (sem_destroy(s) < 0) return -1;
    slot<sem_t>(obj).store(nullptr, std::memory_order_relaxed);
    std::free(s);
    return 0;
}

template<auto Op, class... Args>
int semaphore_op(void* obj, Args... args) {
    return Op(slot<sem_t>(obj).load(std::memory_order_acquire), args...);
}

int semaphore_monotonic(void* obj, const timespec* deadline) {
    return semaphore_op<sem_clockwait>(obj, CLOCK_MONOTONIC, deadline);
}

// Older NDK code addresses streams as &__sF[i]. sizeof(__sFILE) is 152
// on Android LP64. Regular fopen/fdopen handles are already native.
alignas(8) unsigned char streams[3][152];
FILE* standard[] = {reinterpret_cast<FILE*>(streams[0]), reinterpret_cast<FILE*>(streams[1]),
                    reinterpret_cast<FILE*>(streams[2])};

FILE* native_stream(FILE* file) {
    if (file == reinterpret_cast<FILE*>(streams[0])) return stdin;
    if (file == reinterpret_cast<FILE*>(streams[1])) return stdout;
    if (file == reinterpret_cast<FILE*>(streams[2])) return stderr;
    return file;
}

template<class T> T translate(T value) { return value; }
FILE* translate(FILE* value) { return native_stream(value); }

template<auto Fn, class R, class... Args>
auto stream_adapter(R (*)(Args...)) {
    return +[](Args... args) -> R { return Fn(translate(args)...); };
}

int print_file(FILE* file, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int rc = vfprintf(native_stream(file), format, args);
    va_end(args);
    return rc;
}

int scan_file(FILE* file, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int rc = vfscanf(native_stream(file), format, args);
    va_end(args);
    return rc;
}

[[noreturn]] void bounds_error() {
    std::fputs("Stain: Android FORTIFY bounds check failed\n", stderr);
    std::abort();
}

template<class Data, auto Fn>
size_t checked_io(Data* data, size_t size, size_t count, FILE* file, size_t bytes) {
    size_t total;
    if (__builtin_mul_overflow(size, count, &total) || total > bytes) bounds_error();
    return Fn(data, size, count, native_stream(file));
}

ssize_t checked_write(int fd, const void* data, size_t count, size_t bytes) {
    if (count > bytes) bounds_error();
    return write(fd, data, count);
}

ssize_t checked_sendto(int fd, const void* data, size_t count, size_t bytes, int flags,
                       const sockaddr* address, socklen_t len) {
    if (count > bytes) bounds_error();
    return sendto(fd, data, count, flags, address, len);
}

size_t checked_strlen(const char* str, size_t bytes) {
    size_t len = strnlen(str, bytes);
    if (len == bytes) bounds_error();
    return len;
}

const char* checked_strchr(const char* str, int c, size_t bytes) {
    if (bytes == SIZE_MAX) return std::strchr(str, c);
#ifdef __SSE2__
    // Stop on the first match or NUL. Keep even unaligned loads entirely
    // inside the given object, and handle smaller tails one byte at a time.
    if (bytes >= 16) {
        if (*str == static_cast<char>(c)) return str;
        const auto needle = _mm_set1_epi8(static_cast<char>(c));
        do {
            __m128i block;
            std::memcpy(&block, str, sizeof(block));
            const auto match = _mm_cmpeq_epi8(block, needle);
            const auto end = _mm_cmpeq_epi8(block, _mm_setzero_si128());
            const unsigned stop = _mm_movemask_epi8(_mm_or_si128(match, end));
            if (stop) {
                str += std::countr_zero(stop);
                return *str == static_cast<char>(c) ? str : nullptr;
            }
            str += 16;
            bytes -= 16;
        } while (bytes >= 16);
    }
#endif
    while (bytes--) {
        if (*str == static_cast<char>(c)) return str;
        if (!*str++) return nullptr;
    }
    bounds_error();
}

char* checked_strncpy(char* dst, const char* src, size_t n, size_t out, size_t in) {
    if (n > out || (n > in && strnlen(src, in) == in)) bounds_error();
    return strncpy(dst, src, n);
}

void check_fd(int fd, size_t size) {
    if (fd < 0 || fd >= FD_SETSIZE || size < sizeof(fd_set)) bounds_error();
}
void fd_set_checked(int fd, fd_set* set, size_t n) { check_fd(fd, n); FD_SET(fd, set); }
void fd_clr_checked(int fd, fd_set* set, size_t n) { check_fd(fd, n); FD_CLR(fd, set); }
int fd_isset_checked(int fd, const fd_set* set, size_t n) {
    check_fd(fd, n);
    return FD_ISSET(fd, set);
}

// netdb.h uses BSD EAI values and places ai_canonname before ai_addr.
constexpr int gai_errors[] = {0, EAI_ADDRFAMILY, EAI_AGAIN, EAI_BADFLAGS, EAI_FAIL,
    EAI_FAMILY, EAI_MEMORY, EAI_NODATA, EAI_NONAME, EAI_SERVICE, EAI_SOCKTYPE, EAI_SYSTEM,
    0, 0, EAI_OVERFLOW}; // No glibc equivalents for EAI_BADHINTS or EAI_PROTOCOL.

int android_error(int error) {
    for (int i = 0; i < static_cast<int>(std::size(gai_errors)); ++i)
        if (gai_errors[i] == error) return i;
    return 4;  // EAI_FAIL
}

const char* gai_message(int error) {
    if (error == 12) return "Invalid value for hints";
    if (error == 13) return "Resolved protocol is unknown";
    if (static_cast<unsigned>(error) >= std::size(gai_errors)) return "Unknown error";
    return gai_strerror(gai_errors[error]);
}

using stain::bionic::Address;

// Retain each libc record to let libc release its buffers correctly.
struct Result : Address { addrinfo* host; };

void release_addresses(Address* a) {
    while (a) {
        Address* next = a->next;
        auto* record = static_cast<Result*>(a);
        record->host->ai_next = nullptr;
        freeaddrinfo(record->host);
        delete record;
        a = next;
    }
}

int resolve_address_impl(const char* host, const char* service, const Address* hint, Address** out) {
    *out = nullptr;
    addrinfo hints{};
    if (hint) {
        if (hint->flags & ~0xf0f) return 3;
        if (hint->family != AF_UNSPEC && hint->family != AF_INET && hint->family != AF_INET6)
            return 5;  // EAI_FAMILY
        if (hint->protocol && ((hint->type == SOCK_DGRAM && hint->protocol != IPPROTO_UDP) ||
                               (hint->type == SOCK_STREAM && hint->protocol != IPPROTO_TCP)))
            return 12; // EAI_BADHINTS
        hints.ai_flags = (hint->flags & 7) |
            (hint->flags & 8 ? AI_NUMERICSERV : 0) |
            (hint->flags & 0x100 ? AI_ALL : 0) |
            (hint->flags & 0x400 ? AI_ADDRCONFIG : 0) |
            (hint->flags & 0xa00 ? AI_V4MAPPED : 0);
        hints.ai_family = hint->family;
        hints.ai_socktype = hint->type;
        hints.ai_protocol = hint->protocol;
    }
    // Match get_port before libc can truncate a numeric service to 16 bits.
    // strtol accepts leading whitespace and signs, as getaddrinfo does.
    if (service && *service) {
        char* end;
        const long port = std::strtol(service, &end, 10);
        if (!*end) {
            // Bionic treats numbers outside nonnegative int range as names.
            if (port < 0 || port > std::numeric_limits<int>::max())
                return (hints.ai_flags & AI_NUMERICSERV) ? 8 : 9;
            if (port > UINT16_MAX) return 9; // EAI_SERVICE
        }
    }
    addrinfo* head;
    int rc;
    {
        // Only time the blocking system call. Keep its arguments and
        // results out of the profile, including on failed lookups.
        stain::profile::Scope timing(stain::profile::Stage::Resolve);
        rc = getaddrinfo(host, service, &hints, &head);
    }
    if (rc) return android_error(rc);
    Address** tail = out;
    for (auto* p = head; p; p = p->ai_next) {
        auto* r = new (std::nothrow) Result{
            {hint ? hint->flags : 0, p->ai_family, p->ai_socktype, p->ai_protocol,
             p->ai_addrlen, p->ai_canonname, p->ai_addr, nullptr}, p};
        if (!r) {
            release_addresses(*out);
            *out = nullptr;
            freeaddrinfo(p);
            return 6;
        }
        *tail = r;
        tail = &r->next;
    }
    return 0;
}

int resolve_address(const char* host, const char* service, const Address* hint, Address** out) {
    const auto attempt = stain::join::note(stain::join::Resolver);
    int rc = resolve_address_impl(host, service, hint, out);
    if (rc && attempt) stain::join::note(stain::join::Failed, attempt);
    return rc;
}

int resolve_name(const sockaddr* addr, socklen_t len, char* host, size_t hosts,
                 char* service, size_t services, int flags) {
    if (flags & ~31) return 3;
    // Bionic's output lengths are size_t. Do not wrap them in glibc's socklen_t.
    constexpr auto limit = std::numeric_limits<socklen_t>::max();
    if (hosts > limit || services > limit) return 14; // EAI_OVERFLOW
    int native = (flags & 1 ? NI_NOFQDN : 0) | (flags & 2 ? NI_NUMERICHOST : 0) |
                 (flags & 4 ? NI_NAMEREQD : 0) | (flags & 8 ? NI_NUMERICSERV : 0) |
                 (flags & 16 ? NI_DGRAM : 0);
    return android_error(getnameinfo(addr, len, host, static_cast<socklen_t>(hosts),
                                     service, static_cast<socklen_t>(services), native));
}

// Bionic exposes the 64-bit Linux signal mask. glibc reserves 128 bytes.
using Mask = uint64_t;
struct Action {
    int flags;
    sighandler_t handler;
    Mask mask;
    void (*restorer)();
};

int empty_mask(Mask* mask) { *mask = 0; return 0; }
int fill_mask(Mask* mask) { *mask = ~Mask(0); return 0; }

int thread_sigmask(int how, const Mask* set, Mask* old) {
    sigset_t input{}, output{};
    if (set) std::memcpy(&input, set, sizeof(Mask));
    int rc = pthread_sigmask(how, set ? &input : nullptr, old ? &output : nullptr);
    if (!rc && old) std::memcpy(old, &output, sizeof(Mask));
    return rc;
}

int signal_action(int signum, const Action* action, Action* old) {
    struct sigaction in{}, out{};
    if (action) {
        in.sa_flags = action->flags;
        in.sa_handler = action->handler;
        in.sa_restorer = action->restorer;
        std::memcpy(&in.sa_mask, &action->mask, sizeof(Mask));
    }
    int rc = sigaction(signum, action ? &in : nullptr, old ? &out : nullptr);
    if (!rc && old) {
        old->flags = out.sa_flags;
        old->handler = out.sa_handler;
        old->restorer = out.sa_restorer;
        std::memcpy(&old->mask, &out.sa_mask, sizeof(Mask));
    }
    return rc;
}

// Android exposes the kernel termios structure directly.
int get_term(int fd, void* settings) { return ioctl(fd, TCGETS, settings); }
int set_term(int fd, int action, const void* settings) {
    if (action < 0 || action > 2) {
        errno = EINVAL;
        return -1;
    }
    return ioctl(fd, TCSETS + action, settings);
}

long android_sysconf(int query) {
    // Numeric order from bionic's bits/sysconf.h. 0x56..0x5f are reserved.
    static constexpr int16_t names[] = {
        _SC_ARG_MAX, _SC_BC_BASE_MAX, _SC_BC_DIM_MAX, _SC_BC_SCALE_MAX,
        _SC_BC_STRING_MAX, _SC_CHILD_MAX, _SC_CLK_TCK, _SC_COLL_WEIGHTS_MAX,
        _SC_EXPR_NEST_MAX, _SC_LINE_MAX, _SC_NGROUPS_MAX, _SC_OPEN_MAX,
        _SC_PASS_MAX, _SC_2_C_BIND, _SC_2_C_DEV, _SC_2_C_VERSION,
        _SC_2_CHAR_TERM, _SC_2_FORT_DEV, _SC_2_FORT_RUN, _SC_2_LOCALEDEF,
        _SC_2_SW_DEV, _SC_2_UPE, _SC_2_VERSION, _SC_JOB_CONTROL,
        _SC_SAVED_IDS, _SC_VERSION, _SC_RE_DUP_MAX, _SC_STREAM_MAX,
        _SC_TZNAME_MAX, _SC_XOPEN_CRYPT, _SC_XOPEN_ENH_I18N, _SC_XOPEN_SHM,
        _SC_XOPEN_VERSION, _SC_XOPEN_XCU_VERSION, _SC_XOPEN_REALTIME, _SC_XOPEN_REALTIME_THREADS,
        _SC_XOPEN_LEGACY, _SC_ATEXIT_MAX, _SC_IOV_MAX, _SC_PAGESIZE,
        _SC_PAGE_SIZE, _SC_XOPEN_UNIX, _SC_XBS5_ILP32_OFF32, _SC_XBS5_ILP32_OFFBIG,
        _SC_XBS5_LP64_OFF64, _SC_XBS5_LPBIG_OFFBIG, _SC_AIO_LISTIO_MAX, _SC_AIO_MAX,
        _SC_AIO_PRIO_DELTA_MAX, _SC_DELAYTIMER_MAX, _SC_MQ_OPEN_MAX, _SC_MQ_PRIO_MAX,
        _SC_RTSIG_MAX, _SC_SEM_NSEMS_MAX, _SC_SEM_VALUE_MAX, _SC_SIGQUEUE_MAX,
        _SC_TIMER_MAX, _SC_ASYNCHRONOUS_IO, _SC_FSYNC, _SC_MAPPED_FILES,
        _SC_MEMLOCK, _SC_MEMLOCK_RANGE, _SC_MEMORY_PROTECTION, _SC_MESSAGE_PASSING,
        _SC_PRIORITIZED_IO, _SC_PRIORITY_SCHEDULING, _SC_REALTIME_SIGNALS, _SC_SEMAPHORES,
        _SC_SHARED_MEMORY_OBJECTS, _SC_SYNCHRONIZED_IO, _SC_TIMERS, _SC_GETGR_R_SIZE_MAX,
        _SC_GETPW_R_SIZE_MAX, _SC_LOGIN_NAME_MAX, _SC_THREAD_DESTRUCTOR_ITERATIONS, _SC_THREAD_KEYS_MAX,
        _SC_THREAD_STACK_MIN, _SC_THREAD_THREADS_MAX, _SC_TTY_NAME_MAX, _SC_THREADS,
        _SC_THREAD_ATTR_STACKADDR, _SC_THREAD_ATTR_STACKSIZE, _SC_THREAD_PRIORITY_SCHEDULING, _SC_THREAD_PRIO_INHERIT,
        _SC_THREAD_PRIO_PROTECT, _SC_THREAD_SAFE_FUNCTIONS, -1, -1,
        -1, -1, -1, -1,
        -1, -1, -1, -1,
        _SC_NPROCESSORS_CONF, _SC_NPROCESSORS_ONLN, _SC_PHYS_PAGES, _SC_AVPHYS_PAGES,
        _SC_MONOTONIC_CLOCK, _SC_2_PBS, _SC_2_PBS_ACCOUNTING, _SC_2_PBS_CHECKPOINT,
        _SC_2_PBS_LOCATE, _SC_2_PBS_MESSAGE, _SC_2_PBS_TRACK, _SC_ADVISORY_INFO,
        _SC_BARRIERS, _SC_CLOCK_SELECTION, _SC_CPUTIME, _SC_HOST_NAME_MAX,
        _SC_IPV6, _SC_RAW_SOCKETS, _SC_READER_WRITER_LOCKS, _SC_REGEXP,
        _SC_SHELL, _SC_SPAWN, _SC_SPIN_LOCKS, _SC_SPORADIC_SERVER,
        _SC_SS_REPL_MAX, _SC_SYMLOOP_MAX, _SC_THREAD_CPUTIME, _SC_THREAD_PROCESS_SHARED,
        _SC_THREAD_ROBUST_PRIO_INHERIT, _SC_THREAD_ROBUST_PRIO_PROTECT, _SC_THREAD_SPORADIC_SERVER, _SC_TIMEOUTS,
        _SC_TRACE, _SC_TRACE_EVENT_FILTER, _SC_TRACE_EVENT_NAME_MAX, _SC_TRACE_INHERIT,
        _SC_TRACE_LOG, _SC_TRACE_NAME_MAX, _SC_TRACE_SYS_MAX, _SC_TRACE_USER_EVENT_MAX,
        _SC_TYPED_MEMORY_OBJECTS, _SC_V7_ILP32_OFF32, _SC_V7_ILP32_OFFBIG, _SC_V7_LP64_OFF64,
        _SC_V7_LPBIG_OFFBIG, _SC_XOPEN_STREAMS, -1, _SC_LEVEL1_ICACHE_SIZE,
        _SC_LEVEL1_ICACHE_ASSOC, _SC_LEVEL1_ICACHE_LINESIZE, _SC_LEVEL1_DCACHE_SIZE, _SC_LEVEL1_DCACHE_ASSOC,
        _SC_LEVEL1_DCACHE_LINESIZE, _SC_LEVEL2_CACHE_SIZE, _SC_LEVEL2_CACHE_ASSOC, _SC_LEVEL2_CACHE_LINESIZE,
        _SC_LEVEL3_CACHE_SIZE, _SC_LEVEL3_CACHE_ASSOC, _SC_LEVEL3_CACHE_LINESIZE, _SC_LEVEL4_CACHE_SIZE,
        _SC_LEVEL4_CACHE_ASSOC, _SC_LEVEL4_CACHE_LINESIZE,
    };
    static_assert(std::size(names) == 0x9e);
    if (query == 0x9e) return NSIG;
    if (static_cast<unsigned>(query) >= std::size(names) || names[query] == -1) {
        errno = EINVAL;
        return -1;
    }
    return sysconf(names[query]);
}

int property(const char* key, char* out) {
    auto copy = [out]<size_t N>(const char (&value)[N]) {
        std::memcpy(out, value, N);
        return static_cast<int>(N - 1);
    };
    const std::string_view name(key);
    if (name == "ro.build.version.sdk") return copy(stain::android::sdk_text);
    if (name == "ro.build.version.release") return copy(stain::android::release);
    if (name == "ro.product.cpu.abi" || name == "ro.product.cpu.abilist" ||
        name == "ro.product.cpu.abilist64") return copy(stain::android::abi);
    if (name == "ro.product.model" || name == "ro.product.device") return copy(stain::android::device);
    if (name == "ro.product.brand" || name == "ro.product.manufacturer" ||
        name == "ro.product.name") return copy("Stain");
    return copy("");
}

[[noreturn]] void android_assert(const char* file, int line, const char* message) {
    std::fprintf(stderr, "%s:%d: assertion failed: %s\n", file, line, message);
    std::abort();
}

void abort_message(const char* message) {
    if (message) std::fprintf(stderr, "Android abort: %s\n", message);
}

uintptr_t* guard() {
    static uintptr_t value = [] {
        uintptr_t word;
        arc4random_buf(&word, sizeof(word));
        return word;
    }();
    return &value;
}
}  // namespace

void* stain_bionic(const char* name) {
    if (!name) return nullptr;
    const std::string_view symbol(name);
    // Group comparisons by initial without reordering the ABI mappings.
#define MAP(key, ...) if (*name == #key[0] && symbol == #key) return reinterpret_cast<void*>(__VA_ARGS__)
    MAP(__errno, __errno_location);
    MAP(__gnu_strerror_r, strerror_r);
    MAP(strerror_r, __xpg_strerror_r);
    MAP(__stack_chk_guard, guard());
    MAP(__system_property_get, property);
    MAP(android_set_abort_message, abort_message);
    MAP(__assert, android_assert);
    MAP(sysconf, android_sysconf);
    MAP(getpagesize, getpagesize);
    MAP(getauxval, getauxval);
    // AArch64 glibc supplies this via libc_nonshared.a, outside dlsym's reach.
    MAP(pthread_atfork, pthread_atfork);
    MAP(mallinfo, mallinfo2);

#if defined(__aarch64__)
    MAP(pthread_create, create_thread);
    MAP(pthread_getattr_np, get_thread_attr);
    MAP(pthread_attr_init, init_thread_attr<pthread_attr_init>);
    MAP(pthread_attr_destroy, destroy_thread_attr);
#define ATTR(key) MAP(key, attr_adapter<key>(key))
    ATTR(pthread_attr_getdetachstate);
    ATTR(pthread_attr_setdetachstate);
    ATTR(pthread_attr_getguardsize);
    ATTR(pthread_attr_setguardsize);
    ATTR(pthread_attr_getinheritsched);
    ATTR(pthread_attr_setinheritsched);
    ATTR(pthread_attr_getschedparam);
    ATTR(pthread_attr_setschedparam);
    ATTR(pthread_attr_getschedpolicy);
    ATTR(pthread_attr_setschedpolicy);
    ATTR(pthread_attr_getscope);
    ATTR(pthread_attr_setscope);
    ATTR(pthread_attr_getstack);
    ATTR(pthread_attr_setstack);
    ATTR(pthread_attr_getstacksize);
    ATTR(pthread_attr_setstacksize);
#undef ATTR
#endif

    MAP(pthread_mutex_init, Mutex::init);
    MAP(pthread_mutex_destroy, Mutex::destroy);
    MAP(pthread_mutex_lock, Mutex::apply<pthread_mutex_lock>);
    MAP(pthread_mutex_trylock, Mutex::apply<pthread_mutex_trylock>);
    MAP(pthread_mutex_clocklock, MutexLock::clocklock);
    MAP(pthread_mutex_timedlock, MutexLock::timedlock<CLOCK_REALTIME>);
    MAP(pthread_mutex_timedlock_monotonic_np, MutexLock::timedlock<CLOCK_MONOTONIC>);
    MAP(pthread_mutex_unlock, Mutex::apply<pthread_mutex_unlock>);
    MAP(pthread_cond_init, Cond::init);
    MAP(pthread_cond_destroy, Cond::destroy);
    MAP(pthread_cond_wait, cond_wait);
    MAP(pthread_cond_timedwait, cond_timedwait);
    MAP(pthread_cond_clockwait, cond_clockwait);
    MAP(pthread_cond_timedwait_monotonic_np, cond_monotonic);
    MAP(pthread_cond_signal, cond_pulse<pthread_cond_signal>);
    MAP(pthread_cond_broadcast, cond_pulse<pthread_cond_broadcast>);
    MAP(pthread_rwlock_init, Rw::init);
    MAP(pthread_rwlock_destroy, Rw::destroy);
    MAP(pthread_rwlock_rdlock, Rw::apply<pthread_rwlock_rdlock>);
    MAP(pthread_rwlock_wrlock, Rw::apply<pthread_rwlock_wrlock>);
    MAP(pthread_rwlock_tryrdlock, Rw::apply<pthread_rwlock_tryrdlock>);
    MAP(pthread_rwlock_trywrlock, Rw::apply<pthread_rwlock_trywrlock>);
    MAP(pthread_rwlock_clockrdlock, ReadLock::clocklock);
    MAP(pthread_rwlock_clockwrlock, WriteLock::clocklock);
    MAP(pthread_rwlock_timedrdlock, ReadLock::timedlock<CLOCK_REALTIME>);
    MAP(pthread_rwlock_timedwrlock, WriteLock::timedlock<CLOCK_REALTIME>);
    MAP(pthread_rwlock_timedrdlock_monotonic_np, ReadLock::timedlock<CLOCK_MONOTONIC>);
    MAP(pthread_rwlock_timedwrlock_monotonic_np, WriteLock::timedlock<CLOCK_MONOTONIC>);
    MAP(pthread_rwlock_unlock, Rw::apply<pthread_rwlock_unlock>);
    MAP(sem_init, semaphore_init);
    MAP(sem_wait, semaphore_op<sem_wait>);
    MAP(sem_trywait, semaphore_op<sem_trywait>);
    MAP(sem_timedwait, semaphore_op<sem_timedwait, const timespec*>);
    MAP(sem_clockwait, semaphore_op<sem_clockwait, clockid_t, const timespec*>);
    MAP(sem_timedwait_monotonic_np, semaphore_monotonic);
    MAP(sem_post, semaphore_op<sem_post>);
    MAP(sem_getvalue, semaphore_op<sem_getvalue, int*>);
    MAP(sem_destroy, semaphore_destroy);

    MAP(__sF, streams);
    MAP(stdin, &standard[0]);
    MAP(stdout, &standard[1]);
    MAP(stderr, &standard[2]);
    MAP(fprintf, print_file);
    MAP(fscanf, scan_file);
#define STREAM(fn) MAP(fn, stream_adapter<fn>(+fn))
    STREAM(vfprintf);
    STREAM(fclose);
    STREAM(feof);
    STREAM(ferror);
    STREAM(clearerr);
    STREAM(fflush);
    STREAM(fileno);
    STREAM(fgetc);
    STREAM(getc);
    STREAM(fgets);
    STREAM(fread);
    STREAM(fwrite);
    STREAM(fseek);
    STREAM(fseeko);
    STREAM(ftell);
    STREAM(ftello);
    STREAM(fputc);
    STREAM(fputs);
    STREAM(getwc);
    STREAM(fputwc);
    STREAM(ungetc);
    STREAM(ungetwc);
    STREAM(setvbuf);
#undef STREAM
    MAP(__fread_chk, checked_io<void, fread>);
    MAP(__fwrite_chk, checked_io<const void, fwrite>);
    MAP(__write_chk, checked_write);
    MAP(__sendto_chk, checked_sendto);
    MAP(__strlen_chk, checked_strlen);
    MAP(__strchr_chk, checked_strchr);
    MAP(__strncpy_chk2, checked_strncpy);
    MAP(__FD_SET_chk, fd_set_checked);
    MAP(__FD_CLR_chk, fd_clr_checked);
    MAP(__FD_ISSET_chk, fd_isset_checked);
    MAP(getaddrinfo, resolve_address);
    MAP(freeaddrinfo, release_addresses);
    MAP(getnameinfo, resolve_name);
    MAP(gai_strerror, gai_message);
    MAP(sigemptyset, empty_mask);
    MAP(sigfillset, fill_mask);
    MAP(pthread_sigmask, thread_sigmask);
    MAP(sigaction, signal_action);
    MAP(tcgetattr, get_term);
    MAP(tcsetattr, set_term);

    // Both Android targets use IEEE binary128. AArch64 glibc already
    // supplies the matching ABI under the ordinary long double names.
#if defined(__aarch64__)
    static_assert(std::numeric_limits<long double>::digits == 113);
    MAP(fmal, fmal);
    MAP(powl, powl);
    MAP(roundl, roundl);
    MAP(llroundl, llroundl);
    MAP(strtold_l, strtold_l);
#else
    MAP(fmal, fmaf128);
    MAP(powl, powf128);
    MAP(roundl, roundf128);
    MAP(llroundl, llroundf128);
    MAP(strtold_l, strtof128_l);
#endif
#undef MAP
    return nullptr;
}
