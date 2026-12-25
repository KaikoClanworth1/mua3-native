// MUA3 Native on Android: the game's entry, called by SDL's activity (android/java/.../GameActivity.java).
// So far (docs/android_plan.md, steps 1-3): the window with its Vulkan swapchain, and the game running beside it
// with the Vulkan renderer (gpu/vulkan).
#include <atomic>
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <chrono>
#include <string>
#include <thread>

#include <dlfcn.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include "android/commands.h"
#include "android/device_status.h"
#include "android/perf_hint.h"
#include "android/touch.h"
#include "android/vk_display.h"
#include "android/vsync_pacer.h"
#include "app/debug_chapter.h"
#include "app/debug_hero.h"
#include "common/common.h"
#include "common/crash.h"
#include "core/config.h"
#include "core/hle/audio_output.h"
#include "core/kernel/kernel.h"
#include "core/system.h"
#include "gpu/gpu.h"
#include "gpu/nvn_encoder.h"
#include "gpu/vulkan/renderer_vk.h"
#include "loader/verify.h"
#include "platform/platform.h"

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
    // How the runs before this one ended, as Android recorded it (GameActivity): a crash, the system closing the
    // app for memory, the player. A log that just stops is explained by the next one.
    if (const char* exits = std::getenv("MUA3_LAST_EXIT"))
        LOG_INFO("Main", "how earlier runs ended, newest first: {}", exits);
}

// The launcher's part of a failed start. start_problem.txt: the game could not start, a headline and then what the
// player can do; the launcher shows it once. starting.txt: there from the start until the game has run for a minute,
// so a start that ends without a word (a crash, the system closing the app for memory) is noticed too.
const char* const kStartProblem = "start_problem.txt";
const char* const kStarting = "starting.txt";

int StartProblem(const std::string& headline, const std::string& advice) {
    LOG_ERROR("Main", "the game could not start: {} {}", headline, advice);
    if (FILE* f = std::fopen(kStartProblem, "w")) {
        std::fprintf(f, "%s\n%s\n", headline.c_str(), advice.c_str());
        std::fclose(f);
    }
    std::remove(kStarting);
    return 1;
}

// The mark of a start on a custom graphics driver (Drivers.java): there until the game has run for a minute. When
// the next start finds it, that driver failed and the launcher goes back to the phone's own.
const char* const kDriverStarting = "driver_starting.txt";

// The system's Vulkan library opened on the custom driver the player chose (MUA3_DRIVER_DIR + MUA3_DRIVER_LIB, set
// by GameActivity), as vkGetInstanceProcAddr; null when none is chosen or it could not be loaded (the log says why;
// the phone's own driver is used then). Test builds: MUA3_DRIVER_SYSTEM=1 takes the phone's own driver through the
// same loader.
void* CustomVulkan() {
    const char* dir = std::getenv("MUA3_DRIVER_DIR");
    const char* lib = std::getenv("MUA3_DRIVER_LIB");
    const char* name = std::getenv("MUA3_DRIVER_NAME");
    const bool system = std::getenv("MUA3_DRIVER_SYSTEM") != nullptr;
    if (!(dir && lib) && !system)
        return nullptr;
    const std::string what = dir && lib ? fmt::format("graphics driver \"{}\" ({})", name ? name : "", lib) : std::string("the phone's own driver through the loader");
#ifdef MUA3_DRIVER_LOADER
    const char* hooks = std::getenv("MUA3_NATIVE_LIB_DIR");
    if (!hooks) {
        LOG_WARN("Main", "{}: the app's library folder is not known; the phone's own driver is used", what);
        return nullptr;
    }
    if (FILE* f = std::fopen(kDriverStarting, "w")) // (a crash from here on is this driver's: see above)
        std::fclose(f);
    void* loader = dlopen("libmua3_driver.so", RTLD_NOW);
    if (!loader) {
        LOG_WARN("Main", "{}: the driver loader did not load ({}); the phone's own driver is used", what, dlerror());
        std::remove(kDriverStarting);
        return nullptr;
    }
    auto ready = reinterpret_cast<int (*)()>(dlsym(loader, "mua3_driver_loader_ready"));
    auto open = reinterpret_cast<void* (*)(const char*, const char*, const char*)>(dlsym(loader, "mua3_open_vulkan"));
    if (!ready || !open || !ready()) {
        LOG_WARN("Main", "{}: custom drivers cannot be loaded on this Android version; the phone's own driver is used", what);
        std::remove(kDriverStarting);
        return nullptr;
    }
    void* vulkan = dir && lib ? open(hooks, dir, lib) : open(hooks, nullptr, nullptr);
    void* entry = vulkan ? dlsym(vulkan, "vkGetInstanceProcAddr") : nullptr;
    if (!entry) {
        LOG_WARN("Main", "{}: it could not be loaded; the phone's own driver is used", what);
        std::remove(kDriverStarting);
        return nullptr;
    }
    // (the first call through it: the Vulkan library answers with its version)
    using GetProc = void (*(*)(void*, const char*))();
    unsigned version = 0;
    if (auto fn = reinterpret_cast<int (*)(unsigned*)>(reinterpret_cast<GetProc>(entry)(nullptr, "vkEnumerateInstanceVersion")))
        fn(&version);
    LOG_INFO("Main", "{}: loaded (Vulkan library {}.{}.{})", what, version >> 22, (version >> 12) & 0x3ff, version & 0xfff);
    return entry;
#else
    LOG_WARN("Main", "{} was chosen, but this build cannot load custom drivers: the phone's own driver is used", what);
    return nullptr;
#endif
}

