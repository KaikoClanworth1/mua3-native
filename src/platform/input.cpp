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
            SdlPad keep = *it;
            keep.fresh = false;
            next.push_back(keep);
            it->pad = nullptr;
            continue;
        }
        if (SDL_Gamepad* g = SDL_OpenGamepad(ids[i])) {
            const char* name = SDL_GetGamepadName(g);
            LOG_INFO("Input", "Controller connected: {} ({}, SDL)", name ? name : "?", TypeName(SDL_GetGamepadType(g)));
            hle::prompts::SetConnectedPad(PromptDevice(SDL_GetGamepadType(g)));
            next.push_back({.id = u32(ids[i]), .pad = g, .fresh = true, .face = {}});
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

// Each SDL pad's buttons and sticks as a device of its own (key kSdlKey | joystick id); act[] marks the prompt device
// of each pad in use.
void Input::ReadSdlPads(std::vector<Device>& devs, bool* act) {
    // SDL reports buttons by position. By position: the Switch layout. By letter (default): each face button's
    // printed label (a Switch Pro pad ends up the same; PlayStation: cross = A, circle = B, square = X,
    // triangle = Y; unknown labels count as an Xbox pad).
    const SDL_GamepadButton fs[4] = {SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST,
                                     SDL_GAMEPAD_BUTTON_NORTH};
    const u64 by_pos[4] = {B, A, Y, X}, xbox[4] = {A, B, X, Y};
    for (auto& s : pads_) {
        bool down[4] = {}, wheel = false;
        u64 letter[4] = {xbox[0], xbox[1], xbox[2], xbox[3]};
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
        r.connected = true;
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
        const bool moved = std::abs(r.lx) > 8000 || std::abs(r.ly) > 8000 || std::abs(r.rx) > 8000 || std::abs(r.ry) > 8000;
        if (r.buttons || face || moved || s.fresh) {
            act[int(PromptDevice(SDL_GetGamepadType(g)))] = true;
            const char* name = SDL_GetGamepadName(g);
            device_name_ = name ? name : "SDL gamepad";
        }
        s.fresh = false;
        for (int f = 0; f < 4; f++)
            r.buttons |= Face(f, down[f], letter[f], by_pos[f], wheel, s.face);
        devs.push_back({kSdlKey | s.id, r});
    }
}

// An Xbox pad's state as the game's buttons and sticks.
void Input::MapXInput(const XINPUT_GAMEPAD& g, PadInput& p, u64* face) {
    // By letter (default): Xbox A/B/X/Y = the game's A/B/X/Y prompts. By position: the Switch layout (Xbox A
    // is the bottom button = Switch B, and so on).
    const bool pos = button_layout_ == 1;
    const bool wheel = (g.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) || g.bRightTrigger > 64 || g.bLeftTrigger > 64;
    const WORD fx[4] = {XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y};
    const u64 letter[4] = {A, B, X, Y}, by_pos[4] = {B, A, Y, X};
    for (int f = 0; f < 4; f++)
        p.buttons |= Face(f, (g.wButtons & fx[f]) != 0, pos ? by_pos[f] : letter[f], by_pos[f], wheel, face);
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
    MapXInput(g, p, xface_[0]);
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

// Couch co-op: every pad is a player of its own. A pad keeps its player while it stays connected; a new one takes the
// lowest free player (1-4). The keyboard and mouse play as player 1 together with player 1's pad, or as player 1 on
// their own with keyboard_own_player (the pads are then players 2-4). Pads past the fourth player share player 1.
void Input::Update(bool focused) {
    std::vector<Device> devs;
    bool act[4] = {}; // by hle::prompts::Device: the player is using it this poll
    if (backend_ == core::InputBackend::XInput) {
        for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
            XINPUT_STATE st{};
            if (XInputGetState(i, &st) != ERROR_SUCCESS) {
                std::fill(std::begin(xface_[i]), std::end(xface_[i]), 0);
                xseen_[i] = false;
                xmotors_[i] = 0; // (a pad that comes back starts with its motors off)
                continue;
            }
            PadInput p;
            p.connected = true;
            MapXInput(st.Gamepad, p, xface_[i]);
            const auto& g = st.Gamepad;
            const bool moved = std::abs(g.sThumbLX) > 12000 || std::abs(g.sThumbLY) > 12000 ||
                               std::abs(g.sThumbRX) > 12000 || std::abs(g.sThumbRY) > 12000;
            if (g.wButtons || g.bLeftTrigger > 64 || g.bRightTrigger > 64 || moved || !xseen_[i]) {
                act[int(hle::prompts::Device::Xbox)] = true;
                device_name_ = fmt::format("XInput controller {}", i + 1);
            }
            if (!xseen_[i]) {
                LOG_INFO("Input", "Controller connected: XInput controller {}", i + 1);
                hle::prompts::SetConnectedPad(hle::prompts::Device::Xbox);
            }
            xseen_[i] = true;
            devs.push_back({kXInputKey | i, p});
        }
    }
    SyncSdlPads(backend_ == core::InputBackend::XInput);
    ReadSdlPads(devs, act);

    // Players for the pads: free the ones whose pad went, then seat the new pads.
    const int first = keyboard_own_player_ ? 1 : 0;
    for (auto& s : slot_key_)
        if (s && std::none_of(devs.begin(), devs.end(), [&](const Device& d) { return d.key == s; })) {
            LOG_INFO("Input", "Player {} has no controller now", &s - slot_key_ + 1);
            s = 0;
        }
    if (keyboard_own_player_ && slot_key_[0]) // (the setting changed: player 1 is the keyboard's)
        slot_key_[0] = 0;
    PadInput players[kPlayers];
    players[0].connected = true;
    for (auto& d : devs) {
        int slot = int(std::find(std::begin(slot_key_), std::end(slot_key_), d.key) - std::begin(slot_key_));
        if (slot == kPlayers)
            for (int s = first; s < kPlayers; s++)
                if (!slot_key_[s]) {
                    slot_key_[s] = d.key;
                    slot = s;
                    LOG_INFO("Input", "Player {}: {}", s + 1, d.key & kXInputKey && !(d.key & kSdlKey)
                                                                  ? fmt::format("XInput controller {}", (d.key & 0xFF) + 1)
                                                                  : "SDL controller");
                    break;
                }
        PadInput& p = players[slot < kPlayers ? slot : 0];
        p.connected = true;
        p.buttons |= d.in.buttons;
        auto mag = [](s32 x, s32 y) { return double(x) * x + double(y) * y; };
        if (mag(d.in.lx, d.in.ly) > mag(p.lx, p.ly)) p.lx = d.in.lx, p.ly = d.in.ly;
        if (mag(d.in.rx, d.in.ry) > mag(p.rx, p.ry)) p.rx = d.in.rx, p.ry = d.in.ry;
    }
    PadInput& p = players[0];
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
    if (g_extra_player1_input)
        g_extra_player1_input(p);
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
    for (int s = 0; s < kPlayers; s++) {
        AddStickDirections(players[s]);
        SetPad(s, players[s]);
    }
    ApplyRumble(focused);
}

// The game's rumble on each player's own pad (#43): its low band drives the large (left) motor, its high band the small
// (right) one. Off while another window has the focus, and for player 1 while the keyboard and mouse are in use.
// MUA3 sends short, weak taps (a hit: 0.05 or 0.15 of full for 33-50 ms), made for the Switch's fast linear actuators.
// The spinning weights of other pads would hardly start to turn, so a pulse lasts kRumbleHold at least and their
// strength follows a square root (0.05 -> 0.22, 0.15 -> 0.39, 1 -> 1). Nintendo pads get the game's own strength.
static constexpr auto kRumbleHold = std::chrono::milliseconds(100);

static bool IsNintendoPad(SDL_Gamepad* g) {
    const SDL_GamepadType t = SDL_GetGamepadType(g);
    return t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT ||
           t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR;
}

void Input::ApplyRumble(bool focused) {
    const auto now = std::chrono::steady_clock::now();
    auto play = [&](Pulse& p, float level) {
        if (level > p.asked && level >= p.level) // (a new pulse; one the game holds is not started again)
            p.level = level, p.until = now + kRumbleHold;
        else if (now >= p.until)
            p.level = level;
        p.asked = level;
        return p.level;
    };
    auto motor = [](float level, bool linear) { return u32((linear ? level : std::sqrt(level)) * 65535.0f); };
    for (int s = 0; s < kPlayers; s++) {
        const Rumble r = TakeRumble(s); // (always taken: an old peak must not come back with the focus)
        const u64 key = slot_key_[s];
        if (!key)
            continue;
        const bool off = !focused || (s == 0 && hle::prompts::CurrentDevice() == hle::prompts::Device::Keyboard);
        if (off)
            rumble_[s][0] = rumble_[s][1] = {};
        const float low = off ? 0 : play(rumble_[s][0], r.low), high = off ? 0 : play(rumble_[s][1], r.high);
        if (key & kSdlKey) {
            for (auto& p : pads_)
                if ((kSdlKey | p.id) == key) {
                    const bool linear = IsNintendoPad(p.pad);
                    SetSdlMotors(p, motor(low, linear) << 16 | motor(high, linear));
                }
        } else {
            SetXInputMotors(int(key & 0xFF), motor(low, false) << 16 | motor(high, false));
        }
    }
}

void Input::SetXInputMotors(int index, u32 motors) {
    if (motors == xmotors_[index])
        return;
    xmotors_[index] = motors;
    XINPUT_VIBRATION v{WORD(motors >> 16), WORD(motors)};
    XInputSetState(DWORD(index), &v);
}

// SDL stops a rumble after the time given, so one that goes on is set again before that.
void Input::SetSdlMotors(SdlPad& s, u32 motors) {
    const auto now = std::chrono::steady_clock::now();
    if (motors == s.motors && (!motors || now - s.motors_set < std::chrono::milliseconds(500)))
        return;
    s.motors = motors;
    s.motors_set = now;
    SDL_RumbleGamepad(s.pad, Uint16(motors >> 16), Uint16(motors), motors ? 1000 : 0); // (false: the pad has no motors)
}

void Input::StopRumble() {
    for (int i = 0; i < 4; i++)
        SetXInputMotors(i, 0);
    for (auto& p : pads_)
        SetSdlMotors(p, 0);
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
