#include "app/discord_presence.h"
#include "app/discord_presence_model.h"
#include "app/debug_chapter.h"
#include "core/hle/menu_mods.h"
#include "gpu/shader/anticipate.h"
#include "common/crash.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <utility>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

namespace app::discord_presence {
namespace {
using namespace std::chrono;
std::atomic<bool> stopping{false};
std::mutex sleep_mutex;
std::condition_variable sleeper;
std::thread worker;

Settings ReadSettings() {
    std::ifstream ini("discord_presence.ini");
    std::ifstream keys("discord_presence_assets.txt");
    auto settings = ParseSettings(ini, keys);
    if (settings.dynamic_assets && settings.available_assets.empty()) {
        LOG_WARN("DiscordPresence", "No declared assets found; using static fallback");
        settings.dynamic_assets = false;
    }
    return settings;
}
std::optional<SavedProgress> ReadSave(const std::filesystem::path& path) {
    // No locks, no writes. If the game is rewriting this file, ignore this sample.
    std::error_code ec;
    const auto before = std::filesystem::last_write_time(path, ec);
    if (ec) return {};
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() != std::streamoff(SaveSize)) return {};
    std::vector<std::uint8_t> bytes(SaveSize);
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(bytes.size()))) return {};
    const auto result = ParseSave(bytes);
    const auto after = std::filesystem::last_write_time(path, ec);
    if (ec || before != after) return {};
    return result;
}

class Pipe {
    HANDLE h_ = INVALID_HANDLE_VALUE;
    std::uint64_t nonce_ = 0;
    bool rejected_ = false;
    static constexpr DWORD MaxFrame = 1024 * 1024;
    // The operation has an overall deadline. Cancel and drain an outstanding OVERLAPPED
    // before its stack or buffer is destroyed; all waits happen on the worker.
    bool Transfer(void* buffer, DWORD size, bool write) {
        const auto end = steady_clock::now() + milliseconds(1800);
        auto* p = static_cast<unsigned char*>(buffer);
        while (size) {
            if (stopping.load() || steady_clock::now() >= end) return false;
            OVERLAPPED op{};
            op.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!op.hEvent) return false;
            DWORD done = 0;
            BOOL ok = write ? WriteFile(h_, p, size, &done, &op) : ReadFile(h_, p, size, &done, &op);
            if (!ok && GetLastError() == ERROR_IO_PENDING) {
                for (;;) {
                    if (stopping.load() || steady_clock::now() >= end) {
                        CancelIoEx(h_, &op);
                        GetOverlappedResult(h_, &op, &done, TRUE);
                        ok = FALSE;
                        break;
                    }
                    const DWORD wait = WaitForSingleObject(op.hEvent, 50);
                    if (wait == WAIT_OBJECT_0) {
                        ok = GetOverlappedResult(h_, &op, &done, FALSE);
                        break;
                    }
                    if (wait != WAIT_TIMEOUT) {
                        CancelIoEx(h_, &op);
                        GetOverlappedResult(h_, &op, &done, TRUE);
                        ok = FALSE;
                        break;
                    }
                }
            }
            CloseHandle(op.hEvent);
            if (!ok || !done || done > size) return false;
            p += done;
            size -= done;
        }
        return true;
    }
    static void Put32(unsigned char* p, DWORD v) {
        for (int i = 0; i < 4; ++i) p[i] = static_cast<unsigned char>(v >> (8 * i));
    }
    static DWORD Get32(const unsigned char* p) {
        DWORD v = 0;
        for (int i = 0; i < 4; ++i) v |= DWORD(p[i]) << (8 * i);
        return v;
    }
    bool Send(DWORD opcode, const std::string& data) {
        if (data.size() > MaxFrame) return false;
        std::vector<unsigned char> frame(8 + data.size());
        Put32(frame.data(), opcode);
        Put32(frame.data() + 4, DWORD(data.size()));
        std::copy(data.begin(), data.end(), frame.begin() + 8);
        return Transfer(frame.data(), DWORD(frame.size()), true);
    }
    bool Receive(DWORD& opcode, std::string& data) {
        unsigned char header[8];
        if (!Transfer(header, 8, false)) return false;
        opcode = Get32(header);
        const DWORD size = Get32(header + 4);
        if (size > MaxFrame) return false;
        data.resize(size);
        return !size || Transfer(data.data(), size, false);
    }
    // Read a string field from Discord's own small envelope (not game data).
    static bool Field(const std::string& json, const std::string& name, const std::string& value) {
        const std::string key = "\"" + name + "\"";
        auto pos = json.find(key);
        if (pos == std::string::npos) return false;
        pos = json.find_first_not_of(" \t\r\n", pos + key.size());
        if (pos == std::string::npos || json[pos] != ':') return false;
        pos = json.find_first_not_of(" \t\r\n", pos + 1);
        return pos != std::string::npos && json.compare(pos, value.size() + 2, "\"" + value + "\"") == 0;
    }
    bool Await(const std::string& nonce) {
        for (unsigned i = 0; i < 8 && !stopping.load(); ++i) {
            DWORD opcode;
            std::string data;
            if (!Receive(opcode, data) || opcode == 2) return false;
            if (opcode == 3) { if (!Send(4, data)) return false; continue; }
            if (opcode != 1) continue;
            if (Field(data, "evt", "ERROR")) {
                if (!nonce.empty() && Field(data, "nonce", nonce)) rejected_ = true;
                return false;
            }
            if (nonce.empty() ? Field(data, "evt", "READY") : Field(data, "nonce", nonce)) return true;
        }
        return false;
    }