// A Vulkan start error in the player's words. (The renderer's text names the driver's version in brackets.)
int VulkanProblem(const std::string& error) {
    const bool old = error.find("needs 1.3") != std::string::npos;
    if (!old)
        return StartProblem("The graphics could not start on this phone.",
                            "The graphics driver reported: " + error + ". Restarting the phone can help. If it stays, send us the log (mua3.log).");
    std::string has;
    if (const size_t a = error.find('('), b = error.find(';'); a != std::string::npos && b != std::string::npos && b > a)
        has = " (" + error.substr(a + 1, b - a - 1) + ")";
    return StartProblem("This phone's graphics driver does not support what the game needs yet.",
                        "The game needs Vulkan 1.3" + has + ". We are working on support for older drivers. Nothing is wrong "
                        "with your game files, and a system update for the phone may bring a newer driver.");
}

// Starts the game on the files in the current folder. False: it could not start (the log says why).
android::Touch g_touch;

bool StartGame(android::VkDisplay& display, const core::Config& cfg) {
    if (!std::getenv("MUA3_SKIP_DATA_CHECK")) {
        const loader::DataCheck chk = loader::CheckGameData(cfg.game_dir, true);
        if (!chk.Ok()) {
            for (auto& l : chk.lines)
                LOG_ERROR("Main", "game data check failed: {}", l);
            StartProblem("The game files on this phone did not pass the check.",
                         chk.Message() + " In the launcher, CHECK THE GAME FILES shows the details; INSTALL AGAIN puts them right.");
            return false;
        }
        LOG_INFO("Main", "game data check: {} checks passed", chk.checks);
    }
    static core::System sys(cfg); // (lives as long as the process)
    std::string error;
    if (!sys.Load(error)) {
        StartProblem("The game's code could not be loaded.", error + ". Installing the game again from your dump usually puts this right.");
        return false;
    }
    static gpu::VulkanRenderer renderer(display);
    // The on-screen controls: drawn by the renderer over each frame, labelled with the launcher's font (an asset).
    if (size_t size = 0; void* ttf = SDL_LoadFile("fonts/Exo2-ExtraBoldItalic.ttf", &size)) {
        if (g_touch.LoadFont(static_cast<const u8*>(ttf), size))
            renderer.SetOverlayAtlas(g_touch.AtlasPixels(), g_touch.AtlasWidth(), g_touch.AtlasHeight());
        SDL_free(ttf);
    } else {
        LOG_WARN("Main", "the controls' font is missing ({}): no labels", SDL_GetError());
    }
    renderer.overlay_source = [](std::vector<gpu::VulkanRenderer::OverlayItem>& out, u32 w, u32 h) {
        // While the driver compiles the big compute kernels the game stutters (tens of seconds on a phone, once per
        // driver): a notice says so.
        static const bool always = std::getenv("MUA3_NOTICE_TEST") != nullptr; // (tests: the notice all the time)
        g_touch.SetNotice(always || renderer.HeavyBuildsPending() > 0);
        g_touch.Draw(out, w, h);
    };
    if (std::getenv("MUA3_COMMANDS")) // test aid: scripted input and frame shots (android/commands.h)
        android::commands::Start([](const std::string& path) { renderer.RequestFrameShot(fs::path(path)); });
    gpu::G().SetRenderer(&renderer);
    gpu::InstallNvnEncoder(gpu::G());
    sys.Start();
    android::perf_hint::Start();
    return true;
}

} // namespace

