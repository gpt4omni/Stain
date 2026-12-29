// Synthetic rendering benchmark for an isolated Wayland session.
#include "display.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <SDL3/SDL.h>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>

namespace {
constexpr int warmup = 15, cycle = 61;
int presented;

void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "stain-gpu: %s\n", what);
    std::exit(1);
}

struct Options { int draws = 0, seconds = 0; };

Options options(int argc, char** argv) {
    constexpr auto usage = "usage: stain-gpu [--draws 1..16] [--seconds 1..30]";
    Options result;
    for (int i = 1; i < argc; i += 2) {
        std::string_view key(argv[i]);
        check(i + 1 < argc && (key == "--draws" || key == "--seconds"), usage);
        int& number = key == "--draws" ? result.draws : result.seconds;
        check(!number, usage);
        std::string_view value(argv[i+1]);
        auto end = value.data() + value.size();
        auto parsed = std::from_chars(value.data(), end, number);
        check(parsed.ec == std::errc{} && parsed.ptr == end &&
              number >= 1 && number <= (key == "--draws" ? 16 : 30), usage);
    }
    if (!result.draws) result.draws = 1;
    return result;
}

GLuint compile(GLenum stage, const char* source) {
    GLuint shader = glCreateShader(stage);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048]{};
        glGetShaderInfoLog(shader, sizeof log, nullptr, log);
        check(false, log);
    }
    return shader;
}

// Ray march a field of spheres over a plane. Animate the light by frame index
// so faster renderers sample exactly the same scene as slower ones.
constexpr char vertex[] = R"(
    attribute vec2 position;
    void main() { gl_Position = vec4(position, 0.0, 1.0); }
)";
constexpr char fragment[] = R"(
    precision highp float;
    uniform vec2 resolution;
    uniform float phase;
    vec3 local(vec3 p) {
        return vec3(mod(p.x+1.0,2.0)-1.0, p.y-0.66, mod(p.z+1.0,2.0)-1.0);
    }
    float scene(vec3 p) { return min(p.y, length(local(p)) - 0.66); }
    void main() {
        vec2 uv = (2.0*gl_FragCoord.xy - resolution) / resolution.y;
        vec3 ray = normalize(vec3(uv.x, uv.y - 0.55, -1.8 - 0.3*uv.y));
        vec3 eye = vec3(0.0,2.2,3.8);
        float t = 0.0;
        for (int i = 0; i < 80; ++i) {
            float d = scene(eye + ray*t);
            t += d;
            if (d < 0.001 || t > 35.0) break;
        }
        vec3 p = eye + ray*t;
        vec3 n = p.y > 0.002 ? normalize(local(p)) : vec3(0.0,1.0,0.0);
        vec3 color = p.y > 0.002 ? vec3(0.14,0.72,0.58) : vec3(0.62,0.66,0.72);
        vec3 light = normalize(vec3(cos(phase),1.0,sin(phase)));
        float visibility = 1.0;
        float s = 0.02;
        for (int i = 0; i < 24; ++i) {
            float d = scene(p + light*s);
            visibility = min(visibility, 12.0*d/s);
            s += max(d, 0.001);
            if (visibility < 0.01 || s > 6.0) break;
        }
        float spec = pow(max(0.0,dot(reflect(ray,n),light)),32.0);
        float sun = max(0.0,dot(n,light));
        vec3 lit = 0.2*color + max(visibility,0.0)*(sun*color + spec);
        gl_FragColor = vec4(mix(lit, vec3(0.48,0.69,0.86), smoothstep(5.0,35.0,t)), 1.0);
    }
)";

