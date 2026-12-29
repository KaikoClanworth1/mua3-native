// Crash files and log history, shared by the game and the launcher.
//   crashes/<app>_<time>.dmp   minidump (thread stacks) of an unhandled exception
//   crashes/<app>_<time>.txt   what happened, where, the stack, the version (what the problem report shows)
//   logs/<app>_<time>.log      earlier runs' logs (the current one stays <app>.log)
#pragma once
#include <functional>
#include <string>

#include "common/common.h"

struct _EXCEPTION_POINTERS;

namespace common {

// Writes the crash files for `ep` (null for a fatal stop without an exception, e.g. abort()), flushes the log, and
// returns the summary's path. `reason` says what happened in words.
fs::path WriteCrashReport(const std::string& app, _EXCEPTION_POINTERS* ep, const std::string& reason);
// Unhandled exceptions write the crash files, then `after(summary)` runs (the game opens the launcher's report).
void InstallCrashHandler(const std::string& app, std::function<void(const fs::path& summary)> after = {});
// Moves <name>.log (the previous run's) into logs/<name>_<time>.log, keeping the newest `keep` there.
void RotateLog(const std::string& name, int keep);
// What the crash files say about the graphics driver: the shaders last handed to it (still being made, or how long ago
// they were done) and the compute shaders last run for the first time. A driver also compiles on threads of its own,
// after our call has returned (Intel, 0.4.15), so the crashing thread's stack alone can't name the shader. Any thread;
// no locks and no allocation, so a crash in the middle of one is safe.
class DriverShaderNote { // around one Create*Shader call
public:
    DriverShaderNote(const char* stage, u64 hash, size_t bytes); // (stage: a string literal)
    ~DriverShaderNote();
    DriverShaderNote(const DriverShaderNote&) = delete;
    DriverShaderNote& operator=(const DriverShaderNote&) = delete;

private:
    u64 ticket_;
    bool compute_;
};
void NoteFirstDispatch(u64 hash);
// "v0.2.1-3-gabcdef" (git describe at build time), or "dev".
const char* Version();

} // namespace common
