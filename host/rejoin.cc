#include "rejoin.h"

#include <array>
#include <charconv>
#include <cstdio>
#include <fcntl.h>
#include <mutex>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>

namespace stain::rejoin {
namespace {
constexpr std::string_view place_key = "placeId=", job_key = "&gameInstanceId=";
constexpr size_t max_query = place_key.size() + 19 + job_key.size() + 36;
constexpr char record[] = "last-server";
constexpr char temporary[] = ".last-server.tmp";
constexpr auto start_window = std::chrono::seconds(15);

// A private request can include a job ID too. Validate the entire selection
// before taking a copy, and never extract a public-looking subset of it.
int64_t public_place(std::string_view query) {
    if (query.size() > max_query || !query.starts_with(place_key)) return 0;
    query.remove_prefix(place_key.size());
    if (query.empty() || query.front() < '1' || query.front() > '9') return 0;
    int64_t place{};
    auto [end, error] = std::from_chars(query.data(), query.data() + query.size(), place);
    if (error != std::errc{}) return 0;
    query.remove_prefix(size_t(end - query.data()));
    if (!query.starts_with(job_key)) return 0;
    query.remove_prefix(job_key.size());
    if (query.size() != 36) return 0;
    bool nonzero = false;
    for (size_t i = 0; i < query.size(); ++i) {
        const char c = query[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return 0;
        } else {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
            nonzero |= c != '0';
        }
    }
    return nonzero ? place : 0;
}

struct Selection {
    std::string query;
    int64_t place;
    Clock::time_point requested;
    unsigned attempt{};
    bool publishing{true}, confirmed{};
};

std::mutex mutex;
int directory = -1;
std::optional<Selection> selected;
unsigned active{};

void forget() {
    if (directory >= 0) unlinkat(directory, record, 0);
}

// The player holds the profile lock. Exclusive creation and rename avoid
// following links or exposing partial records to an open launch screen.
bool save(const std::string& query) {
    const std::string line = query + '\n';
    int fd = openat(directory, temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool written = write(fd, line.data(), line.size()) == ssize_t(line.size());
    if (close(fd) == 0 && written && renameat(directory, temporary, directory, record) == 0)
        return true;
    unlinkat(directory, temporary, 0);
    return false;
}

void commit() {
    if (!save(selected->query)) forget();
    selected.reset();
}
} // namespace

void configure(const std::filesystem::path& profile) {
    std::lock_guard lock(mutex);
    selected.reset();
    active = 0;
    if (directory >= 0) close(directory);
    directory = open(profile.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (directory >= 0) unlinkat(directory, temporary, 0); // Interrupted save.
}

std::string last() {
    std::lock_guard lock(mutex);
    if (directory < 0) return {};
    int fd = openat(directory, record, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) return {};
    struct stat file{};
    std::array<char, max_query + 2> buffer;
    ssize_t size = 0;
    if (fstat(fd, &file) == 0 && S_ISREG(file.st_mode) && file.st_uid == geteuid() &&
        (file.st_mode & 07777) == 0600 && file.st_nlink == 1 &&
        file.st_size > 0 && file.st_size < off_t(buffer.size()))
        size = read(fd, buffer.data(), buffer.size());
    close(fd);
    if (size <= 0 || size != file.st_size) return {};
    std::string_view query(buffer.data(), size_t(size));
    if (!query.ends_with('\n')) return {};
    query.remove_suffix(1);
    return public_place(query) ? std::string(query) : std::string{};
}

void clear() {
    std::lock_guard lock(mutex);
    selected.reset();
    active = 0;
    forget();
}

void requested(std::string_view selection, Clock::time_point now) {
    std::lock_guard lock(mutex);
    selected.reset();
    if (directory < 0) return;
    if (auto place = public_place(selection))
        selected = Selection{std::string(selection), place, now};
}

void published(bool success) {
    std::lock_guard lock(mutex);
    if (!selected || !selected->publishing) return;
    selected->publishing = false;
    if (!success) {
        if (selected->confirmed) forget();
        selected.reset();
    } else if (selected->confirmed) commit();
}

void started(unsigned attempt, Clock::time_point now) {
    std::lock_guard lock(mutex);
    if (!attempt || directory < 0) return;
    active = attempt;
    // A reentrant load may still be waiting for publishRaw to return. A
    // subsequent start alone cannot supersede a completed experience.
    if (!selected || selected->confirmed) return;
    // Bind to one prompt start only. A busy server may then take longer
    // to load. Another start, even in the same place, loses the binding.
    if (selected->attempt || now < selected->requested || now - selected->requested >= start_window)
        selected.reset();
    else selected->attempt = attempt;
}

void loaded(unsigned attempt, int64_t place) {
    std::lock_guard lock(mutex);
    if (!active || active != attempt || place <= 0) return;
    active = 0;
    // A new game with no matching public selection supersedes any previous
    // record. Denied or abandoned joins never reach this callback.
    if (!selected || selected->attempt != attempt || selected->place != place) {
        if (selected && (selected->attempt == attempt || selected->confirmed)) selected.reset();
        forget();
        return;
    }
    selected->confirmed = true;
    if (!selected->publishing) commit();
}

void stopped(unsigned attempt) {
    std::lock_guard lock(mutex);
    if (!active || active != attempt) return;
    active = 0;
    if (selected && selected->attempt == attempt) selected.reset();
}
} // namespace stain::rejoin
