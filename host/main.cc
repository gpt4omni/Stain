#include "activity.h"
#include "profile.h"
#include "assets.h"
#include "audio_device.h"
#include "display.h"
#include "java.h"
#include "jni_vm.h"
#include "loader.h"
#include "looper.h"
#include "platform.h"
#include "rejoin.h"
#include "runtime.h"
#include "session.h"
#include "webview.h"
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
namespace fs=std::filesystem;
using namespace std::literals;
using Clock=std::chrono::steady_clock;

// Blood owns scheduling. The host owns the window, activity and looper.
// Keep native exceptions out of the C ABI and preserve main's exit behavior.
namespace {
template<auto operation, typename... Args>
auto invoke_host(Args... args) noexcept {
    try {
        return operation(args...);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "stain: %s\n", error.what());
        std::_Exit(1);
    } catch (...) {
        std::fputs("stain: native event processing failed\n", stderr);
        std::_Exit(1);
    }
}
}

extern "C" {
bool stain_loop_pump() noexcept { return invoke_host<stain_pump>(); }
float stain_loop_refresh() noexcept { return invoke_host<stain_display_refresh_rate>(); }
void stain_loop_set_refresh(float hz) noexcept { invoke_host<stain_looper_set_refresh_rate>(hz); }
void stain_loop_tick() noexcept {
    invoke_host<stain_activity_tick>();
#if defined(__GLIBC__)
    // Menu is attempt zero. Reclaim startup and join scratch pages once
    // per completed load, outside client callbacks and frame presentation.
    using Phase = StainFrameState::Phase;
    static unsigned trimmed_attempt = ~0u;
    auto state = stain_frame_state();
    if ((state.phase == Phase::Menu || state.phase == Phase::Game) &&
        state.attempt != trimmed_attempt) {
        trimmed_attempt = state.attempt;
        malloc_trim(0);
    }
#endif
}
void stain_loop_poll() noexcept { invoke_host<stain_activity_poll>(); }
void stain_loop_checkpoint(bool finish) noexcept { invoke_host<stain_checkpoint>(finish); }
bool stain_loop_wait() noexcept {
    return invoke_host<stain_display_wait>(invoke_host<stain_looper_fd>(), invoke_host<stain_looper_frame_fd>());
}
uint64_t stain_loop_now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
bool stain_loop_ready() noexcept { return invoke_host<stain_app_ready>(); }
void stain_loop_announce(uint64_t elapsed_ns) noexcept {
    std::fprintf(stderr, "stain: app ready after %.3f s\n", elapsed_ns / 1e9);
}
uint64_t stain_loop_frames() noexcept { return invoke_host<stain_frames>(); }
void stain_loop_report(bool ready, uint64_t frames) noexcept {
    std::fprintf(stderr, "stain: app ready: %s, %llu successful presentations\n",
                 ready ? "yes" : "no", static_cast<unsigned long long>(frames));
}
}

