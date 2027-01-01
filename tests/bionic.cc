#include "bionic.h"
#include "join.h"
#include "profile.h"

#undef NDEBUG
#include <cassert>
#include <barrier>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <locale.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
template<class Fn>
Fn* lookup(const char* name) {
    void* addr = stain_bionic(name);
    assert(addr);
    return reinterpret_cast<Fn*>(addr);
}

void sync_test() {
    using Op = int(void*);
    auto lock = lookup<Op>("pthread_mutex_lock");
    auto unlock = lookup<Op>("pthread_mutex_unlock");
    auto destroy = lookup<Op>("pthread_mutex_destroy");
    auto trylock = lookup<Op>("pthread_mutex_trylock");

    // Bionic permits 4-byte alignment, even on 64-bit Android.
    alignas(8) uint32_t storage[12]{};
    uint32_t* m = storage + 1;
    storage[11] = 0xcafe;
    int count = 0;
    std::barrier start(8);
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            for (int n = 0; n < 1000; ++n) {
                assert(lock(m) == 0);
                ++count;
                assert(unlock(m) == 0);
            }
        });
    }
    for (auto& t : threads) t.join();
    assert(count == 8000);
    assert(destroy(m) == 0);

    *m = 1u << 14;  // Static recursive initializer.
    assert(lock(m) == 0 && trylock(m) == 0);
    assert(unlock(m) == 0 && unlock(m) == 0 && destroy(m) == 0);

    std::memset(m, 0xaa, 40);
    auto init = lookup<int(void*, const pthread_mutexattr_t*)>("pthread_mutex_init");
    assert(init(m, nullptr) == 0);
    assert(lock(m) == 0 && trylock(m) == EBUSY);
    uint32_t cond[12]{2};  // Static CLOCK_MONOTONIC initializer.
    // Empty pulses on a static condition must leave it lazy and must not
    // turn into a pending notification for its first waiter.
    const uint32_t untouched[12]{2};
    assert(lookup<Op>("pthread_cond_signal")(cond) == 0);
    assert(lookup<Op>("pthread_cond_broadcast")(cond) == 0);
    assert(std::memcmp(cond, untouched, sizeof(cond)) == 0);
    auto timed = lookup<int(void*, void*, const timespec*)>("pthread_cond_timedwait");
    timespec past{};
    assert(timed(cond, m, &past) == ETIMEDOUT);
    auto clockwait = lookup<int(void*, void*, clockid_t, const timespec*)>("pthread_cond_clockwait");
    auto monotonic = lookup<int(void*, void*, const timespec*)>("pthread_cond_timedwait_monotonic_np");
    assert(clockwait(cond, m, CLOCK_REALTIME, &past) == ETIMEDOUT);
    assert(clockwait(cond, m, CLOCK_PROCESS_CPUTIME_ID, nullptr) == EINVAL);
    assert(monotonic(cond, m, &past) == ETIMEDOUT);
    // A zero deadline is in the past on both clocks. Check that a future
    // monotonic value is not mistaken for an expired wall-clock deadline.
    // Allow spurious wakes and put no upper bound on scheduling latency.
    auto future = [&](auto wait, void* condition) {
        timespec due{}, now{};
        assert(clock_gettime(CLOCK_MONOTONIC, &due) == 0);
        due.tv_nsec += 2'000'000;
        due.tv_sec += due.tv_nsec / 1'000'000'000;
        due.tv_nsec %= 1'000'000'000;
        int rc;
        do {
            rc = wait(condition, m, &due);
        } while (rc == 0);
        assert(rc == ETIMEDOUT && trylock(m) == EBUSY);
        assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
        assert(now.tv_sec > due.tv_sec || (now.tv_sec == due.tv_sec && now.tv_nsec >= due.tv_nsec));
    };
    future(timed, cond);
    uint32_t realtime[12]{};
    future(monotonic, realtime); // Explicit clock overrides the default initializer.
    assert(lookup<Op>("pthread_cond_destroy")(realtime) == 0);
    assert(trylock(m) == EBUSY);
    bool ready = false;
    std::thread t([&] {
        assert(lock(m) == 0);
        ready = true;
        assert(lookup<Op>("pthread_cond_signal")(cond) == 0);
        assert(unlock(m) == 0);
    });
    auto wait = lookup<int(void*, void*)>("pthread_cond_wait");
    while (!ready) assert(wait(cond, m) == 0);
    assert(unlock(m) == 0);
    t.join();
    assert(lookup<Op>("pthread_cond_destroy")(cond) == 0);
    assert(destroy(m) == 0 && storage[11] == 0xcafe);

    uint32_t rw[14];
    std::memset(rw, 0xaa, sizeof(rw));
    auto init_rw = lookup<int(void*, const pthread_rwlockattr_t*)>("pthread_rwlock_init");
    assert(init_rw(rw, nullptr) == 0);
    assert(lookup<Op>("pthread_rwlock_rdlock")(rw) == 0);
    assert(lookup<Op>("pthread_rwlock_unlock")(rw) == 0);
    assert(lookup<Op>("pthread_rwlock_wrlock")(rw) == 0);
    assert(lookup<Op>("pthread_rwlock_unlock")(rw) == 0);
    assert(lookup<Op>("pthread_rwlock_destroy")(rw) == 0);

    // Two 16-byte guest semaphores, one aligned to 4 and one to 8, with
    // guard words on both sides. Exchange the payload only via post/wait.
    alignas(8) uint32_t sem[11]{};
    sem[0] = sem[5] = sem[10] = 0xcafe;
    auto* send = sem + 1;
    auto* reply = sem + 6;
    auto sem_init = lookup<int(void*, int, unsigned)>("sem_init");
    auto post = lookup<Op>("sem_post");
    auto take = lookup<Op>("sem_wait");
    auto sem_destroy = lookup<Op>("sem_destroy");
    assert(sem_init(send, 1, 0) == -1 && errno == ENOTSUP);
    assert(sem_init(send, 0, std::numeric_limits<unsigned>::max()) == -1 && errno == EINVAL);
    assert(sem_init(send, 0, 0) == 0 && sem_init(reply, 0, 0) == 0);
    int payload = 0;
    std::thread worker([&] {
        for (int i = 1; i <= 64; ++i) {
            assert(take(send) == 0 && payload == i);
            payload = -i;
            assert(post(reply) == 0);
        }
    });
    for (int i = 1; i <= 64; ++i) {
        payload = i;
        assert(post(send) == 0);
        assert(take(reply) == 0 && payload == -i);
    }
    worker.join();
    assert(sem_destroy(send) == 0 && sem_destroy(reply) == 0);
    assert(sem[0] == 0xcafe && sem[5] == 0xcafe && sem[10] == 0xcafe);
}