// Untimed frame. Mark the corners and read each outermost pixel back.
void corners(int w, int h) {
    unsigned char center[4]{};
    glReadPixels(w/2, h/2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, center);
    check(center[1] > center[0] + 32, "missing central sphere");
    // The sky is constant across light samples. Allow for 8-bit blend rounding.
    unsigned char sky[4]{};
    glReadPixels(w/2, h-1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, sky);
    check(std::abs(sky[0]-122) <= 12 && std::abs(sky[1]-176) <= 12 &&
          std::abs(sky[2]-219) <= 12, "incorrect sky accumulation");
    glEnable(GL_SCISSOR_TEST);
    for (int i = 0; i < 4; ++i) {
        int x = i & 1, y = i >> 1;
        glScissor(x * (w - 16), y * (h - 16), 16, 16);
        glClearColor(x, y, 1 - x, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        unsigned char pixel[4]{};
        glReadPixels(x * (w - 1), y * (h - 1), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        check(pixel[0] == 255*x && pixel[1] == 255*y && pixel[2] == 255*(1-x),
              "corner readback mismatch");
    }
    glDisable(GL_SCISSOR_TEST);
}
} // namespace

void stain_present() { ++presented; }

int main(int argc, char** argv) {
    const auto [draws, seconds] = options(argc, argv);
    int w = 1920, h = 1080;
    auto window = stain_display(&w, &h);
    check(window && w >= 32 && h >= 32, "display initialization failed");
    auto display = reinterpret_cast<EGLDisplay(*)(void*)>(stain_graphics("eglGetDisplay"));
    auto surface = reinterpret_cast<EGLSurface(*)(EGLDisplay, EGLConfig, void*, const EGLint*)>(
        stain_graphics("eglCreateWindowSurface"));
    auto swap = reinterpret_cast<PFNEGLSWAPBUFFERSPROC>(stain_graphics("eglSwapBuffers"));
    auto bind = reinterpret_cast<PFNEGLMAKECURRENTPROC>(stain_graphics("eglMakeCurrent"));
    auto query = reinterpret_cast<PFNEGLQUERYSURFACEPROC>(stain_graphics("eglQuerySurface"));
    auto destroy = reinterpret_cast<PFNEGLDESTROYSURFACEPROC>(stain_graphics("eglDestroySurface"));
    check(display && surface && swap && bind && query && destroy, "missing EGL entry point");
    auto d = display(nullptr);
    check(eglInitialize(d, nullptr, nullptr), "EGL initialization failed");
    EGLConfig config;
    EGLint count;
    const EGLint attrs[]{EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
    check(eglChooseConfig(d, attrs, &config, 1, &count) && count, "no window config");
    auto target = surface(d, config, window, nullptr);
    const EGLint version[]{EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    auto context = eglCreateContext(d, config, EGL_NO_CONTEXT, version);
    check(target && context && bind(d, target, target, context), "EGL context failed");
    EGLint width = 0, height = 0;
    // Verify both the guest's view and the driver's actual drawable.
    auto check_size = [&] {
        for (auto size : {query, &eglQuerySurface})
            check(size(d, target, EGL_WIDTH, &width) && size(d, target, EGL_HEIGHT, &height)
                  && width == w && height == h, "window and EGL dimensions differ");
    };
    check_size();
    auto program = glCreateProgram();
    for (auto shader : {compile(GL_VERTEX_SHADER, vertex), compile(GL_FRAGMENT_SHADER, fragment)}) {
        glAttachShader(program, shader);
        glDeleteShader(shader);
    }
    glBindAttribLocation(program, 0, "position");
    glLinkProgram(program);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    check(ok, "shader link failed");
    glUseProgram(program);
    constexpr float triangle[]{-1,-1, 3,-1, -1,3};
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, triangle);
    glEnableVertexAttribArray(0);
    auto resolution = glGetUniformLocation(program, "resolution");
    auto phase = glGetUniformLocation(program, "phase");
    // Accumulate distinct light samples so each draw contributes to the image.
    if (draws > 1) {
        glEnable(GL_BLEND);
        glBlendColor(0, 0, 0, 1.f / draws);
        glBlendFunc(GL_CONSTANT_ALPHA, GL_ONE);
    }
    // Sustained mode runs the entire short benchmark as extra warm-up.
    const int begin = seconds ? cycle : 0;
    std::vector<double> ms;
    ms.reserve(seconds ? seconds * 1000 : cycle);
    Uint64 first = 0, last = 0;
    bool verify = false;
    for (int frame = -warmup; ; ++frame) {
        if (frame == begin) first = SDL_GetTicksNS();
        int i = verify ? cycle : frame % cycle;
        check(stain_pump(), "display closed");
        stain_display_pixels(&width, &height);
        // Tiling compositors can assign a final size after the first swap.
        // Accept that configure during warm-up only. Keep timed draws fixed.
        if (frame == -warmup || width != w || height != h) {
            check(frame < 0 && width >= 32 && height >= 32, "window resized during benchmark");
            w = width;
            h = height;
            glViewport(0, 0, w, h);
            glUniform2f(resolution, w, h);
        }
        // Acquire and clear before the clock starts. Exclude readback,
        // presentation and vsync. Include CPU submission and GPU completion.
        glClear(GL_COLOR_BUFFER_BIT);
        glFinish();
        auto start = SDL_GetTicksNS();
        for (int j = 0; j < draws; ++j) {
            glUniform1f(phase, 0.025f * i + 0.01f * (j - 0.5f * (draws - 1)));
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        glFinish();
        auto elapsed = SDL_GetTicksNS() - start;
        if (verify) corners(w, h);
        check(glGetError() == GL_NO_ERROR && swap(d, target), "draw or swap failed");
        if (verify) break;
        if (frame >= begin) {
            last = SDL_GetTicksNS();
            ms.push_back(elapsed / 1e6);
            verify = seconds ? last - first >= SDL_SECONDS_TO_NS(seconds) : ms.size() == cycle;
        }
    }
    check_size();
    const int samples = static_cast<int>(ms.size());
    check(presented == samples + warmup + begin + 1, "missed presentation callback");
    check(last > first, "invalid timing interval");
    std::sort(ms.begin(), ms.end());
    int output_w, output_h;
    stain_display_output_pixels(&output_w, &output_h);
    int written = std::printf(
        "renderer=\"%s\" output=%dx%d extent=%dx%d presents=%d corners=ok samples=%d "
        "draw_finish_ms_p50=%.4f p95=%.4f draws=%d swaps_per_second=%.2f\n",
        glGetString(GL_RENDERER), output_w, output_h, w, h, presented, samples,
        ms[(samples-1)/2], ms[(samples*95 + 99)/100 - 1], draws, samples * 1e9 / (last - first));
    check(written > 0 && std::fflush(stdout) == 0, "result write failed");
    glDeleteProgram(program);
    eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(d, context);
    check(destroy(d, target), "surface teardown failed");
    eglTerminate(d);
    stain_display_close();
}
