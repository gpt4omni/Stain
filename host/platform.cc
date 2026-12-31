#include "android_api.h"
#include "platform.h"
#include "assets.h"
#include "audio.h"
#include "bionic.h"
#include "configuration.h"
#include "display.h"
#include "framerate.h"
#include "join.h"
#include "loader.h"
#include "looper.h"
#include "preferences.h"
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
namespace {
namespace fs = std::filesystem;
using namespace std::literals;
fs::path data;
std::string assets_root;
stain::framerate::Preferences preferences;
using Config = stain::android::Configuration;
void language(Config*,char* buf){memcpy(buf,"en",2);}
void country(Config*,char* buf){memcpy(buf,"US",2);}
int hidden(Config*){return 1;}
int device_sdk(){return stain::android::sdk;}
int config_sdk(Config*){return device_sdk();}

// Borrow ordinary names for the duration of the syscall. Translated names
// own their bytes without parsing every path component on each lookup.
struct GuestPath {
    const char* original;
    std::string mapped;
    const char* c_str() const { return original ? original : mapped.c_str(); }
};

GuestPath path_of(const char* name){
    std::string_view path(name);
    auto translate = [](std::string_view suffix, std::string_view extra = {}) -> GuestPath {
        // As with fs::path::operator/, an absolute suffix replaces the root.
        if (suffix.starts_with('/')) return {suffix.data(), {}};
        const auto& root = data.native();
        std::string result;
        result.reserve(root.size() + 1 + extra.size() + suffix.size());
        result += root;
        if (!root.empty() && root.back() != '/') result += '/';
        result += extra;
        result += suffix;
        return {nullptr, std::move(result)};
    };
    for (auto prefix : {"/data/user/0/com.roblox.client/"sv, "/data/data/com.roblox.client/"sv})
        if(path.starts_with(prefix)) return translate(path.substr(prefix.size()));
    if(path.starts_with("/sdcard/")) return translate(path.substr(8), "external/");
    if(path=="/system/etc/security/cacerts") return {"/etc/ssl/certs", {}};
    return {name, {}};
}
// Drop repeated separators and current-directory components only. Keep
// ".." intact, since collapsing it can change the target across a symlink.
fs::path preference_name(const fs::path& path) {
    fs::path result;
    for(const auto& part : path) if(!part.empty() && part!=".") result/=part;
    return result;
}
GuestPath settings_path(const char* name) {
    auto mapped=path_of(name);
    if(!preferences.active()) return mapped;
    std::string_view path(mapped.c_str());
    auto slash=path.rfind('/');
    if(slash==path.npos || !path.substr(slash+1).starts_with("GlobalBasicSettings_13.xml")) return mapped;
    // Ordinary absolute names can go straight to the snapshot comparison.
    if(path.starts_with("./") || path.find("//")!=path.npos || path.find("/./")!=path.npos) {
        mapped={nullptr,preference_name(mapped.c_str()).string()};
        path=mapped.c_str();
    }
    if(path.starts_with("appData/GlobalBasicSettings_13.xml")) {
        std::error_code error;
        if(fs::equivalent(".",data/"files",error)) return {nullptr,(data/"files"/path).string()};
    }
    return mapped;
}

struct FileView {
    const void* data;
    size_t size;
    std::shared_ptr<const std::string> settings;
};

bool view(const char* path,FileView& bytes,bool metadata_only=false) {
    std::string_view p(path);
    if(preferences.active() && p.ends_with("GlobalBasicSettings_13.xml")) {
        bytes.settings = preferences.view_native(settings_path(path).c_str());
        if(bytes.settings) {
            bytes.data = bytes.settings->data();
            bytes.size = bytes.settings->size();
            return true;
        }
    }
    auto base = metadata_only ? nullptr : &bytes.data;
    auto n = &bytes.size;
    // The runtime starts in files/. These exact names refer to one APK asset.
    if(p=="exe/cacert.pem" || p=="./exe/cacert.pem") {
        std::error_code error;
        if(!fs::equivalent(".",data/"files",error)) return false;
        return stain_asset_view("ssl/cacert.pem",base,n);
    }
    if((p.ends_with("/exe/cacert.pem") && p==(data/"files/exe/cacert.pem").native()) ||
       (p.ends_with("/exe/ssl/cacert.pem") && p==(data/"files/exe/ssl/cacert.pem").native()))
        return stain_asset_view("ssl/cacert.pem",base,n);
    if(!assets_root.empty() && p.starts_with(assets_root)) p.remove_prefix(assets_root.size());
    else if(p.starts_with("assets/")) p.remove_prefix(7);
    else if(p.starts_with("/android_asset/")) p.remove_prefix(15);
    else return false;
    if(stain_asset_view(p.data(),base,n)) return true;

    // The content directory and its siblings share an APK root. Normalize
    // only the virtual suffix, never the path passed to the host filesystem.
    if(!p.starts_with('/') && !p.starts_with("./") && p.find("//")==p.npos &&
       p.find("/./")==p.npos && p.find("/../")==p.npos) return false;
    const auto start=p.find_first_not_of('/');
    if(start==p.npos) return false;
    // A slow asset lookup may span the end of an attempt or a retry.
    const auto before=stain::join::enabled ? stain::join::state.load() : StainFrameState{};
    auto lookup=[&](const char* name) {
        if(!stain_asset_view(name,base,n)) return false;
        if(before.phase==StainFrameState::Phase::Joining)
            stain::join::note(stain::join::AssetNormalized,before.attempt);
        return true;
    };
    // Borrow the original suffix for a direct sibling of content/.
    // Any further navigation still goes through full normalization.
    constexpr auto sibling="content/../"sv;
    if(p.starts_with(sibling)) {
        auto tail=p.substr(sibling.size());
        if(!tail.empty() && !tail.starts_with('/') && !tail.starts_with('.') &&
           !tail.ends_with('/') && tail.find("/.")==tail.npos && tail.find("//")==tail.npos)
            return lookup(tail.data());
    }
    // Keep the suffix relative so an attempt to go above the root retains "..".
    const auto normalized=fs::path(p.substr(start)).lexically_normal();
    const auto& name=normalized.native();
    if(name.empty() || name.ends_with('/') || name=="." || name==".." || name.starts_with("../"))
        return false;
    return lookup(name.c_str());
}
int asset_fd(const void* base,size_t n,int flags=O_RDONLY) {
    int fd=memfd_create("stain-asset",MFD_CLOEXEC);
    if(fd<0) return -1;
    for(size_t pos=0;pos<n;) {
        auto count=write(fd,static_cast<const char*>(base)+pos,n-pos);
        if(count<0 && errno==EINTR) continue;
        if(count<=0) {
            int error=count<0 ? errno : EIO;
            close(fd);
            errno=error;
            return -1;
        }
        pos+=count;
    }
    // A memfd starts read-write. Reopen at offset zero with the requested access.
    char path[64];
    std::snprintf(path,sizeof(path),"/proc/self/fd/%d",fd);
    // O_NOFOLLOW applies to the original name. This link is internal.
    int reader=open(path,O_RDONLY|O_CLOEXEC|(flags&(O_PATH|O_NONBLOCK)));
    close(fd);
    return reader;
}
int guest_open(const char* path,int flags,...) {
    int mode=0;
    if ((flags&O_CREAT) || ((flags&O_TMPFILE)==O_TMPFILE)) {
        va_list ap;
        va_start(ap,flags);
        mode=va_arg(ap,int);
        va_end(ap);
    }
    FileView bytes;
    if(!(flags&(O_WRONLY|O_RDWR|O_CREAT|O_DIRECTORY)) && view(path,bytes))
        return asset_fd(bytes.data,bytes.size,flags);
    return open(path_of(path).c_str(),flags,mode);
}
int open2(const char* path,int flags){
    if((flags&O_CREAT) || (flags&O_TMPFILE)==O_TMPFILE){errno=EINVAL;return -1;}
    return guest_open(path,flags);
}
FILE* guest_fopen(const char* path,const char* mode) {
    FileView bytes;
    if(*mode=='r' && !strchr(mode,'+') && view(path,bytes)) {
        int fd=asset_fd(bytes.data,bytes.size);
        if(fd<0) return nullptr;
        auto f=fdopen(fd,mode);
        if(!f) close(fd);
        return f;
    }
    return fopen(path_of(path).c_str(),mode);
}
bool asset_stat(const char* p,struct stat* st) {
    FileView bytes;
    if(!view(p,bytes,true)) return false;
    *st={}; st->st_mode=S_IFREG|0444; st->st_size=bytes.size; st->st_nlink=1;
    return true;
}
int guest_stat(const char* p,struct stat* st){
    return asset_stat(p,st) ? 0 : stat(path_of(p).c_str(),st);
}
int guest_lstat(const char* p,struct stat* st){
    return asset_stat(p,st) ? 0 : lstat(path_of(p).c_str(),st);
}
int guest_mkdir(const char* p,mode_t m){return mkdir(path_of(p).c_str(),m);}
int guest_rename(const char* from,const char* to){
    return preferences.commit(settings_path(from).c_str(),settings_path(to).c_str());
}
int guest_access(const char* p,int mode){
    if(mode&~(R_OK|W_OK|X_OK)) { errno=EINVAL; return -1; }
    FileView bytes;
    if(!(mode&(W_OK|X_OK)) && view(p,bytes,true))return 0;
    return access(path_of(p).c_str(),mode);
}
ssize_t link_chk(const char* path,char* buf,size_t n,size_t cap){
    if(n>cap){errno=ERANGE;return -1;}
    return readlink(path_of(path).c_str(),buf,n);
}
// Keep Android log arguments private.
int log_write(int,const char*,const char*){return 1;}
int log_buf(int,int,const char*,const char*){return 1;}
int log_print(int,const char*,const char*,...){return 1;}
[[noreturn]] void log_assert(const char*,const char*,const char*,...){
    fputs("stain: native assertion failed\n",stderr); abort();
}
void abort_message(const char*) { fputs("stain: native abort requested\n",stderr); }

// MediaCodec and image capture are optional.
void* no_resource(){return nullptr;}
int unsupported(){return -1010;}
void no_op(){}
int no_value(){return 0;}
void* media(std::string_view n){
    static const char *keys[][2]={
        {"BIT_RATE","bitrate"},{"CHANNEL_COUNT","channel-count"},{"COLOR_FORMAT","color-format"},
        {"FRAME_RATE","frame-rate"},{"HEIGHT","height"},{"I_FRAME_INTERVAL","i-frame-interval"},
        {"MIME","mime"},{"SAMPLE_RATE","sample-rate"},{"STRIDE","stride"},{"WIDTH","width"}};
    if(n.starts_with("AMEDIAFORMAT_KEY_")){
        for(auto& kv:keys) if(n.substr(17)==kv[0]) return &kv[1];
    }
    if(n.starts_with("AMediaCodec_create") || n.starts_with("AMediaCodec_get") ||
       n=="AMediaFormat_new" || n=="AMediaFormat_toString")return (void*)no_resource;
    if(n.starts_with("AMediaFormat_get"))return (void*)no_value;
    if(n.starts_with("AMediaFormat_set") || n.starts_with("AHardwareBuffer_") ||
       n=="AImageReader_delete" || n=="AImage_delete")return (void*)no_op;
    if(n.starts_with("AImage") || n.starts_with("AMediaCodec_") || n=="AMediaFormat_delete")
        return (void*)unsupported;
    return nullptr;
}
}
void stain_configure(const char* files){
    auto directory=preference_name(files);
    data=directory.parent_path();
    preferences.configure(directory, stain::framerate::target());
    assets_root=(fs::path(getenv("STAIN_PACKAGE"))/"resources/").string();
}
void* stain_resolve(const char*,const char* name){
    std::string_view n(name);
#define FN(sym,impl) if(n==#sym)return reinterpret_cast<void*>(&impl)
    FN(__android_log_write,log_write); FN(__android_log_buf_write,log_buf);
    FN(__android_log_print,log_print); FN(__android_log_assert,log_assert);
    FN(android_set_abort_message,abort_message);
    FN(AConfiguration_new,Config::create); FN(AConfiguration_fromAssetManager,Config::refresh);
    FN(AConfiguration_delete,Config::destroy); FN(AConfiguration_getCountry,country);
    FN(AConfiguration_getLanguage,language); FN(AConfiguration_getNavHidden,hidden);
    FN(AConfiguration_getScreenHeightDp,Config::height); FN(AConfiguration_getScreenWidthDp,Config::width);
    FN(AConfiguration_getSdkVersion,config_sdk); FN(android_get_device_api_level,device_sdk);
    FN(AConfiguration_getScreenSize,Config::size_class); FN(AConfiguration_getDensity,Config::density);
    FN(open,guest_open); FN(__open_2,open2); FN(fopen,guest_fopen);
    // Android paths need the same translation on save as on open, even
    // when the in-game limit matches the launch target.
    FN(rename,guest_rename);
    FN(mkdir,guest_mkdir); FN(access,guest_access); FN(stat,guest_stat);
    FN(lstat,guest_lstat); FN(__readlink_chk,link_chk);
#undef FN
    if(auto p=stain_bionic(name))return p;
    if(auto p=stain_assets(name))return p;
    if(auto p=stain_looper(name))return p;
    if(auto p=stain_graphics(name))return p;
    if(auto p=stain_audio(name))return p;
    return media(n);
}
void stain_exports(){
    stain_audio_exports(stain_provide);
    // Guest dlsym only sees registered symbols and direct ELF imports.
    for (auto name : {"sysconf", "getpagesize", "getauxval"})
        stain_provide("libc.so", name, stain_bionic(name));
    for (auto name:{"vkGetInstanceProcAddr","vkGetDeviceProcAddr","vkCreateInstance",
            "vkEnumerateInstanceExtensionProperties","vkEnumerateInstanceLayerProperties",
            "vkEnumerateInstanceVersion"}) stain_provide("libvulkan.so",name,stain_graphics(name));
    stain_provide("libEGL.so","eglGetProcAddress",stain_graphics("eglGetProcAddress"));
    for(auto name:{"android_get_device_api_level","AConfiguration_getSdkVersion","AConfiguration_getDensity",
        "AChoreographer_getInstance","AChoreographer_postFrameCallback",
        "AChoreographer_postFrameCallback64","AChoreographer_postFrameCallbackDelayed",
        "AChoreographer_postFrameCallbackDelayed64","AChoreographer_registerRefreshRateCallback",
        "AChoreographer_unregisterRefreshRateCallback","ALooper_pollAll","ANativeWindow_setBuffersGeometry",
        "AAsset_getLength64","AAsset_read","AAsset_seek","AAsset_seek64","AAsset_getRemainingLength",
        "AAsset_openFileDescriptor64"})
        stain_provide("libandroid.so",name,stain_resolve("libandroid.so",name));
}
