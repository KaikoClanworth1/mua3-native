#include <windows.h>
#include <Xinput.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>

#include <SDL3/SDL.h>

#include "core/hle/camera_speed.h"
#include "core/hle/hid.h"
#include "core/hle/keybinds.h"
#include "core/hle/prompts.h"
#include "platform/platform.h"

#pragma comment(lib, "xinput.lib")

namespace platform {

using namespace hle::hid;

namespace {

// A stick with a radial deadzone, rescaled so the travel past the deadzone covers the whole range. (Clipping each
// axis at the deadzone made the game see ~27% deflection the moment a stick left it: the camera started fast, with
// no fine control.) The right stick is not scaled: CAMERA SPEED scales the game's turn speed (hle::camera_speed).
void Stick(int x, int y, int deadzone, double scale, s32& ox, s32& oy) {
    const double m = std::sqrt(double(x) * x + double(y) * y);
    if (m <= deadzone) {
        ox = oy = 0;
        return;
    }
    const double mag = std::min(1.0, (m - deadzone) / (32767.0 - deadzone)) * scale;
    ox = s32(std::clamp(x / m * mag * 32767.0, -32767.0, 32767.0));
    oy = s32(std::clamp(y / m * mag * 32767.0, -32767.0, 32767.0));
}

void AddStickDirections(PadInput& p) {
    constexpr s32 t = 16384;
    if (p.lx < -t) p.buttons |= LStickLeft;
    if (p.lx > t) p.buttons |= LStickRight;
    if (p.ly > t) p.buttons |= LStickUp;
    if (p.ly < -t) p.buttons |= LStickDown;
    if (p.rx < -t) p.buttons |= RStickLeft;
    if (p.rx > t) p.buttons |= RStickRight;
    if (p.ry > t) p.buttons |= RStickUp;
    if (p.ry < -t) p.buttons |= RStickDown;
}

} // namespace

// The wheels the game opens while a button is held show their choices on the face buttons by position, with no
// letters: R the skills, ZR the team-up skills, ZL the emotes (L has none: it guards). While one of those is held a
// face button goes down as the Switch button in its position, whatever the layout (#14: by letter, Xbox X fired the
// top choice instead of the left one). The choice holds until the button is released, so letting go of the trigger
// mid-press changes nothing.
u64 Input::Face(int i, bool down, u64 by_layout, u64 by_pos, bool wheel, u64* state) {
    u64* f = state ? state : face_;
    if (!down)
        return f[i] = 0;
    if (!f[i])
        f[i] = wheel ? by_pos : by_layout;
    return f[i];
}

namespace {

bool IsXboxType(SDL_GamepadType t) { return t == SDL_GAMEPAD_TYPE_XBOX360 || t == SDL_GAMEPAD_TYPE_XBOXONE; }

const char* TypeName(SDL_GamepadType t) {
    switch (t) {
    case SDL_GAMEPAD_TYPE_XBOX360: return "Xbox 360";
    case SDL_GAMEPAD_TYPE_XBOXONE: return "Xbox One";
    case SDL_GAMEPAD_TYPE_PS3: return "PS3";
    case SDL_GAMEPAD_TYPE_PS4: return "PS4";
    case SDL_GAMEPAD_TYPE_PS5: return "PS5";
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO: return "Switch Pro";
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT: return "Joy-Con (L)";
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT: return "Joy-Con (R)";
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return "Joy-Con pair";
    default: return "generic";
    }
}

hle::prompts::Device PromptDevice(SDL_GamepadType t) {
    switch (t) {
    case SDL_GAMEPAD_TYPE_PS3: case SDL_GAMEPAD_TYPE_PS4: case SDL_GAMEPAD_TYPE_PS5:
        return hle::prompts::Device::PlayStation;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO: case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT: case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
        return hle::prompts::Device::Switch;
    default:
        return hle::prompts::Device::Xbox;
    }
}

} // namespace

// Opens every gamepad SDL lists that isn't open yet and closes the ones that went, each poll, so a pad plugged in (or
// turned on) mid-game works at once. skip_xbox (AUTO): Xbox pads are XInput's. (#36: only XInput was read by default,
// so a DualSense or Switch Pro never reached the game; the SDL choice read only the first pad SDL listed.)
void Input::SyncSdlPads(bool skip_xbox) {
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    std::vector<SdlPad> next;
    for (int i = 0; i < n; i++) {
        if (skip_xbox && IsXboxType(SDL_GetGamepadTypeForID(ids[i])))
            continue;
        auto it = std::find_if(pads_.begin(), pads_.end(), [&](const SdlPad& s) { return s.id == ids[i]; });
        if (it != pads_.end()) {
            next.push_back({it->id, it->pad, false});
            it->pad = nullptr;
            continue;
        }
        if (SDL_Gamepad* g = SDL_OpenGamepad(ids[i])) {
            const char* name = SDL_GetGamepadName(g);
            LOG_INFO("Input", "Controller connected: {} ({}, SDL)", name ? name : "?", TypeName(SDL_GetGamepadType(g)));
            hle::prompts::SetConnectedPad(PromptDevice(SDL_GetGamepadType(g)));
            next.push_back({u32(ids[i]), g, true});
        } else {
            LOG_WARN("Input", "Controller {} could not be opened: {}", u32(ids[i]), SDL_GetError());
        }
    }
    SDL_free(ids);
    for (auto& s : pads_)
        if (s.pad) {
            LOG_INFO("Input", "Controller disconnected: {}", SDL_GetGamepadName(s.pad) ? SDL_GetGamepadName(s.pad) : "?");
            SDL_CloseGamepad(s.pad);
        }
    pads_ = std::move(next);
}

// The SDL pads' buttons and sticks on top of `p` (the larger deflection of each stick wins); act[] marks the prompt
// device of each pad in use. False if there are none.
bool Input::ReadSdlPads(PadInput& p, bool* act) {
    if (pads_.empty()) {
        std::fill(std::begin(sdl_face_), std::end(sdl_face_), 0);
        return false;
    }
    // SDL reports buttons by position. By position: the Switch layout. By letter (default): each face button's
    // printed label (a Switch Pro pad ends up the same; PlayStation: cross = A, circle = B, square = X,
    // triangle = Y; unknown labels count as an Xbox pad).
    const SDL_GamepadButton fs[4] = {SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST,
                                     SDL_GAMEPAD_BUTTON_NORTH};
    const u64 by_pos[4] = {B, A, Y, X}, xbox[4] = {A, B, X, Y};
    bool down[4] = {}, wheel = false;
    u64 letter[4] = {xbox[0], xbox[1], xbox[2], xbox[3]};
    for (auto& s : pads_) {
        SDL_Gamepad* g = s.pad;
        auto label = [&](SDL_GamepadButton b, u64 fallback) -> u64 {
            switch (SDL_GetGamepadButtonLabel(g, b)) {
            case SDL_GAMEPAD_BUTTON_LABEL_A: case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return A;
            case SDL_GAMEPAD_BUTTON_LABEL_B: case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: return B;
            case SDL_GAMEPAD_BUTTON_LABEL_X: case SDL_GAMEPAD_BUTTON_LABEL_SQUARE: return X;
            case SDL_GAMEPAD_BUTTON_LABEL_Y: case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE: return Y;
            default: return fallback;
            }
        };
        PadInput r;
        bool face = false;
        for (int f = 0; f < 4; f++)
            if (SDL_GetGamepadButton(g, fs[f])) {
                if (!down[f])
                    letter[f] = button_layout_ == 1 ? by_pos[f] : label(fs[f], xbox[f]);
                down[f] = face = true;
            }
        wheel |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) ||
                 SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 8000 ||
                 SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 8000;
        struct {
            SDL_GamepadButton s;
            u64 b;
        } map[] = {
            {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, L},
            {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, R}, {SDL_GAMEPAD_BUTTON_START, Plus},
            {SDL_GAMEPAD_BUTTON_BACK, Minus}, {SDL_GAMEPAD_BUTTON_LEFT_STICK, LStick},
            {SDL_GAMEPAD_BUTTON_RIGHT_STICK, RStick}, {SDL_GAMEPAD_BUTTON_DPAD_UP, Up},
            {SDL_GAMEPAD_BUTTON_DPAD_DOWN, Down}, {SDL_GAMEPAD_BUTTON_DPAD_LEFT, Left},
            {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, Right},
        };
        for (auto& m : map)
            if (SDL_GetGamepadButton(g, m.s))
                r.buttons |= m.b;
        if (SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 8000) r.buttons |= ZL;
        if (SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 8000) r.buttons |= ZR;
        Stick(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX), -SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY),
              left_dz_ * 32767 / 100, 1.0, r.lx, r.ly);
        Stick(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTX), -SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTY),
              right_dz_ * 32767 / 100, 1.0, r.rx, r.ry);
        p.buttons |= r.buttons;
        auto mag = [](s32 x, s32 y) { return double(x) * x + double(y) * y; };
        if (mag(r.lx, r.ly) > mag(p.lx, p.ly)) p.lx = r.lx, p.ly = r.ly;
        if (mag(r.rx, r.ry) > mag(p.rx, p.ry)) p.rx = r.rx, p.ry = r.ry;
        const bool moved = std::abs(r.lx) > 8000 || std::abs(r.ly) > 8000 || std::abs(r.rx) > 8000 || std::abs(r.ry) > 8000;
        if (r.buttons || face || moved || s.fresh) {
            act[int(PromptDevice(SDL_GetGamepadType(g)))] = true;
            const char* name = SDL_GetGamepadName(g);
            device_name_ = name ? name : "SDL gamepad";
        }
        s.fresh = false;
    }
    for (int f = 0; f < 4; f++)
        p.buttons |= Face(f, down[f], letter[f], by_pos[f], wheel, sdl_face_);
    return true;
}

