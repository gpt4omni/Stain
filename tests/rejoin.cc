#include "rejoin.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using namespace stain::rejoin;

namespace {
const std::string uuid = "12345678-9abc-4def-9876-123456789abc";
const std::string first = "placeId=42&gameInstanceId=" + uuid;
const std::string second = "placeId=42&gameInstanceId=12345678-9ABC-4DEF-9876-123456789ABD";
constexpr auto now = Clock::time_point{} + 1h;

void join(std::string_view query, int64_t place = 42) {
    requested(query, now);
    published(true);
    started(1, now + 1s);
    loaded(1, place);
    stopped(1);
}

void lifecycle() {
    requested(first, now);
    published(true);
    started(7, now + 1s);
    loaded(7, 0);
    loaded(7, -1);
    loaded(6, 42);
    stopped(6);
    assert(last().empty());
    loaded(7, 42);
    stopped(7);
    loaded(7, 999);
    assert(last() == first);

    // A failed join preserves the last successful one. A later ordinary
    // load supersedes it, including in the same place.
    requested(second, now);
    published(true);
    started(8, now + 1s);
    stopped(8);
    loaded(8, 42);
    assert(last() == first);
    started(9, now + 2s);
    loaded(9, 42);
    assert(last().empty());

    // A worker may report a completed experience before publishRaw returns.
    requested(second, now);
    std::thread([] {
        started(10, now);
        loaded(10, 42);
        stopped(10);
    }).join();
    assert(last().empty());
    published(true);
    assert(last() == second);
    requested(first, now);
    started(11, now);
    loaded(11, 42);
    published(false);
    assert(last().empty());

    requested(first, now);
    published(false);
    started(12, now);
    loaded(12, 42);
    assert(last().empty());
    requested(first, now);
    published(true);
    started(13, now + 1min);
    loaded(13, 42);
    assert(last().empty());

    requested(first, now);
    published(true);
    started(14, now);
    started(15, now);
    loaded(14, 42);
    loaded(15, 42);
    assert(last().empty());
    requested(first, now);
    published(true);
    join(second);
    assert(last() == second);
    join(first, 41);
    assert(last().empty());

    // An unrelated load finishing during a new selection must not consume it.
    started(16, now);
    requested(first, now + 1s);
    published(true);
    loaded(16, 42);
    assert(last().empty());
    started(17, now + 2s);
    loaded(17, 42);
    assert(last() == first);
    requested(second, now);
    started(18, now);
    clear();
    loaded(18, 42);
    published(true);
    assert(last().empty());

    // If a second start arrives before the first publication returns,
    // only a confirmed second load supersedes the first experience.
    requested(first, now);
    started(19, now);
    loaded(19, 42);
    started(20, now);
    stopped(20);
    published(true);
    assert(last() == first);
    requested(second, now);
    started(21, now);
    loaded(21, 42);
    started(22, now);
    loaded(22, 42);
    published(true);
    assert(last().empty());
}

void validation(const fs::path& file) {
    const std::string maximum = "placeId=9223372036854775807&gameInstanceId=" + uuid;
    join(maximum, std::numeric_limits<int64_t>::max());
    assert(last() == maximum);
    clear();
    auto reject = [&](const std::string& query) {
        requested(first, now);
        published(true);
        join(query);
        assert(!fs::exists(file));
        std::ofstream(file) << query << '\n';
        assert(last().empty());
        fs::remove(file);
    };
    for (auto bad : {"", "0", "042", "+42", "-42", "4.2", " 42", "42 ", "4a", "9223372036854775808"})
        reject("placeId=" + std::string(bad) + "&gameInstanceId=" + uuid);
    for (auto bad : {"", "job-1", "00000000-0000-0000-0000-000000000000",
                     "12345678-9abc-4def-9876-123456789abg", "123456789abc-4def-9876-123456789abc-",
                     "12345678-9abc-4def-9876-123456789ab", "12345678-9abc-4def-9876-123456789abcd"})
        reject("placeId=42&gameInstanceId=" + std::string(bad));
    for (auto field : {"linkCode", "accessCode", "reservedServerAccessCode", "gameInstanceId", "placeId"}) {
        auto extra = "&" + std::string(field) + "=x";
        reject("placeId=42" + extra);
        reject(first + extra);
        reject("placeId=42" + extra + "&gameInstanceId=" + uuid);
    }
    reject("roblox://experiences/start?" + first);
    reject(first + '\n');
    reject(first + '\0');
    reject(first + std::string(1024, 'a'));
}

void storage(const fs::path& profile) {
    auto file = profile / "last-server";
    auto other = profile / "other";
    umask(0);
    join(first);
    umask(0077);
    struct stat info{};
    assert(lstat(file.c_str(), &info) == 0 && S_ISREG(info.st_mode) && (info.st_mode & 07777) == 0600);
    std::ifstream held(file);
    join(second);
    std::string line;
    assert(std::getline(held, line) && line == first && !held.eof() && held.peek() == EOF);
    configure(profile);
    assert(last() == second);
    assert(chmod(file.c_str(), 0644) == 0);
    assert(last().empty());
    assert(chmod(file.c_str(), 0600) == 0);
    fs::create_hard_link(file, other);
    assert(last().empty());
    fs::remove(file);
    fs::create_symlink("other", file);
    assert(last().empty());
    join(first);
    assert(last() == first);
    assert(std::getline(std::ifstream(other), line) && line == second);
    clear();
    assert(!fs::exists(file));
    assert(mkfifo(file.c_str(), 0600) == 0);
    assert(last().empty());
    fs::remove(file);
    std::ofstream(file) << first; // Interrupted line
    assert(last().empty());
    fs::remove(file);
    fs::remove(other);

    // A failed rename must leave the existing directory intact, clean
    // up the temporary file and allow a subsequent valid replacement.
    fs::create_directory(file);
    join(first);
    assert(last().empty() && fs::is_directory(file));
    fs::remove(file);
    assert(fs::is_empty(profile));
    join(second);
    assert(last() == second);
    clear();
    assert(fs::is_empty(profile));
}
} // namespace

int main() {
    umask(0077);
    char name[] = "rejoin-test-XXXXXX";
    if (!mkdtemp(name)) return 1;
    fs::path profile(name);
    join(first);
    assert(last().empty());
    configure(profile / "missing");
    join(first);
    assert(last().empty() && fs::is_empty(profile));
    configure(profile);
    lifecycle();
    validation(profile / "last-server");
    storage(profile);
    fs::remove_all(profile);
}
