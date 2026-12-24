#include "configuration.h"

#include <SDL3/SDL.h>
#include <cassert>
#include <cstdlib>

using Config = stain::android::Configuration;

void stain_present() {}

int main() {
    setenv("SDL_VIDEO_DRIVER", "dummy", 1);
    int w = 640, h = 360;
    assert(stain_display(&w, &h) && stain_pump());
    int count;
    auto windows = SDL_GetWindows(&count);
    assert(windows && count == 1);

    static Config* current = Config::create();
    assert(Config::width(current) == w && Config::height(current) == h);
    assert(Config::size_class(current) == 2);
    stain_on_event([](const SDL_Event& e) {
        if (e.type != SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) return;
        // A native configuration refresh can run inside the resize callback.
        Config::refresh(current, nullptr);
        assert(Config::width(current) == e.window.data1);
        assert(Config::height(current) == e.window.data2);
    });

    auto resize = [&](int width, int height, int size_class) {
        auto* old = Config::create();
        int previous_width = Config::width(old);
        int previous_height = Config::height(old);
        assert(SDL_SetWindowSize(windows[0], width, height) && stain_pump());
        assert(Config::width(current) == width && Config::height(current) == height);
        assert(Config::size_class(current) == size_class);
        assert(Config::width(old) == previous_width && Config::height(old) == previous_height);
        Config::destroy(old);
        auto* fresh = Config::create();
        assert(Config::width(fresh) == width && Config::height(fresh) == height);
        Config::destroy(fresh);
    };
    resize(960, 720, 4);
    resize(480, 640, 3);
    resize(320, 469, 1);
    resize(470, 320, 2);
    stain_on_event(nullptr);
    Config::destroy(current);
    SDL_free(windows);
    stain_display_close();
}