// An Xbox pad's state as the game's buttons and sticks.
void Input::MapXInput(const XINPUT_GAMEPAD& g, PadInput& p) {
    // By letter (default): Xbox A/B/X/Y = the game's A/B/X/Y prompts. By position: the Switch layout (Xbox A
    // is the bottom button = Switch B, and so on).
    const bool pos = button_layout_ == 1;
    const bool wheel = (g.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) || g.bRightTrigger > 64 || g.bLeftTrigger > 64;
    const WORD fx[4] = {XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y};
    const u64 letter[4] = {A, B, X, Y}, by_pos[4] = {B, A, Y, X};
    for (int f = 0; f < 4; f++)
        p.buttons |= Face(f, (g.wButtons & fx[f]) != 0, pos ? by_pos[f] : letter[f], by_pos[f], wheel);
    struct {
        WORD x;
        u64 b;
    } map[] = {
        {XINPUT_GAMEPAD_LEFT_SHOULDER, L}, {XINPUT_GAMEPAD_RIGHT_SHOULDER, R},
        {XINPUT_GAMEPAD_START, Plus}, {XINPUT_GAMEPAD_BACK, Minus},
        {XINPUT_GAMEPAD_LEFT_THUMB, LStick}, {XINPUT_GAMEPAD_RIGHT_THUMB, RStick},
        {XINPUT_GAMEPAD_DPAD_UP, Up}, {XINPUT_GAMEPAD_DPAD_DOWN, Down},
        {XINPUT_GAMEPAD_DPAD_LEFT, Left}, {XINPUT_GAMEPAD_DPAD_RIGHT, Right},
    };
    for (auto& m : map)
        if (g.wButtons & m.x)
            p.buttons |= m.b;
    if (g.bLeftTrigger > 64) p.buttons |= ZL;
    if (g.bRightTrigger > 64) p.buttons |= ZR;
    // (XInput's suggested deadzones are 24% / 27%: far too much on top of the game's own, #17)
    Stick(g.sThumbLX, g.sThumbLY, left_dz_ * 32767 / 100, 1.0, p.lx, p.ly);
    Stick(g.sThumbRX, g.sThumbRY, right_dz_ * 32767 / 100, 1.0, p.rx, p.ry);
}