public:
    Pipe() = default;
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;
    ~Pipe() { Close(); }
    void Close() {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }
    bool Connected() const { return h_ != INVALID_HANDLE_VALUE; }
    bool Pump() {
        DWORD available = 0;
        if (!PeekNamedPipe(h_, nullptr, 0, nullptr, &available, nullptr)) return false;
        if (available < 8) return true;
        DWORD opcode;
        std::string data;
        if (!Receive(opcode, data) || opcode == 2) return false;
        if (opcode == 3) return Send(4, data);
        return true;
    }
    bool Connect(const std::string& id) {
        Close();
        for (int i = 0; i < 10 && !stopping.load(); ++i) {
            const auto path = std::wstring(L"\\\\.\\pipe\\discord-ipc-") + std::to_wstring(i);
            h_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                            OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
            if (!Connected()) continue;
            if (Send(0, "{\"v\":1,\"client_id\":" + JsonString(id) + "}") && Await("")) return true;
            Close();
        }
        return false;
    }
    bool LastRejected() const { return rejected_; }
    bool Set(const std::string& activity) {
        rejected_ = false;
        const auto nonce = std::to_string(++nonce_);
        const std::string data = "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" +
            std::to_string(GetCurrentProcessId()) + ",\"activity\":" + activity +
            "},\"nonce\":" + JsonString(nonce) + "}";
        return Send(1, data) && Await(nonce);
    }
};
void Run(std::filesystem::path save_dir, std::int64_t start) noexcept {
    try {
        // Best-effort lower CPU scheduling priority; never change game-thread priority.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        // Even the configuration disk read stays off the game thread. Disabled
        // or invalid configuration returns before creating/connecting a pipe.
        auto cfg = ReadSettings();
        if (!cfg.enabled) return;
        if (!ShouldConnect(cfg)) {
            LOG_WARN("DiscordPresence", "Invalid application_id in discord_presence.ini; disabled");
            return;
        }
        if (stopping.load()) return;
        LOG_INFO("DiscordPresence", "Enabled; dynamic assets: {}", cfg.dynamic_assets ? "on" : "off");
        Pipe pipe;
        auto next = steady_clock::now();
        auto retry = next;
        std::string last;
        PortraitRotation rotation;
        auto refresh = next;
        while (!stopping.load()) {
            const auto now = steady_clock::now();
            if (!pipe.Connected() && now >= retry) {
                if (pipe.Connect(cfg.application_id)) {
                    LOG_INFO("DiscordPresence", "Connected to the Discord desktop client");
                    last.clear();
                    next = steady_clock::now();
                } else retry = steady_clock::now() + seconds(5);
            }
            if (pipe.Connected() && !pipe.Pump()) {
                pipe.Close();
                retry = steady_clock::now() + seconds(5);
            }
            if (pipe.Connected() && now >= next) {
                Snapshot s;
                s.start = start;
                s.title = hle::menu::TitleMenuShowing();
                const auto [stage_seq, stage] = gpu::shader::CurrentStage();
                s.stage = stage;
                s.chapter = app::debug_chapter::ChapterOfStage(s.stage);
                // Upstream docs/stage_sweep.md explicitly identifies these later areas.
                if (s.stage == "ST081") s.chapter = 8;
                if (s.stage == "ST091") s.chapter = 9;
                if (!s.title && !cfg.spoiler_free && s.chapter > 0 &&
                    (cfg.show_team || (cfg.show_chapter && cfg.show_checkpoint)))
                    s.saved = ReadSave(save_dir / "account" / "save00");
                if (gpu::shader::StageSeq() != stage_seq) {
                    // A transition raced the disk read. Keep the next activity generic.
                    s.stage = "unknown";
                    s.chapter = -1;
                    s.saved.reset();
                }
                if (hle::menu::TitleMenuShowing()) {
                    s.title = true;
                    s.saved.reset();
                }
                s.hero_index = rotation.Update(s, cfg, duration_cast<seconds>(now.time_since_epoch()).count());
                auto activity = Activity(s, cfg);
                // Send at most once per 15 s, and refresh after a minute.
                if (activity != last || now >= refresh) {
                    bool sent = pipe.Set(activity);
                    if (!sent && pipe.LastRejected() && activity.find("\"assets\":") != std::string::npos) {
                        // A rejection is not necessarily art-related. Try text only once,
                        // then keep that fallback for this session rather than repeatedly retrying art.
                        LOG_WARN("DiscordPresence", "Activity rejected; trying text-only fallback");
                        cfg.dynamic_assets = false;
                        cfg.available_assets.clear();
                        cfg.large_asset.clear();
                        cfg.small_asset.clear();
                        cfg.menu_asset.clear();
                        activity = Activity(s, cfg);
                        sent = pipe.Set(activity);
                    }
                    if (sent) {
                        if (activity != last) LOG_INFO("DiscordPresence", "Activity updated");
                        last = activity;
                        refresh = steady_clock::now() + seconds(60);
                    } else {
                        pipe.Close();
                        retry = steady_clock::now() + seconds(5);
                    }
                }
                next = steady_clock::now() + seconds(15);
            }
            std::unique_lock lock(sleep_mutex);
            sleeper.wait_for(lock, milliseconds(500), [] { return stopping.load(); });
        }
        // The pipe handle is closed by its destructor. Do not send a final RPC
        // or await a reply at shutdown. Discord also tracks the exiting PID.
    } catch (...) {
        // Optional presence must not terminate the game on any worker exception.
    }
}
}
void Start(const std::filesystem::path& save_dir) noexcept {
    try {
        if (worker.joinable()) return;
        stopping = false;
        const auto start = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
        worker = std::thread(Run, save_dir, start);
    } catch (...) {}
}
void RequestStop() noexcept {
    stopping = true;
    sleeper.notify_all();
}
void Stop() noexcept {
    RequestStop();
    // Only the orderly RAII teardown path joins. The existing game exit paths
    // use RequestStop() before TerminateProcess and do not wait for this worker.
    if (worker.joinable()) worker.join();
}
}