int main(int, char**) {
    const char* folder = std::getenv("MUA3_FOLDER");
    if (!folder || chdir(folder) != 0)
        return 1;
    common::RotateLog("mua3", 10);
    common::SetLogFile("mua3.log");
    android::InstallCrashLog();
    std::remove(kStartProblem);
    if (FILE* f = std::fopen(kStarting, "w"))
        std::fclose(f);
    // The phone's default: the scene at two thirds (1280x720 on a 1080p picture), the HUD and text at full size. At
    // full size the Fold 7 holds the same frame rate but reaches severe heat within minutes (docs/android_perf.md).
    // (A test run's MUA3_VK_SCALE3 wins.)
    setenv("MUA3_VK_SCALE3", "2", 0);
    LogDevice();
    android::StartDeviceStatus();

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0"); // (fingers are the on-screen pad, not a mouse)
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_AUDIO)) {
        return StartProblem("The app could not start its screen, sound and controls.", fmt::format("The system reported: {}. Restarting the phone can help.", SDL_GetError()));
    }
    SDL_Window* window = SDL_CreateWindow("MUA3 Native", 1280, 720, SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_RESIZABLE);
    if (!window) {
        return StartProblem("The app could not open its window.", fmt::format("The system reported: {}. Restarting the phone can help.", SDL_GetError()));
    }
    // A custom graphics driver the player chose in the launcher (CustomVulkan above). Null: the phone's own.
    void* custom_vulkan = CustomVulkan();
    android::VkDisplay display;
    std::string error;
    if (custom_vulkan && !display.Init(window, error, reinterpret_cast<PFN_vkGetInstanceProcAddr>(custom_vulkan))) {
        // The chosen driver loads but cannot run the game: say so in the log, forget it for this start and go on
        // with the phone's own. (The launcher's choice stays; its page shows the driver's name.)
        LOG_WARN("Main", "the chosen graphics driver could not start the renderer ({}); the phone's own driver is used", error);
        display.Shutdown();
        std::remove(kDriverStarting);
        custom_vulkan = nullptr;
        error.clear();
        if (!display.Init(window, error))
            return VulkanProblem(error);
    } else if (!custom_vulkan && !display.Init(window, error)) {
        return VulkanProblem(error);
    }
    // Test builds: the two failed starts a player can meet, to see the launcher's screen for each.
    if (const char* t = std::getenv("MUA3_TEST_START")) {
        if (!std::strcmp(t, "vulkan"))
            return VulkanProblem("the graphics driver is too old for the Vulkan renderer (Adreno (TM) 730 has Vulkan 1.1; the game needs 1.3)");
        if (!std::strcmp(t, "crash"))
            PANIC("a test of a start that ends without a reason");
    }
    static core::Config cfg; // (the running game keeps a reference)
    cfg.Load("mua3.ini");
    // Test aids, as intent extras (the PC's arguments, docs/stage_sweep.md): MUA3_CHAPTER=<N>, MUA3_CHECKPOINT=<S>:<P>,
    // MUA3_SAVE_TEMPLATE=<folder>, with MUA3_DEBUG_STAGE=1. The game then plays from debug_save, never the player's save.
    if (const char* chapter = std::getenv("MUA3_CHAPTER")) {
        int section = 0, point = 0;
        if (const char* cp = std::getenv("MUA3_CHECKPOINT"); cp && !app::debug_chapter::ParseCheckpoint(cp, section, point))
            LOG_WARN("Debug", "MUA3_CHECKPOINT={}: takes <section>:<point>", cp);
        const char* tpl = std::getenv("MUA3_SAVE_TEMPLATE");
        if (app::debug_chapter::Prepare(cfg, std::atoi(chapter), section, point, tpl ? fs::path(tpl) : fs::path()))
            app::debug_hero::StartAuto();
    }
    if (std::getenv("MUA3_MUTE")) // (tests at night)
        cfg.mute = true;
    // The launcher's cool mode: 30 frames a second, each shown for the same time (the screen goes to 30 Hz, or
    // every fourth refresh of 120 Hz). The game keeps its 60 fps timing, which follows the real frame time, and
    // the frames are paced by the screen's refresh signal (vsync_pacer.h). MUA3_COOL=3 (tests): the game's
    // original 30 fps mode instead, paced by its own timer.
    if (const char* cool = std::getenv("MUA3_COOL"); cool && cool[0] == '1') {
        cfg.fps_limit = 30;
        LOG_INFO("Main", "cool mode: the game is held at 30 frames a second");
    } else if (cool && cool[0] == '3') {
        cfg.fps_target = 30;
        LOG_INFO("Main", "cool mode (test): the game's original 30 frames a second");
    }
    if (const char* limit = std::getenv("MUA3_FPS_LIMIT")) // (tests: mua3.ini's fps_limit)
        cfg.fps_limit = std::atoi(limit);
    if (cfg.fps_limit > 0 && cfg.fps_limit < cfg.fps_target) // (a capped rate: paced by the screen, not a timer)
        android::vsync_pacer::Start();
    if (const char* docked = std::getenv("MUA3_DOCKED")) // (tests: 0 = the game's handheld mode, 1280x720)
        cfg.docked = std::atoi(docked) != 0;
    platform::Audio().Init(core::AudioBackend::SDL, cfg.mute ? 0 : cfg.volume);
    hle::SetAudioOutput([](const s16* pcm, size_t frames) { platform::Audio().Push(pcm, frames); },
                        [] { return platform::Audio().Queued(); });
    const bool running = StartGame(display, cfg);
    if (!running)
        return 1; // (StartGame left the reason for the launcher)
    const auto started = std::chrono::steady_clock::now();
    bool starting = true;
    static platform::Input input;
    input.Init(core::InputBackend::SDL, cfg.camera_speed, cfg.button_layout);
    input.SetDeadzones(cfg.left_deadzone, cfg.right_deadzone);
    platform::g_extra_player1_input = [](hle::hid::PadInput& pad) {
        const bool script = android::commands::Fill(pad);
        return g_touch.Fill(pad) || script;
    };

    // SDL does not queue the app's life cycle events: they only reach an event watcher, called on this thread from
    // inside the event pump (which then blocks while the app is off the screen).
    struct Life {
        android::VkDisplay* display;
        core::Config* cfg;
        std::atomic<bool> foreground{true};
    };
    static Life life;
    life.display = &display;
    life.cfg = &cfg;
    SDL_AddEventWatch(
        [](void*, SDL_Event* e) -> bool {
            if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND) { // the surface goes away with the screen (home, lock)
                life.foreground = false;
                life.display->SetForeground(false);
                g_touch.ReleaseAll();
                platform::Audio().SetVolume(0);
                LOG_INFO("Main", "to the background");
            } else if (e->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
                life.foreground = true;
                life.display->SetForeground(true);
                platform::Audio().SetVolume(life.cfg->mute ? 0 : life.cfg->volume);
                LOG_INFO("Main", "to the foreground");
            }
            return true;
        },
        nullptr);
    bool quit = false;
    std::atomic<bool>& foreground = life.foreground;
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
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                LOG_INFO("Main", "window is now {}x{} pixels", e.window.data1, e.window.data2);
                display.WindowResized();
                break;
            case SDL_EVENT_FINGER_DOWN:
            case SDL_EVENT_FINGER_MOTION:
            case SDL_EVENT_FINGER_UP:
            case SDL_EVENT_FINGER_CANCELED: {
                int w = 1, h = 1;
                SDL_GetWindowSizeInPixels(window, &w, &h);
                g_touch.OnEvent(e, w, h);
                break;
            }
            default:
                break;
            }
        }
        if (running) {
            int pads = 0;
            SDL_free(SDL_GetGamepads(&pads));
            g_touch.SetControllerConnected(pads > 0);
            input.Update(foreground);
        }
        // (the renderer shows the game's frames from its own thread; this one only handles events)
        SDL_Delay(foreground ? 8 : 50);
        if (starting && std::chrono::steady_clock::now() - started > std::chrono::seconds(60)) {
            starting = false;
            std::remove(kStarting);
            std::remove(kDriverStarting);
        }
        (void)frame;
        if (running && std::chrono::steady_clock::now() >= next_dump && std::getenv("MUA3_WATCH")) {
            next_dump += std::chrono::seconds(15);
            core::Sys().Kern().DumpAllThreads();
        }
    }
    LOG_INFO("Main", "closing");
    _exit(0); // (game threads are still running: no orderly teardown yet)
}
