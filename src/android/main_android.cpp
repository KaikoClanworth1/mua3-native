// MUA3 Native on Android: the game's entry, called by SDL's activity (android/java/.../GameActivity.java).
// So far (docs/android_plan.md, steps 1-3): the window with its Vulkan swapchain, and the game running beside it
// with a renderer that draws nothing.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <chrono>
#include <string>
#include <thread>

#include <sys/system_properties.h>
#include <unistd.h>

#include "android/vk_display.h"
#include "common/common.h"
#include "common/crash.h"
#include "core/config.h"
#include "core/kernel/kernel.h"
#include "core/system.h"
#include "gpu/gpu.h"
#include "gpu/nvn_encoder.h"
#include "gpu/renderer.h"
#include "loader/verify.h"

namespace {

std::string Prop(const char* name) {
    char v[PROP_VALUE_MAX]{};
    __system_property_get(name, v);
    return v;
}

void LogDevice() {
    LOG_INFO("Main", "MUA3 Native {} on {} {} (Android {}, SDK {}), chip {} {}", common::Version(), Prop("ro.product.manufacturer"),
             Prop("ro.product.model"), Prop("ro.build.version.release"), Prop("ro.build.version.sdk"),
             Prop("ro.soc.manufacturer"), Prop("ro.soc.model"));
    LOG_INFO("Main", "memory pages {} KB, {} CPUs, {} MB of RAM", sysconf(_SC_PAGESIZE) >> 10, sysconf(_SC_NPROCESSORS_ONLN),
             (u64(sysconf(_SC_PHYS_PAGES)) * u64(sysconf(_SC_PAGESIZE))) >> 20);
}

// Until the Vulkan renderer exists: takes the game's draws and shows nothing, so the game runs its frames.
class NullRenderer final : public gpu::Renderer {
public:
    void ClearColor(u32, const float[4]) override {}
    void ClearDepthStencil(bool, bool, float, u8) override {}
    void Draw() override { draws_++; }
    void Present(const gpu::PresentInfo&) override {
        const u64 n = ++frames_;
        const auto now = std::chrono::steady_clock::now();
        if (now - last_ >= std::chrono::seconds(5)) {
            const double s = std::chrono::duration<double>(now - last_).count();
            LOG_INFO("Null", "{} frames presented ({:.1f} a second), {:.0f} draws a frame", n, double(n - last_frames_) / s,
                     n > last_frames_ ? double(draws_ - last_draws_) / double(n - last_frames_) : 0.0);
            last_ = now, last_frames_ = n, last_draws_ = draws_;
        }
    }

private:
    u64 frames_ = 0, draws_ = 0, last_frames_ = 0, last_draws_ = 0;
    std::chrono::steady_clock::time_point last_ = std::chrono::steady_clock::now();
};

// Starts the game on the files in the current folder. False: it could not start (the log says why).
bool StartGame() {
    core::Config cfg;
    cfg.Load("mua3.ini");
    if (!std::getenv("MUA3_SKIP_DATA_CHECK")) {
        const loader::DataCheck chk = loader::CheckGameData(cfg.game_dir, true);
        if (!chk.Ok()) {
            for (auto& l : chk.lines)
                LOG_ERROR("Main", "game data check failed: {}", l);
            LOG_ERROR("Main", "{}", chk.Message());
            return false;
        }
        LOG_INFO("Main", "game data check: {} checks passed", chk.checks);
    }
    static core::System sys(cfg); // (lives as long as the process)
    std::string error;
    if (!sys.Load(error)) {
        LOG_ERROR("Main", "Load failed: {}", error);
        return false;
    }
    static NullRenderer renderer;
    gpu::G().SetRenderer(&renderer);
    gpu::InstallNvnEncoder(gpu::G());
    sys.Start();
    return true;
}

} // namespace

int main(int, char**) {
    const char* folder = std::getenv("MUA3_FOLDER");
    if (!folder || chdir(folder) != 0)
        return 1;
    common::RotateLog("mua3", 10);
    common::SetLogFile("mua3.log");
    LogDevice();

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        LOG_ERROR("Main", "SDL_Init failed: {}", SDL_GetError());
        return 1;
    }
    SDL_Window* window = SDL_CreateWindow("MUA3 Native", 1280, 720, SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_RESIZABLE);
    if (!window) {
        LOG_ERROR("Main", "no window: {}", SDL_GetError());
        return 1;
    }
    android::VkDisplay display;
    std::string error;
    if (!display.Init(window, error)) {
        LOG_ERROR("Main", "Vulkan: {}", error);
        return 1;
    }
    const bool running = StartGame();

    bool quit = false, foreground = true;
    u64 frame = 0;
    auto next_dump = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (!quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_EVENT_QUIT:
            case SDL_EVENT_TERMINATING:
                quit = true;
                break;
            case SDL_EVENT_WILL_ENTER_BACKGROUND: // the surface goes away with the screen (home, lock, folding)
                foreground = false;
                display.DropSurface();
                LOG_INFO("Main", "to the background");
                break;
            case SDL_EVENT_DID_ENTER_FOREGROUND:
                foreground = true;
                LOG_INFO("Main", "to the foreground");
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                LOG_INFO("Main", "window is now {}x{} pixels", e.window.data1, e.window.data2);
                break;
            default:
                break;
            }
        }
        // (a placeholder picture until the renderer draws: dark blue when the game started, dark red when not)
        const float pulse = 0.10f + 0.05f * float((frame++ / 30) % 2);
        const float color[4] = {running ? 0.02f : pulse * 2, 0.03f, running ? pulse : 0.03f, 1.0f};
        if (!foreground || !display.PresentClear(color))
            SDL_Delay(50);
        if (running && std::chrono::steady_clock::now() >= next_dump && std::getenv("MUA3_WATCH")) {
            next_dump += std::chrono::seconds(15);
            core::Sys().Kern().DumpAllThreads();
        }
    }
    LOG_INFO("Main", "closing");
    _exit(0); // (game threads are still running: no orderly teardown yet)
}