void deadline_test() {
    using Op = int(void*);
    using Timed = int(void*, const timespec*);
    using Clock = int(void*, clockid_t, const timespec*);
    const timespec past{};
    uint32_t m[10]{}, rw[14]{};
    assert(lookup<Clock>("pthread_mutex_clocklock")(m, CLOCK_PROCESS_CPUTIME_ID, nullptr) == EINVAL);
    assert(lookup<Clock>("pthread_rwlock_clockrdlock")(rw, CLOCK_PROCESS_CPUTIME_ID, &past) == EINVAL);
    assert(lookup<Clock>("pthread_rwlock_clockwrlock")(rw, CLOCK_PROCESS_CPUTIME_ID, nullptr) == EINVAL);
    assert(lookup<Op>("pthread_mutex_lock")(m) == 0);
    assert(lookup<Op>("pthread_rwlock_wrlock")(rw) == 0);
    // An expired deadline still succeeds on a free lock. These calls must
    // observe the locks acquired above, even when called on another thread.
    std::thread contender([&] {
        assert(lookup<Op>("pthread_rwlock_tryrdlock")(rw) == EBUSY);
        assert(lookup<Op>("pthread_rwlock_trywrlock")(rw) == EBUSY);
        for (auto name : {"pthread_mutex_timedlock", "pthread_mutex_timedlock_monotonic_np"})
            assert(lookup<Timed>(name)(m, &past) == ETIMEDOUT);
        for (auto name : {"pthread_rwlock_timedrdlock", "pthread_rwlock_timedwrlock",
                          "pthread_rwlock_timedrdlock_monotonic_np", "pthread_rwlock_timedwrlock_monotonic_np"})
            assert(lookup<Timed>(name)(rw, &past) == ETIMEDOUT);
        assert(lookup<Clock>("pthread_mutex_clocklock")(m, CLOCK_MONOTONIC, &past) == ETIMEDOUT);
        assert(lookup<Clock>("pthread_rwlock_clockrdlock")(rw, CLOCK_REALTIME, &past) == ETIMEDOUT);
        assert(lookup<Clock>("pthread_rwlock_clockwrlock")(rw, CLOCK_MONOTONIC, &past) == ETIMEDOUT);
    });
    contender.join();
    assert(lookup<Op>("pthread_rwlock_unlock")(rw) == 0);
    assert(lookup<Op>("pthread_mutex_unlock")(m) == 0);
    assert(lookup<Timed>("pthread_mutex_timedlock")(m, nullptr) == 0);
    assert(lookup<Op>("pthread_mutex_unlock")(m) == 0);
    assert(lookup<Op>("pthread_mutex_destroy")(m) == 0);
    assert(lookup<Timed>("pthread_rwlock_timedrdlock")(rw, &past) == 0);
    assert(lookup<Op>("pthread_rwlock_unlock")(rw) == 0);
    assert(lookup<Op>("pthread_rwlock_destroy")(rw) == 0);

    alignas(8) uint32_t sem[5]{0, 0, 0, 0, 42};
    int permits;
    auto getvalue = lookup<int(void*, int*)>("sem_getvalue");
    auto trywait = lookup<Op>("sem_trywait");
    assert(lookup<int(void*, int, unsigned)>("sem_init")(sem, 0, 1) == 0);
    assert(getvalue(sem, &permits) == 0 && permits == 1);
    assert(trywait(sem) == 0);
    assert(trywait(sem) == -1 && errno == EAGAIN);
    assert(getvalue(sem, &permits) == 0 && permits == 0);
    assert(lookup<Clock>("sem_clockwait")(sem, CLOCK_MONOTONIC, &past) == -1 && errno == ETIMEDOUT);
    for (auto name : {"sem_timedwait", "sem_timedwait_monotonic_np"}) {
        assert(lookup<Timed>(name)(sem, &past) == -1 && errno == ETIMEDOUT);
        assert(lookup<Op>("sem_post")(sem) == 0);
        assert(lookup<Timed>(name)(sem, &past) == 0);
    }
    assert(lookup<Op>("sem_destroy")(sem) == 0 && sem[4] == 42);
}