namespace {
// Reuse the launcher's open directory. A second open would conflict with our
// own lock. Keep it until _Exit, but never pass it through another exec.
bool claim_profile(const fs::path& profile, bool smoke) {
    int fd = -1;
    if (auto text = std::getenv("STAIN_PROFILE_FD")) {
        auto end = text + std::string_view(text).size();
        auto parsed = std::from_chars(text, end, fd);
        struct stat expected{}, held{};
        if (parsed.ec != std::errc{} || parsed.ptr != end || fd < 0 ||
            fstat(fd, &held) || !S_ISDIR(held.st_mode) ||
            fstatat(AT_FDCWD, profile.c_str(), &expected, smoke ? AT_SYMLINK_NOFOLLOW : 0) ||
            expected.st_dev != held.st_dev || expected.st_ino != held.st_ino ||
            fcntl(fd, F_SETFD, FD_CLOEXEC) || unsetenv("STAIN_PROFILE_FD")) return false;
    } else {
        fs::create_directories(profile);
        fd = open(profile.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | (smoke ? O_NOFOLLOW : 0));
    }
    return fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0;
}

int run(int argc,char** argv){
    auto launch=stain_loop_now_ns();
    umask(0077);
    if(argc>=3 && argv[1]=="--assets"sv){
        if(!stain_assets_init(argv[2]))return 1;
        return stain_assets_benchmark(argc==4 && argv[3]=="zip"sv);
    }
    if(argc<5 || argv[1]!="--package"sv || argv[3]!="--profile"sv){
        fputs("Start the runtime with the stain launcher.\n",stderr); return 2;
    }
    auto package=fs::canonical(argv[2]);
    auto apk=package/"base.apk";
    auto profile=fs::absolute(argv[4]);
    auto files=profile/"files";
    bool smoke=false;
    for(int i=5;i<argc;i++){
        if(argv[i]=="--smoke"sv)smoke=true;

        else return 2;
    }
    if (!claim_profile(profile, smoke)) {
        fputs("stain: cannot lock the selected profile.\n", stderr);
        return 1;
    }
    const auto retry = std::getenv("STAIN_REJOIN");
    const bool rejoin = !smoke && retry && retry == "1"sv;
    if (!smoke) {
        stain::rejoin::configure(profile);
        if (rejoin && stain::rejoin::last().empty()) {
            std::fputs("stain: no saved server. Choose a public server from Servers first.\n", stderr);
            return 1;
        }
    }
    for(auto dir:{"files","cache","code_cache","external/files","external/obb"})
        fs::create_directories(profile/dir);
    fs::current_path(files);
    setenv("STAIN_PACKAGE",package.c_str(),1);
    setenv("STAIN_VERSION_CODE",package.filename().c_str(),1);
    {
        std::ifstream metadata(package/"version.txt");
        std::string version;
        if (std::getline(metadata, version)) setenv("STAIN_VERSION_NAME", version.c_str(), 1);
    }
    stain_record(getenv("STAIN_METER"), !smoke);
    if (const char* trace = std::getenv("STAIN_TRACE_FILE"); !smoke && trace && *trace) {
        if (!stain::profile::enabled()) return 1;
        dprintf(STDOUT_FILENO, "Recording detailed timings in %s\nRun stain analyze after you finish playing.\n", trace);
    }
    if(!stain_assets_init(apk.c_str()))return 1;
    int w=1280,h=720;
    auto window=stain_display(&w,&h);
    if(!window){fputs("stain: window creation failed\n",stderr);return 1;}
    stain::audio::init();
    auto refresh = stain_display_refresh_rate();
    stain_looper_set_refresh_rate(refresh);
    stain_configure(files.c_str());
    stain_env();
    stain_java_config(apk.c_str(),files.c_str(),package.c_str(),w,h);
    stain_exports();
    if(smoke)fprintf(stderr,"stain: window %dx%d, loading client\n",w,h);
    auto handle = [&] {
        stain::profile::Scope load_time(stain::profile::Stage::Load);
        return stain_load((package/"libroblox.so").c_str(),stain_resolve);
    }();
    if(!handle)return 3;
    using Load=jint(*)(JavaVM*,void*);
    auto onload=reinterpret_cast<Load>(stain_symbol(handle,"JNI_OnLoad"));
    if(smoke)fputs("stain: library loaded\n",stderr);
    if(!onload || onload(stain_vm(),nullptr)<JNI_VERSION_1_1){
        fputs("stain: JNI initialization failed\n",stderr);return 4;}
    if(smoke)fputs("stain: JNI initialized\n",stderr);
    if (!smoke) {
        stain::profile::Scope session_time(stain::profile::Stage::Session);
        stain::session::open(profile, handle);
        stain::web::enable();
    }
    if(stain_activity_start(handle,apk.c_str(),files.c_str(),package.c_str(),w,h,window)){
        stain::session::close();
        return 5;
    }
    if (rejoin) stain_activity_rejoin();
    if(smoke)fputs("stain: activity started\n",stderr);
    if (stain::profile::enabled())
        stain::profile::record(stain::profile::Stage::Startup, stain_loop_now_ns() - launch);
    int status = stain_runtime_run(refresh, smoke, launch);
    if (stain_last_trap_code()) {
        std::fprintf(stderr, "stain: event loop failed: %s\n", stain_last_trap_msg());
        status = 1;
    }
    {
        stain::profile::Scope shutdown(stain::profile::Stage::Shutdown);
        stain::web::stop();
        stain_activity_stop();
        stain::session::close();
    }
    // The loop flushes before shutdown. Stop/terminate can deliver another
    // outcome even when the client never presents a further frame.
    if (stain::join::enabled) stain_checkpoint(true);
    stain_display_close();
    return status;
}
}
int main(int argc,char** argv) {
    try {
        int rc=run(argc,argv);
        fflush(nullptr);
        // Guest workers may still own references into the activity. Use
        // process teardown after the Android lifecycle has finished.
        std::_Exit(rc);
    } catch(const std::exception& e) {
        fprintf(stderr,"stain: %s\n",e.what());
        std::_Exit(1);
    }
}
