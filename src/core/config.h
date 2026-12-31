#pragma once
#include <map>
#include <string>

#include "common/common.h"

namespace core {

enum class AudioBackend { XAudio2, SDL, Null };
enum class InputBackend { XInput, SDL };

// Settings shared between the launcher and the runtime (stored in mua3.ini).
struct Config {
    fs::path game_dir = "game";   // extracted data (exefs/, romfs/, ...)
    fs::path isos_dir = "Isos";
    fs::path keys_dir = "keys";
    fs::path save_dir = "save";

    int width = 1920;
    int height = 1080;
    bool fullscreen = false;
    bool borderless = true;
    bool ultrawide = true; // a window wider than 16:9 gets a wider view instead of bars (game_patches.cpp)
    bool vsync = true;
    int resolution_scale = 0; // internal render scale; 0 = auto from the output size
    int fps_limit = 60;
    int fps_target = 60; // game frame rate: 30 (original) or 60; higher values are experimental (patched timing)
    int anti_aliasing = 0; // 0 off, 1 FXAA, 2/3/4 SSAA 2x/3x/4x per axis (x the render scale, capped at 4x); read live
    // Upscaler (read live): 0 off, 1 AMD FSR 1 (the game renders below the output size, EASU upscales the finished frame
    // to it, RCAS sharpens). Replaces SSAA while on; FXAA still runs before the upscale.
    int upscaler = 0; // 0 off, 1 FSR 1, 2 DLSS, 3 FSR 3.1 (FSR 1 where DLSS or FSR 3 is unavailable)
    int upscale_quality = 1; // 0 Ultra Quality (1.3x), 1 Quality (1.5x), 2 Balanced (1.7x), 3 Performance (2.0x)
    int sharpness = 80;      // RCAS, 0-100
    int swap_interval = 0; // 0: the game's own (MUA3 asks for 2 = 30 fps); 1 presents every vblank
    bool show_fps = true;
    bool show_debug_overlay = false;
    // Shader compiling (applies at the next launch): 0 auto (on demand under Wine, on 8 logical CPUs or fewer or under 20 GB of memory, else
    // background), 1 on demand (only what a draw is waiting for: no launch prewarm, no background workers), 2 background
    // (every known program compiled ahead, on spare CPUs). One byte in the padding before `audio`: Config (inside
    // System) keeps its layout, so the prebuilt recomp library's inline System accessors stay valid.
    u8 shader_compile = 0;
    // Renderer (applies at the next launch): 0 Direct3D 11, 1 Vulkan (experimental: no upscalers, anti-aliasing,
    // overlay or F12 screenshot yet). The last padding byte before `audio`, as shader_compile above.
    u8 renderer = 0;

    AudioBackend audio = AudioBackend::XAudio2;
    int volume = 100;
    bool mute = false; // volume kept, output silent (the in-game MUTE row)
    InputBackend input = InputBackend::XInput;
    int camera_speed = 100; // right stick (camera) sensitivity in percent
    // Face buttons (read live, #14): 0 = by the letter printed on the controller, so the game's A/B/X/Y prompts match an
    // Xbox pad (PlayStation: cross = A, circle = B, square = X, triangle = Y); 1 = by position, like a Switch.
    int button_layout = 0;
    // Stick deadzones in percent of full tilt (read live, #17); the game adds its own small deadzone on top.
    int left_deadzone = 10;
    int right_deadzone = 10;
    // The mouse turns the camera while playing (read live): 0 off, 1 on, 2 on with Y inverted; mouse_sensitivity in
    // percent (100 = 0.0025 radians per mouse count).
    int mouse_camera = 1;
    int mouse_sensitivity = 100;
    // Couch co-op (read live): the keyboard and mouse are player 1 on their own and every pad is a player of its own
    // (2-4); off: the keyboard plays player 1 together with player 1's pad.
    bool keyboard_own_player = false;
    bool docked = true;
    int language = 1; // 1 = American English
    int log_level = 2; // 0 trace .. 4 error
    bool bug_capture = false; // [debug] F4 writes a bug capture folder (platform/bug_capture.cpp)
    bool stage_select = false; // [debug] allows --chapter / --stage (app/debug_chapter.cpp)
    std::string fxc_cs;        // [debug] compute shader hashes built by FXC, not the direct backend (gpu/d3d11/shader_cache.cpp)
    std::string skip_cs;       // [debug] compute shader hashes never dispatched (#8: a driver that cannot compile one)
    // [debug] rewritten (video) textures through UpdateSubresource instead of the staging ring, as MUA3_TEX_UPDATESUB=1
    // (#22: a player's test of the grey movie without the ring)
    bool tex_updatesub = false;
    // [debug] compute global-memory helpers narrowed to the windows a dispatch binds (#8): -1 auto (AMD GPUs only),
    // 0 off, 1 on (gpu/d3d11/renderer_d3d11.cpp; MUA3_GMEM_NARROW=0/1 wins)
    int gmem_narrow = -1;
    bool mods_enabled = true;  // [mods] enabled: master switch for the mods folder (core/hle/mods.h, docs/mods.md)
    // [keys]: keyboard / mouse bindings that differ from the defaults, action -> "KEY[, MOUSE BUTTON]" (hle::keybinds)
    std::map<std::string, std::string> keys;
    // [hud]: parts of the in-play display left out of the picture (read live): bits of hle::hud::Part
    u32 hud_off = 0;
    // Not stored: set while --chapter plays from its own save folder; Save() writes this as save_dir instead.
    fs::path user_save_dir;

    bool Load(const fs::path& ini);
    bool Save(const fs::path& ini) const;
};
// shader_compile and renderer sit in padding: the members around it keep their offsets (see above)
static_assert(offsetof(Config, audio) == offsetof(Config, show_fps) + 4, "Config layout changed (recomp library ABI)");

} // namespace core