u64 Input::SimulateXInput(u32 buttons) {
    XINPUT_GAMEPAD g{};
    g.wButtons = WORD(buttons);
    g.bLeftTrigger = buttons & kSimLeftTrigger ? 255 : 0;
    g.bRightTrigger = buttons & kSimRightTrigger ? 255 : 0;
    PadInput p;
    p.connected = true;
    MapXInput(g, p);
    SetPad(0, p);
    hle::prompts::SetDevice(hle::prompts::Device::Xbox);
    return p.buttons;
}

void Input::SetButtonLayout(int layout) {
    button_layout_ = layout;
    hle::prompts::SetLayout(layout);
}

bool Input::Init(core::InputBackend backend, int camera_speed, int button_layout) {
    backend_ = backend;
    camera_speed_ = camera_speed;
    button_layout_ = button_layout;
    hle::prompts::SetLayout(button_layout);
    LOG_INFO("Input", "Input backend: {}", backend == core::InputBackend::XInput ? "XInput" : "SDL");
    return true;
}

void Input::Update(bool focused) {
    PadInput p;
    p.connected = true;
    bool pad = false;
    bool act[4] = {}; // by hle::prompts::Device: the player is using it this poll
    if (backend_ == core::InputBackend::XInput) {
        for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
            XINPUT_STATE st{};
            if (XInputGetState(i, &st) != ERROR_SUCCESS)
                continue;
            MapXInput(st.Gamepad, p);
            pad = true;
            const auto& g = st.Gamepad;
            const bool moved = std::abs(g.sThumbLX) > 12000 || std::abs(g.sThumbLY) > 12000 ||
                               std::abs(g.sThumbRX) > 12000 || std::abs(g.sThumbRY) > 12000;
            if (g.wButtons || g.bLeftTrigger > 64 || g.bRightTrigger > 64 || moved || !pad_seen_)
                act[int(hle::prompts::Device::Xbox)] = true;
            if (!pad_seen_)
                hle::prompts::SetConnectedPad(hle::prompts::Device::Xbox);
            device_name_ = fmt::format("XInput controller {}", i + 1);
            break;
        }
    }
    SyncSdlPads(backend_ == core::InputBackend::XInput);
    if (ReadSdlPads(p, act))
        pad = true;
    if (!pad)
        std::fill(std::begin(face_), std::end(face_), 0);
    pad_seen_ = pad;
    bool keys[hle::keybinds::kKeyCount] = {};
    u32 mouse = 0;
    if (focused) {
        int n = 0;
        const bool* k = SDL_GetKeyboardState(&n);
        std::copy(k, k + std::min<int>(n, hle::keybinds::kKeyCount), keys);
        mouse = SDL_GetMouseState(nullptr, nullptr);
    }
    if (KeyboardAndMouse(keys, mouse, p))
        act[int(hle::prompts::Device::Keyboard)] = true;
    // The prompts follow a new touch only (a device's input appearing, not held or drifting), at most once a second,
    // so a drifting stick or a held key cannot make them flicker between two devices.
    std::optional<hle::prompts::Device> device;
    for (int d = 0; d < 4; d++)
        if (act[d] && !active_[d])
            device = hle::prompts::Device(d);
    std::copy(std::begin(act), std::end(act), active_);
    const auto now = std::chrono::steady_clock::now();
    if (device && *device != hle::prompts::CurrentDevice() && now - device_changed_ >= std::chrono::seconds(1)) {
        hle::prompts::SetDevice(*device);
        device_changed_ = now;
    }
    AddStickDirections(p);
    SetPad(0, p);
}

