#include "activity.h"
#include "assets.h"
#include "display.h"
#include "java.h"
#include "jni_vm.h"
#include "loader.h"
#include "looper.h"
#include "platform.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <sys/stat.h>
namespace fs=std::filesystem;
using namespace std::literals;
using Clock=std::chrono::steady_clock;
namespace {
int run(int argc,char** argv){
    auto launch=Clock::now();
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
    for(auto dir:{"files","cache","code_cache","external/files","external/obb"})
        fs::create_directories(profile/dir);
    fs::current_path(files);
    setenv("STAIN_PACKAGE",package.c_str(),1);
    setenv("STAIN_VERSION_CODE",package.filename().c_str(),1);
    std::ifstream metadata(package/"version.txt");
    if(std::string version;std::getline(metadata,version))setenv("STAIN_VERSION_NAME",version.c_str(),1);
    stain_record(getenv("STAIN_METER"), !smoke);
    if(!stain_assets_init(apk.c_str()))return 1;
    int w=1280,h=720;
    auto window=stain_display(&w,&h);
    if(!window){fputs("stain: window creation failed\n",stderr);return 1;}
    auto refresh = stain_display_refresh_rate();
    stain_looper_set_refresh_rate(refresh);
    stain_configure(files.c_str());
    stain_env();
    stain_java_config(apk.c_str(),files.c_str(),package.c_str(),w,h);
    stain_exports();
    if(smoke)fprintf(stderr,"stain: window %dx%d, loading client\n",w,h);
    auto handle=stain_load((package/"libroblox.so").c_str(),stain_resolve);
    if(!handle)return 3;
    using Load=jint(*)(JavaVM*,void*);
    auto onload=reinterpret_cast<Load>(stain_symbol(handle,"JNI_OnLoad"));
    if(smoke)fputs("stain: library loaded\n",stderr);
    if(!onload || onload(stain_vm(),nullptr)<JNI_VERSION_1_1){
        fputs("stain: JNI initialization failed\n",stderr);return 4;}
    if(smoke)fputs("stain: JNI initialized\n",stderr);
    if(stain_activity_start(handle,apk.c_str(),files.c_str(),package.c_str(),w,h,window))return 5;
    if(smoke)fputs("stain: activity started\n",stderr);
    auto start=Clock::now();
    bool announced=false;
    bool tick=true;
    while(stain_pump()){
        if(auto hz = stain_display_refresh_rate(); hz != refresh) {
            refresh = hz;
            stain_looper_set_refresh_rate(hz);
        }
        if(tick) stain_activity_tick();
        else ALooper_pollOnce(0,nullptr,nullptr,nullptr);
        if(smoke && stain_app_ready() && !announced) {
            fprintf(stderr,"stain: app ready after %.3f s\n",std::chrono::duration<double>(Clock::now()-launch).count());
            announced=true;
        }
        if(tick) stain_checkpoint(false);
        if(smoke && Clock::now()-start>15s)break;
        tick=stain_display_wait(stain_looper_fd());
    }
    stain_checkpoint(true);
    const auto frames = stain_frames();
    const bool ready = stain_app_ready();
    if(smoke)fprintf(stderr,"stain: app ready: %s, %llu successful presentations\n",
                     ready ? "yes" : "no", frames);
    stain_activity_stop();
    stain_display_close();
    return smoke && (!ready || !frames) ? 6 : 0;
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
