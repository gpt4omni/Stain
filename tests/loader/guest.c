#include <dlfcn.h>
#include <math.h>
#include <string.h>

extern int AFixtureValue(void);
extern int AFixtureProvided(void);
extern int optional_symbol(void) __attribute__((weak));

static int initial;

__attribute__((constructor)) static void init(void) {
    initial = AFixtureValue() + AFixtureProvided();
}

int guest_result(void) {
    void* library = dlopen("libvulkan.so", RTLD_NOW);
    if (!library) return -1;
    int (*value)(void) = (int (*)(void))dlsym(library, "vkFixtureValue");
    if (!value || optional_symbol) return -2;
    int result = initial + value() + (int)strlen("abc") + (int)sqrt(4);
    return dlclose(library) == 0 ? result : -3;
}
