// Scripted input on Android (see commands.h).
#include "android/commands.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#include "common/common.h"

namespace android::commands {
namespace {

std::mutex g_mutex;
hle::hid::PadInput g_pad; // what the script holds now
std::atomic<bool> g_holding{false};
std::atomic<u32> g_generation{0}; // a new file ends the script before it
std::function<void(const std::string&)> g_shot;

// The PC release check's fight (scripts/release_check.py FIGHT): light attacks, the four abilities, jumps, walking in
// three directions and a camera turn.
const char* const kFight[] = {
    "press Y 200", "press Y 200", "press Y 200", "press R+A 300", "stick 0 32767 900", "press X 200", "press Y 200",
    "press R+X 300", "rstick 32767 0 500", "press A 200", "press Y 200", "press X 200", "press R+Y 300",
    "stick 23000 23000 900", "press A 200", "press Y 200", "press R+B 300", "stick -23000 23000 700"};

u64 Buttons(const std::string& names) {
    const std::pair<const char*, u64> table[] = {
        {"A", hle::hid::A}, {"B", hle::hid::B}, {"X", hle::hid::X}, {"Y", hle::hid::Y}, {"L", hle::hid::L},
        {"R", hle::hid::R}, {"ZL", hle::hid::ZL}, {"ZR", hle::hid::ZR}, {"PLUS", hle::hid::Plus},
        {"MINUS", hle::hid::Minus}, {"UP", hle::hid::Up}, {"DOWN", hle::hid::Down}, {"LEFT", hle::hid::Left},
        {"RIGHT", hle::hid::Right}};
    u64 out = 0;
    std::istringstream ss(names);
    for (std::string one; std::getline(ss, one, '+');)
        for (auto& [name, bit] : table)
            if (one == name)
                out |= bit;
    return out;
}

// Sleeps `ms`, in steps; false when a newer script took over.
bool Sleep(int ms, u32 generation) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (g_generation != generation)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return g_generation == generation;
}

void Hold(const hle::hid::PadInput& pad) {
    std::lock_guard lk(g_mutex);
    g_pad = pad;
    g_holding = pad.buttons || pad.lx || pad.ly || pad.rx || pad.ry;
}

bool Run(const std::string& line, u32 generation) {
    std::istringstream ss(line);
    std::string cmd, arg;
    ss >> cmd >> arg;
    if (cmd == "press") {
        int hold = 150;
        ss >> hold;
        hle::hid::PadInput pad;
        pad.buttons = Buttons(arg);
        Hold(pad);
        const bool ok = Sleep(hold > 0 ? hold : 150, generation);
        Hold({});
        return ok && Sleep(250, generation);
    }
    if (cmd == "stick" || cmd == "rstick") {
        int x = 0, y = 0, ms = 1000;
        std::istringstream(line) >> cmd >> x >> y >> ms;
        hle::hid::PadInput pad;
        (cmd == "stick" ? pad.lx : pad.rx) = x;
        (cmd == "stick" ? pad.ly : pad.ry) = y;
        Hold(pad);
        const bool ok = Sleep(ms, generation);
        Hold({});
        return ok && Sleep(250, generation);
    }
    if (cmd == "wait")
        return Sleep(std::atoi(arg.c_str()), generation);
    if (cmd == "shot" && g_shot && !arg.empty()) {
        g_shot(arg);
        return true;
    }
    if (cmd == "fight") {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(std::atoi(arg.c_str()));
        for (size_t k = 0; std::chrono::steady_clock::now() < end; k++)
            if (!Run(kFight[k % std::size(kFight)], generation))
                return false;
        return true;
    }
    return cmd != "stop";
}

void Reader() {
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::ifstream f("mua3_cmd.txt");
        if (!f)
            continue;
        std::vector<std::string> lines;
        for (std::string l; std::getline(f, l);) {
            while (!l.empty() && (l.back() == '\r' || l.back() == ' '))
                l.pop_back();
            if (!l.empty())
                lines.push_back(l);
        }
        f.close();
        std::error_code ec;
        fs::remove("mua3_cmd.txt", ec);
        const u32 generation = ++g_generation;
        Hold({});
        std::thread([lines, generation] {
            for (auto& line : lines) {
                LOG_INFO("Main", "command: {}", line);
                if (!Run(line, generation))
                    break;
            }
            if (g_generation == generation) {
                Hold({});
                LOG_INFO("Main", "command script done");
            }
        }).detach();
    }
}

} // namespace

void Start(std::function<void(const std::string&)> shot) {
    static std::atomic<bool> started{false};
    if (started.exchange(true))
        return;
    g_shot = std::move(shot);
    std::error_code ec;
    fs::remove("mua3_cmd.txt", ec); // (one left by an earlier run)
    std::thread(Reader).detach();
    LOG_INFO("Main", "MUA3_COMMANDS: reading mua3_cmd.txt");
}

bool Fill(hle::hid::PadInput& pad) {
    if (!g_holding)
        return false;
    std::lock_guard lk(g_mutex);
    pad.connected = true;
    pad.buttons |= g_pad.buttons;
    if (g_pad.lx || g_pad.ly)
        pad.lx = g_pad.lx, pad.ly = g_pad.ly;
    if (g_pad.rx || g_pad.ry)
        pad.rx = g_pad.rx, pad.ry = g_pad.ry;
    return true;
}

} // namespace android::commands
