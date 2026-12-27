#pragma once
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>
struct ID3D11ShaderResourceView;

#include "common/common.h"
#include "core/config.h"
#include "core/hle/hid.h"

struct SDL_Window;
struct ID3D11Device;
struct ID3D11DeviceContext;
struct _XINPUT_GAMEPAD;

namespace platform {

// Window + D3D11 device + swapchain. Owns the ImGui context used for the in-game overlay.
class Display {
public:
    bool Init(const core::Config& cfg, const char* title);
    // Window (and taskbar) icon from an image file: the game's own icon from its installed control data.
    void SetIcon(const fs::path& image);
    void Shutdown();
    // Returns false when the window was closed.
    bool PumpEvents();
    void BeginFrame();
    void EndFrame(); // draws the overlay and presents
    void PaceFrame(); // sleeps until the next UI frame (60 Hz)
    // Height of the output in physical pixels (the desktop in fullscreen), for automatic render scaling.
    u32 PixelHeight() const;

    // Latest guest frame as RGBA8 (linear layout) if available.
    void UploadFrame(const u8* rgba, u32 width, u32 height, u32 pitch);

    SDL_Window* Window() const { return window_; }
    ID3D11Device* Device() const { return device_; }
    ID3D11DeviceContext* Context() const { return ctx_; }
    bool Focused() const { return focused_; }
    void ToggleFullscreen();

    float frame_aspect = 0; // the shape the frame is shown in (width / height); 0: its own pixels' shape
    std::function<void()> draw_overlay; // ImGui calls
    // Supplies the latest rendered game frame with a reference the display releases once it drew it (called on the UI
    // thread without context_mutex: the GPU thread may replace the frame at any time).
    std::function<ID3D11ShaderResourceView*(u32& w, u32& h)> frame_source;
    std::recursive_mutex* context_mutex = nullptr;
    std::atomic<u64>* context_epoch = nullptr; // bumped whenever the UI used the shared context (state caches)
    fs::path capture_path; // when set, the next presented frame is saved there as a BMP (then cleared)

    // Device lost (DXGI_ERROR_DEVICE_REMOVED / DEVICE_RESET / DRIVER_INTERNAL_ERROR): flagged by Present, by the
    // renderer (device_lost_check) or by the test hook MUA3_TEST_DEVICE_LOST=<seconds>[,<seconds>...]; the UI
    // thread then calls RecoverDevice: under context_mutex, release_device drops the renderer's objects, the device
    // and swap chain are created again, and restore_device hands the new ones over. Waits with the lock held while
    // no device can be created; after 30 s the game closes with a message (GiveUp).
    bool DeviceLost();
    bool RecoverDevice();
    u32 DeviceResets() const { return device_resets_; }
    std::function<bool()> device_lost_check;
    std::function<void()> release_device;
    std::function<void(ID3D11Device*, ID3D11DeviceContext*)> restore_device;

private:
    bool CreateDevice(bool same_card = false); // same_card: only the card of the device before (after a reset)
    void LogRemovedReason(const char* where, long hr);
    [[noreturn]] void GiveUp(const char* what);
    int test_no_device_ = 0; // MUA3_TEST_NO_DEVICE
    bool lost_ = false;
    u32 device_resets_ = 0;
    u64 card_luid_ = 0; // the graphics card of the last device (its LUID)
    bool have_card_ = false;
    std::vector<double> test_lost_at_; // MUA3_TEST_DEVICE_LOST: seconds after Init
    std::chrono::steady_clock::time_point init_time_{};
    void CreateBackbuffer();
    static bool TearingSupported();
    u32 SwapChainFlags() const;
    void SaveBackbuffer(const fs::path& path);
    void CollectShots();
    void DropShots();
    struct PendingShot {
        struct ID3D11Texture2D* staging;
        fs::path path;
        u32 w, h;
        bool bgra;
        u32 frames;
    };
    std::vector<PendingShot> pending_shots_; // copies the GPU has not finished yet (SaveBackbuffer -> CollectShots)
    void DrawFrameTexture();