// Trap the expected abort in a child so tests never dump core.
void expect_bounds_error(auto test) {
    auto child = fork();
    assert(child >= 0);
    if (!child) {
        close(STDERR_FILENO);
        signal(SIGABRT, [](int) { _exit(42); });
        test();
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 42);
}

void checked_strchr_test() {
    auto find = lookup<const char*(const char*, int, size_t)>("__strchr_chk");
    char bytes[64];
    for (size_t n = 1; n <= sizeof(bytes); ++n) {
        // End at the object boundary for every alignment and tail length.
        auto* s = bytes + sizeof(bytes) - n;
        std::memset(s, 'a', n);
        s[n - 1] = 0;
        assert(find(s, 'b', n) == nullptr);
        assert(find(s, 256, n) == s + n - 1);
        assert(find(s, 0, SIZE_MAX) == s + n - 1);
        s[n - 1] = static_cast<char>(0xff);
        assert(find(s, -1, n) == s + n - 1); // Match before exhaustion, without a NUL.
        s[0] = 0;
        assert(find(s, 0xff, n) == nullptr);
    }
    const char repeated[] = "abcxx";
    assert(find(repeated, 'x', sizeof(repeated)) == repeated + 3);
    expect_bounds_error([&] { find("abc", 'a', 0); });
    expect_bounds_error([&] { find("0123456789abcdefg", 'g', 16); });
}

void stdio_test() {
    auto* streams = lookup<unsigned char>("__sF");
    auto fd = lookup<int(FILE*)>("fileno");
    assert(fd(reinterpret_cast<FILE*>(streams)) == STDIN_FILENO);
    assert(fd(reinterpret_cast<FILE*>(streams + 152)) == STDOUT_FILENO);
    assert(fd(reinterpret_cast<FILE*>(streams + 304)) == STDERR_FILENO);
    assert(fd(*lookup<FILE*>("stderr")) == STDERR_FILENO);

    FILE* file = std::tmpfile();
    assert(file);
    auto put = lookup<size_t(const void*, size_t, size_t, FILE*, size_t)>("__fwrite_chk");
    auto get = lookup<size_t(void*, size_t, size_t, FILE*, size_t)>("__fread_chk");
    assert(fd(file) == fileno(file));
    assert(put("abcd", 0, SIZE_MAX, file, 0) == 0);
    expect_bounds_error([&] { put("abcd", 2, SIZE_MAX / 2 + 1, file, SIZE_MAX); });
    assert(put("abcd", 2, 2, file, 4) == 2);
    rewind(file);
    char bytes[4]{};
    assert(get(bytes, SIZE_MAX, 0, file, 0) == 0);
    expect_bounds_error([&] { get(bytes, 2, 2, file, 3); });
    assert(get(bytes, 2, 2, file, 4) == 2 && !std::memcmp(bytes, "abcd", 4));
    assert(lookup<int(FILE*)>("fclose")(file) == 0);
}

