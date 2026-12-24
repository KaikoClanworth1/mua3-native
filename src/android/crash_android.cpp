// Android side of common/crash.h. Crash files are not written here yet: a fatal signal reaches Android's own
// reporter (a tombstone, and the app's exit reason), and the log is flushed line by line.
#include <algorithm>
#include <chrono>
#include <ctime>
#include <vector>

#include "common/crash.h"

namespace common {

namespace {
std::string Stamp() {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm{};
    localtime_r(&now, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tm);
    return buf;
}
} // namespace

const char* Version() { return MUA3_VERSION; }

fs::path WriteCrashReport(const std::string&, _EXCEPTION_POINTERS*, const std::string&) { return {}; }
void InstallCrashHandler(const std::string&, std::function<void(const fs::path&)>) {}

void RotateLog(const std::string& name, int keep) {
    std::error_code ec;
    const fs::path cur = name + ".log";
    if (fs::exists(cur, ec) && fs::file_size(cur, ec) > 0) {
        fs::create_directories("logs", ec);
        fs::rename(cur, fs::path("logs") / (name + "_" + Stamp() + ".log"), ec);
    }
    std::vector<fs::path> logs;
    for (auto& e : fs::directory_iterator("logs", ec))
        if (e.path().filename().string().rfind(name + "_", 0) == 0)
            logs.push_back(e.path());
    std::sort(logs.begin(), logs.end());
    for (size_t i = 0; i + keep < logs.size(); i++)
        fs::remove(logs[i], ec);
}

} // namespace common
