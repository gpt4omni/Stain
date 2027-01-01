#include <dlfcn.h>
#include <math.h>
#include <string.h>

extern int AFixtureValue(void);
extern int android_get_application_target_sdk_version(void);
extern void* android_dlopen_ext(const char*, int, const void*);
extern int AFixtureProvided(void);
extern int optional_symbol(void) __attribute__((weak));

static int initial;

__attribute__((constructor)) static void init(void) {
    initial = AFixtureValue() + AFixtureProvided();
}

int guest_result(void) {
    void* dl = dlopen("libdl.so", RTLD_NOW);
    if (!dl || android_get_application_target_sdk_version() <= 0 || dlclose(dl)) return -4;
    void* library = android_dlopen_ext("libvulkan.so", RTLD_NOW, NULL);
    if (!library) return -1;
    int (*value)(void) = (int (*)(void))dlsym(library, "vkFixtureValue");
    if (!value || optional_symbol) return -2;
    int result = initial + value() + (int)strlen("abc") + (int)sqrt(4);
    return dlclose(library) == 0 ? result : -3;
}