void address_profile_test() {
    using stain::bionic::Address;
    auto resolve = lookup<int(const char*, const char*, const Address*, Address**)>("getaddrinfo");
    auto release = lookup<void(Address*)>("freeaddrinfo");
    char dir[] = "/tmp/stain-resolver-XXXXXX";
    assert(mkdtemp(dir));
    auto path = std::string(dir) + "/profile.jsonl";
    assert(!setenv("STAIN_TRACE_FILE", path.c_str(), 1));
    stain::profile::start("1");
    unsetenv("STAIN_TRACE_FILE");
    std::ifstream trace(path);
    assert(trace && !unlink(path.c_str()) && !rmdir(dir));
    Address hint{}, *result{};
    hint.flags = 4 | 8; // No DNS or service name lookups.
    assert(!resolve("192.0.2.23", "8080", &hint, &result));
    release(result);
    assert(resolve("bad-address", "8080", &hint, &result) == 8 && !result);
    assert(resolve("192.0.2.23", "65536", &hint, &result) == 9 && !result);
    assert(stain::profile::cut(true));
    stain::profile::publish({});
    std::string row;
    assert(std::getline(trace, row));
    // The out-of-range port is rejected before getaddrinfo.
    assert(row.find("\"resolve\":{\"count\":2,") != row.npos);
    assert(row.find("192.0.2.23") == row.npos && row.find("bad-address") == row.npos);
}

void address_test() {
    using stain::bionic::Address;
    auto resolve = lookup<int(const char*, const char*, const Address*, Address**)>("getaddrinfo");
    auto release = lookup<void(Address*)>("freeaddrinfo");
    auto reverse = lookup<int(const sockaddr*, socklen_t, char*, size_t, char*, size_t, int)>("getnameinfo");
    auto message = lookup<const char*(int)>("gai_strerror");
    Address hint{}, *result{};
    using namespace stain::join;
    using Phase = StainFrameState::Phase;
    state.store({Phase::Joining, 0, 1});
    hint.flags = 0x10; // Rejected by the adapter before libc.
    assert(resolve(nullptr, nullptr, &hint, &result) == 3 && state.load().flags == 0);
    enabled = true;
    assert(resolve(nullptr, nullptr, &hint, &result) == 3 && state.load().flags == (Resolver | Failed));
    state.store({Phase::Joining, 0, 2});
    hint.flags = 4 | 8;  // Numeric host and service only.
    assert(resolve("127.0.0.1", "8080", &hint, &result) == 0);
    assert(state.load().flags == Resolver);
    assert(result && result->addr && result->addr->sa_family == AF_INET);
    char host[32]{}, service[16]{};
    assert(reverse(result->addr, result->len, host, sizeof(host), service, sizeof(service), 2 | 8) == 0);
    assert(!strcmp(host, "127.0.0.1") && !strcmp(service, "8080"));
    constexpr size_t oversized = size_t{std::numeric_limits<socklen_t>::max()} + 1;
    assert(reverse(result->addr, result->len, host, oversized, service, sizeof(service), 2 | 8) == 14);
    assert(reverse(result->addr, result->len, host, sizeof(host), service, oversized, 2 | 8) == 14);
    release(result);
    assert(resolve("invalid", "8080", &hint, &result) == 8 && !result);
    assert(state.load().flags == (Resolver | Failed));
    state.store({Phase::Joining, 0, 3});
    hint.family = AF_INET6;
    hint.type = SOCK_DGRAM;
    hint.protocol = IPPROTO_UDP;
    assert(resolve("::1", "65535", &hint, &result) == 0);
    assert(result && result->family == AF_INET6 && result->protocol == IPPROTO_UDP);
    assert(reverse(result->addr, result->len, host, sizeof(host), service, sizeof(service), 2 | 8) == 0);
    assert(!strcmp(host, "::1") && !strcmp(service, "65535"));
    assert(reverse(result->addr, result->len, host, 1, service, sizeof(service), 2 | 8) == 14);
    release(result);
    assert(state.load().flags == Resolver);
    // glibc silently truncates oversized decimal ports to 16 bits.
    assert(resolve("::1", "65536", &hint, &result) == 9 && !result);
    assert(resolve("::1", " \t+65537", &hint, &result) == 9 && !result);
    assert(resolve("::1", "-1", &hint, &result) == 8 && !result);
    assert(resolve("::1", "18446744073709551616", &hint, &result) == 8 && !result);
    assert(resolve("::1", " +65535", &hint, &result) == 0);
    assert(result && ntohs(reinterpret_cast<sockaddr_in6*>(result->addr)->sin6_port) == 65535);
    release(result);
    assert(state.load().flags == (Resolver | Failed));
    hint.protocol = IPPROTO_TCP;
    assert(resolve("::1", "8080", &hint, &result) == 12 && !result);
    hint.type = SOCK_STREAM;
    hint.protocol = IPPROTO_UDP;
    assert(resolve("::1", "8080", &hint, &result) == 12 && !result);
    assert(!strcmp(message(12), "Invalid value for hints"));
    assert(!strcmp(message(13), "Resolved protocol is unknown"));
    state.store({Phase::Joining, 0, 4});
    assert(!note(Failed, 3) && !state.load().flags); // Delayed response from a previous attempt.
    state.store({Phase::Game, 0, 4});
    assert(!note(Failed, 4) && !state.load().flags);
}

