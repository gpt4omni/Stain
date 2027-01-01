#include <stdlib.h>

#ifdef FIXTURE_android
int AFixtureValue(void) { abort(); }
int AFixtureProvided(void) { abort(); }
#elif defined(FIXTURE_dl)
void* dlopen(const char* path, int flags) { abort(); }
void* dlsym(void* library, const char* name) { abort(); }
int dlclose(void* library) { abort(); }
int android_get_application_target_sdk_version(void) { abort(); }
void* android_dlopen_ext(const char* path, int flags, const void* ext) { abort(); }
#elif defined(FIXTURE_m)
double sqrt(double x) { abort(); }
#elif defined(FIXTURE_c)
size_t strlen(const char* s) { abort(); }
#endif