// The keyboard and mouse through the bindings (hle::keybinds), on top of the pad's input in `p`; while a binding is
// being changed the game sees nothing. True if a key or mouse button the bindings use is down.
bool Input::KeyboardAndMouse(const bool* keys, u32 mouse, PadInput& p) {
    if (hle::keybinds::Feed(keys, mouse, p.buttons)) {
        p = PadInput{};
        p.connected = true;
        return false;
    }
    PadInput k;
    hle::keybinds::Map(keys, mouse, k);
    p.buttons |= k.buttons;
    if (k.lx) p.lx = k.lx;
    if (k.ly) p.ly = k.ly;
    if (k.rx) p.rx = k.rx;
    if (k.ry) p.ry = k.ry;
    return k.buttons || k.lx || k.ly || k.rx || k.ry;
}

void Input::SetMouseCamera(int mode, int sensitivity) {
    mouse_camera_ = mode != 0;
    hle::camera_speed::SetMouse(mode != 0, sensitivity, mode == 2);
}

// MOUSE CAMERA: the mouse is captured (relative mode, no cursor) only while the keyboard and mouse are the device in
// use (a pad player keeps a free cursor), the player camera runs and the window has the focus; its motion goes to the
// camera's yaw and pitch (hle::camera_speed). Menus, pause, cut-scenes, another window, a pad and KEY BINDINGS'
// capture release it. MUA3_MOUSE_CAMERA_TEST=1 (test aid): the window counts as focused and SDL is not asked (hidden
// test instances; the `mouse` command feeds counts).
void Input::MouseCamera(SDL_Window* window, bool focused) {
    static const bool test = std::getenv("MUA3_MOUSE_CAMERA_TEST") != nullptr;
    const char* why = !mouse_camera_                          ? "MOUSE CAMERA off"
                      : !(focused || test)                    ? "window not focused"
                      : hle::prompts::CurrentDevice() != hle::prompts::Device::Keyboard
                                                              ? "a pad is in use"
                      : hle::keybinds::Capturing() >= 0       ? "binding a key"
                      : !hle::camera_speed::CameraActive()    ? "camera not running: menu, pause or cut-scene"
                                                              : nullptr;
    const bool want = why == nullptr;
    if (want != mouse_captured_) {
        mouse_captured_ = want;
        if (!test && window) {
            SDL_SetWindowRelativeMouseMode(window, want);
            float x, y;
            SDL_GetRelativeMouseState(&x, &y); // (motion from before the change is dropped)
        }
        LOG_INFO("Input", "mouse camera: {}", want ? std::string("captured") : fmt::format("released ({})", why));
    }
    if (mouse_captured_ && !test) {
        float dx = 0, dy = 0;
        SDL_GetRelativeMouseState(&dx, &dy);
        if (dx != 0 || dy != 0)
            hle::camera_speed::AddMouse(dx, dy);
    }
}

u64 Input::SimulateKeys(const std::vector<u16>& keys, u32 mouse) {
    bool k[hle::keybinds::kKeyCount] = {};
    for (u16 c : keys)
        if (c < hle::keybinds::kKeyCount)
            k[c] = true;
    PadInput p;
    p.connected = true;
    if (KeyboardAndMouse(k, mouse, p))
        hle::prompts::SetDevice(hle::prompts::Device::Keyboard);
    AddStickDirections(p);
    SetPad(0, p);
    return p.buttons;
}

} // namespace platform