void long_double_test() {
#if defined(__aarch64__)
    using Quad = long double;
#else
    using Quad = __float128;
#endif
    assert(lookup<Quad(Quad, Quad, Quad)>("fmal")(0.5, 3, 0.5) == 2);
    assert(lookup<Quad(Quad, Quad)>("powl")(2, 5) == 32);
    assert(lookup<Quad(Quad)>("roundl")(-0.5) == -1);
    assert(lookup<long long(Quad)>("llroundl")(0.5) == 1);

    auto parse = lookup<Quad(const char*, char**, locale_t)>("strtold_l");
    locale_t locale = newlocale(LC_NUMERIC_MASK, "C", nullptr);
    assert(locale);
    char* tail;
    // The low bit is beyond the precision of x86-64 host long double.
    Quad value = parse("0x1.0000000000000001p0x", &tail, locale);
    assert(value - 1 == 0x1p-64 && *tail == 'x');
    freelocale(locale);
}
}  // namespace

int main() {
    for (auto name : {"", "memcpy", "xscanf", "sysconF", "__strchr_chK", "_fread_chk"})
        assert(stain_bionic(name) == nullptr);
    assert(stain_bionic(nullptr) == nullptr);
    assert(lookup<int*()>("__errno")() == &errno);
    auto conf = lookup<long(int)>("sysconf");
    auto page = lookup<int()>("getpagesize")();
    auto aux = lookup<unsigned long(unsigned long)>("getauxval");
    assert(page == getpagesize() && aux(AT_PAGESZ) == static_cast<unsigned long>(page));
    assert(conf(0x27) == page && conf(0x28) == page);
    assert(lookup<decltype(pthread_atfork)>("pthread_atfork") == pthread_atfork);
    assert(conf(0x61) == sysconf(_SC_NPROCESSORS_ONLN));
    assert(conf(-1) == -1 && errno == EINVAL);
    char value[92];
    auto get = lookup<int(const char*, char*)>("__system_property_get");
    assert(get("ro.build.version.sdk", value) == 2 && !strcmp(value, "35"));
    assert(get("ro.build.version.release", value) == 2 && !strcmp(value, "15"));
#if defined(__aarch64__)
    constexpr auto abi = "arm64-v8a", device = "Linux aarch64";
#else
    constexpr auto abi = "x86_64", device = "Linux x86_64";
#endif
    for (auto key : {"ro.product.cpu.abi", "ro.product.cpu.abilist", "ro.product.cpu.abilist64"})
        assert(get(key, value) == int(std::strlen(abi)) && !strcmp(value, abi));
    for (auto key : {"ro.product.model", "ro.product.device"})
        assert(get(key, value) == int(std::strlen(device)) && !strcmp(value, device));
    for (auto key : {"ro.product.brand", "ro.product.manufacturer", "ro.product.name"})
        assert(get(key, value) == 5 && !strcmp(value, "Stain"));
    for (auto key : {"ro.product.", "ro.productname", "ro.product.abilist", "unknown"}) {
        value[0] = 'x';
        assert(get(key, value) == 0 && !*value);
    }
    uint64_t mask[2] = {0, 123};
    assert(lookup<int(uint64_t*)>("sigfillset")(mask) == 0 && mask[0] == UINT64_MAX);
    assert(lookup<int(uint64_t*)>("sigemptyset")(mask) == 0 && mask[0] == 0);
    assert(lookup<int(int, const uint64_t*, uint64_t*)>("pthread_sigmask")(SIG_SETMASK, nullptr, mask) == 0);
    assert(mask[1] == 123);
    checked_strchr_test();
    sync_test();
    deadline_test();
    stdio_test();
    address_test();
    long_double_test();
    address_profile_test();
}
