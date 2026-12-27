#include "android_api.h"
#include "platform.h"
#include "assets.h"
#include "audio.h"
#include "bionic.h"
#include "configuration.h"
#include "display.h"
#include "join.h"
#include "loader.h"
#include "looper.h"
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
namespace {
namespace fs = std::filesystem;
using namespace std::literals;
fs::path data;
std::string assets_root;
using Config = stain::android::Configuration;
void language(Config*,char* buf){memcpy(buf,"en",2);}
void country(Config*,char* buf){memcpy(buf,"US",2);}
int hidden(Config*){return 1;}
int device_sdk(){return stain::android::sdk;}
int config_sdk(Config*){return device_sdk();}

// Android application data is separate from the user’s other clients.
fs::path path_of(const char* name){
    std::string_view path(name);
    for (auto prefix : {"/data/user/0/com.roblox.client/"sv, "/data/data/com.roblox.client/"sv})
        if(path.starts_with(prefix)) return data/path.substr(prefix.size());
    if(path.starts_with("/sdcard/")) return data/"external"/path.substr(8);
    if(path=="/system/etc/security/cacerts") return "/etc/ssl/certs";
    return name;
}
bool view(const char* path,const void** base,size_t* n) {
    std::string_view p(path);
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
    // Keep the suffix relative so an attempt to go above the root retains "..".
    const auto normalized=fs::path(p.substr(start)).lexically_normal();
    const auto& name=normalized.native();
    if(name.empty() || name.ends_with('/') || name=="." || name==".." || name.starts_with("../"))
        return false;
    if(!stain_asset_view(name.c_str(),base,n)) return false;
    if(before.phase==StainFrameState::Phase::Joining)
        stain::join::note(stain::join::AssetNormalized,before.attempt);
    return true;
}
int asset_fd(const void* base,size_t n) {
    int fd=memfd_create("stain-asset",MFD_CLOEXEC);
    if(fd<0) return -1;
    if(write(fd,base,n)!=ssize_t(n)) { close(fd); return -1; }
    // A memfd starts read-write. Reopen at offset zero with the requested access.
    char path[64];
    std::snprintf(path,sizeof(path),"/proc/self/fd/%d",fd);
    int reader=open(path,O_RDONLY|O_CLOEXEC);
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
    const void* base; size_t n;
    if(!(flags&(O_WRONLY|O_RDWR|O_CREAT|O_DIRECTORY)) && view(path,&base,&n)) return asset_fd(base,n);
    return open(path_of(path).c_str(),flags,mode);
}
int open2(const char* path,int flags){
    if((flags&O_CREAT) || (flags&O_TMPFILE)==O_TMPFILE){errno=EINVAL;return -1;}
    return guest_open(path,flags);
}
FILE* guest_fopen(const char* path,const char* mode) {
    const void* base; size_t n;
    if(*mode=='r' && !strchr(mode,'+') && view(path,&base,&n)) {
        int fd=asset_fd(base,n);
        if(fd<0) return nullptr;
        auto f=fdopen(fd,mode);
        if(!f) close(fd);
        return f;
    }
    return fopen(path_of(path).c_str(),mode);
}
bool asset_stat(const char* p,struct stat* st) {
    const void* base; size_t n;
    if(!view(p,&base,&n)) return false;
    *st={}; st->st_mode=S_IFREG|0444; st->st_size=n; st->st_nlink=1;
    return true;
}
int guest_stat(const char* p,struct stat* st){
    return asset_stat(p,st) ? 0 : stat(path_of(p).c_str(),st);
}
int guest_lstat(const char* p,struct stat* st){
    return asset_stat(p,st) ? 0 : lstat(path_of(p).c_str(),st);
}
int guest_mkdir(const char* p,mode_t m){return mkdir(path_of(p).c_str(),m);}
int guest_access(const char* p,int mode){
    const void* base; size_t n;
    if(!(mode&(W_OK|X_OK)) && view(p,&base,&n))return 0;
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
    data=fs::path(files).parent_path();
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