    SDL_Window* window_ = nullptr;
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    struct IDXGISwapChain* swapchain_ = nullptr;
    struct ID3D11RenderTargetView* rtv_ = nullptr;
    struct ID3D11Texture2D* frame_tex_ = nullptr;
    struct ID3D11ShaderResourceView* frame_srv_ = nullptr;
    // The view the overlay's draw list samples this UI frame, referenced from BeginFrame until EndFrame drew it: the
    // GPU thread may replace its own between the two (GitHub #12: a released view drawn, a crash in the driver).
    struct ID3D11ShaderResourceView* shown_srv_ = nullptr;
    struct ID3D11BlendState* opaque_blend_ = nullptr; // the game frame is drawn without blending (its alpha is not coverage)
    u32 frame_w_ = 0, frame_h_ = 0;
    const core::Config* live_cfg_ = nullptr; // the caller's config (outlives the display): vsync read per present
    void* frame_wait_ = nullptr;             // the swap chain's frame latency waitable object
    u32 frame_latency_ = 0;                  // the presents it may queue now (2 with vsync, 1 without; see BeginFrame)
    void SetFrameLatency(u32 n);
    bool tearing_ = false, focused_ = true, fullscreen_ = false;
    u64 mouse_moved_ms_ = 0; // last mouse movement/click: the cursor hides 2 s after it (#15)
    bool cursor_hidden_ = false;
    std::chrono::steady_clock::time_point next_frame_{};
    std::mutex frame_mutex_;
    std::vector<u8> pending_frame_;
    u32 pending_w_ = 0, pending_h_ = 0;
    bool frame_dirty_ = false;
};

// Polls the controllers and feeds HID. core::InputBackend::XInput (AUTO, the default): Xbox pads through XInput and every
// other SDL gamepad (PlayStation, Switch Pro, generic) through SDL; SDL: every pad through SDL.
class Input {
public:
    bool Init(core::InputBackend backend, int camera_speed = 100, int button_layout = 0);
    void Update(bool window_focused);
    void SetCameraSpeed(int percent) { camera_speed_ = percent < 10 ? 10 : percent > 200 ? 200 : percent; }
    void SetButtonLayout(int layout); // core::Config::button_layout
    void StopRumble(); // every pad's motors off (the game is closing)
    // Stick deadzones in percent (core::Config::left_deadzone / right_deadzone).
    void SetDeadzones(int left, int right) { left_dz_ = left; right_dz_ = right; }
    // core::Config::keyboard_own_player: the keyboard and mouse are player 1 on their own (pads are players 2-4).
    void SetKeyboardOwnPlayer(bool own) { keyboard_own_player_ = own; }
    std::string DeviceName() const { return device_name_; }
    // Test aid: an Xbox pad holding these XINPUT_GAMEPAD_* buttons (and kSim*Trigger), through the same mapping; returns
    // the game's buttons.
    static constexpr u32 kSimLeftTrigger = 1u << 16, kSimRightTrigger = 1u << 17;
    u64 SimulateXInput(u32 buttons);
    // Test aid: these keys (USB HID usages) and mouse buttons (bit n = button n + 1) held, through the bindings and the
    // KEY BINDINGS capture; returns the game buttons.
    u64 SimulateKeys(const std::vector<u16>& keys, u32 mouse);
    // MOUSE CAMERA (core::Config::mouse_camera: 0 off, 1 on, 2 on with Y inverted; mouse_sensitivity in percent), live.
    void SetMouseCamera(int mode, int sensitivity);
    // Once a frame: captures or releases the mouse for the camera and passes its motion on.
    void MouseCamera(SDL_Window* window, bool focused);

private:
    core::InputBackend backend_{};
    int camera_speed_ = 100;
    int button_layout_ = 0;
    int left_dz_ = 10, right_dz_ = 10;
    std::string device_name_ = "Keyboard";
    // The SDL gamepads being read (by joystick id), opened as they appear and closed when they go (SyncSdlPads).
    // The game button each face button (south, east, west, north) went down as, kept until it's released; 0 = up.
    struct SdlPad {
        u32 id;
        struct SDL_Gamepad* pad;
        bool fresh; // opened this poll: sets the prompts' device at once
        u64 face[4];
        u32 motors = 0; // as last set (low << 16 | high)
        std::chrono::steady_clock::time_point motors_set{};
    };
    std::vector<SdlPad> pads_;
    u64 face_[4] = {};      // Face()'s default state (unused)
    u64 xface_[4][4] = {};  // by XInput user index
    bool xseen_[4] = {};    // XInput user index connected last poll
    u32 xmotors_[4] = {};   // by XInput user index: the motors as last set (low << 16 | high)
    // Couch co-op: the device seated as each player (kXInputKey | index, kSdlKey | joystick id; 0 = none).
    static constexpr int kPlayers = 4;
    static constexpr u64 kXInputKey = 1ull << 32, kSdlKey = 2ull << 32;
    struct Device {
        u64 key;
        hle::hid::PadInput in;
    };
    u64 slot_key_[kPlayers] = {};
    bool keyboard_own_player_ = false;
    bool mouse_camera_ = true, mouse_captured_ = false;
    bool active_[4] = {}; // by hle::prompts::Device: in use last poll
    std::chrono::steady_clock::time_point device_changed_{}; // the prompts' last device change
    void MapXInput(const ::_XINPUT_GAMEPAD& g, hle::hid::PadInput& p, u64* face);
    u64 Face(int i, bool down, u64 by_layout, u64 by_pos, bool wheel, u64* state = nullptr);
    void SyncSdlPads(bool skip_xbox);
    void ReadSdlPads(std::vector<Device>& devs, bool* act);
    void ApplyRumble(bool focused);
    // Each player's rumble being played: a pulse is held for a moment (kRumbleHold in input.cpp).
    struct Pulse {
        float level = 0; // played
        float asked = 0; // the game's, last poll
        std::chrono::steady_clock::time_point until{};
    };
    Pulse rumble_[kPlayers][2]; // [player][low, high]
    void SetXInputMotors(int index, u32 motors);
    void SetSdlMotors(SdlPad& s, u32 motors);
    bool KeyboardAndMouse(const bool* keys, u32 mouse, hle::hid::PadInput& p);
};

// Another source for player 1's pad, added to the keyboard's and the controllers' (Android: the on-screen controls).
// Returns true while it is in use. Set once before the game runs; null = none.
inline bool (*g_extra_player1_input)(hle::hid::PadInput& pad) = nullptr;

// Host audio output. The HLE audio renderer pushes interleaved stereo s16 48 kHz samples.
class AudioOut {
public:
    bool Init(core::AudioBackend backend, int volume);
    void SetVolume(int volume); // 0-100, live
    void Shutdown();
    void Push(const s16* samples, size_t frames);
    size_t Queued() const;
    std::string BackendName() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
    core::AudioBackend backend_{};
};

AudioOut& Audio();

} // namespace platform
