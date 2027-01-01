#include "loader.h"

#include <cstdio>
#include <cstring>

static int initial() { return 29; }
static int provided() { return 1; }
static int dynamic() { return 7; }

static bool resolved_provided;
static void* resolve(const char* lib, const char* name) {
    if (!std::strcmp(lib, "libandroid.so") && !std::strcmp(name, "AFixtureValue"))
        return reinterpret_cast<void*>(initial);
    if (!std::strcmp(name, "AFixtureProvided")) resolved_provided = true;
    return nullptr;
}

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    // Direct imports must keep pre-registered symbols across a failed load.
    stain_provide("libandroid.so", "AFixtureProvided", reinterpret_cast<void*>(provided));
    stain_provide("libvulkan.so", "vkFixtureValue", reinterpret_cast<void*>(dynamic));
    if (stain_load("relative.so", resolve) || stain_load(argv[1], nullptr)) return 2;
    void* guest = stain_load(argv[1], resolve);
    if (!guest || resolved_provided || stain_symbol(guest, "missing")) return 3;
    auto check = reinterpret_cast<int (*)()>(stain_symbol(guest, "guest_result"));
    if (!check) return 4;
    int result = check();
    if (result != 42) {
        std::fprintf(stderr, "expected 42, got %d\n", result);
        return 5;
    }
    if (stain_load(argv[1], resolve)) return 6;
    return 0;
}
