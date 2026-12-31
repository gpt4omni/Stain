#include "display.h"

#include <EGL/egl.h>
#include <cassert>
#include <cstdlib>
#include <string_view>

void stain_present() {}

using Proc = void (*)();
static unsigned queries;
static bool damage;
static void marker() {}

// A vendor query must remain distinguishable from an exported core symbol.
extern "C" Proc __wrap_eglGetProcAddress(const char* symbol) {
    ++queries;
    std::string_view name(symbol);
    if (name == "eglMissingEXT" || (!damage && name.starts_with("eglSwapBuffersWithDamage")))
        return nullptr;
    return marker;
}

int main(int argc, char**) {
    const bool capped = argc > 1;
    assert(!setenv("STAIN_FPS_TARGET", capped ? "360" : "", 1));
    auto get = reinterpret_cast<decltype(&eglGetProcAddress)>(stain_graphics("eglGetProcAddress"));
    assert(get && get("eglGetProcAddress") == reinterpret_cast<Proc>(get));

    // Resolution alone must not trigger vendor discovery.
    assert(stain_graphics("eglInitialize") == reinterpret_cast<void*>(&eglInitialize));
    assert(stain_graphics("eglQueryAPI") == reinterpret_cast<void*>(&eglQueryAPI));
    assert(stain_graphics("eglCreateSync") == reinterpret_cast<void*>(&eglCreateSync));
    auto bind = stain_graphics("eglMakeCurrent");
    assert(bind && (bind != reinterpret_cast<void*>(&eglMakeCurrent)) == capped);
    for (auto name : {"eglGetDisplay", "eglGetPlatformDisplay", "eglGetPlatformDisplayEXT",
                      "eglCreateWindowSurface", "eglCreatePlatformWindowSurface",
                      "eglCreatePlatformWindowSurfaceEXT", "eglDestroySurface", "eglTerminate",
                      "eglQuerySurface", "eglSwapBuffers"}) {
        auto bridge = stain_graphics(name);
        assert(bridge && bridge == reinterpret_cast<void*>(get(name)));
    }
    assert(queries == 0);
    assert(get("eglInitialize") == marker);
    assert(get("eglMakeCurrent") == (capped ? reinterpret_cast<Proc>(bind) : marker));
    assert(queries == (capped ? 1u : 2u));

    assert(stain_graphics("eglCreateImageKHR") == reinterpret_cast<void*>(marker));
    assert(!stain_graphics("eglMissingEXT"));
    for (auto name : {"eglSwapBuffersWithDamageKHR", "eglSwapBuffersWithDamageEXT"}) {
        damage = false;
        assert(!stain_graphics(name) && !get(name));
        damage = true;
        auto bridge = stain_graphics(name);
        assert(bridge && bridge != reinterpret_cast<void*>(marker));
        assert(bridge == reinterpret_cast<void*>(get(name)));
    }
}
