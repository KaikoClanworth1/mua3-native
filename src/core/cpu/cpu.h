#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include "common/common.h"

namespace core {
class Memory;
}
#if defined(__aarch64__)
#include "core/cpu/direct/guest_state.h"
#endif
namespace recomp {
struct State;
struct Table;
}

namespace cpu {

using Vec128 = std::array<u64, 2>;

struct CpuCallbacks {
    std::function<void(u32 imm)> svc;                  // SVC #imm
    std::function<void(u64 pc, int kind)> exception;   // BRK / UDF / etc.
    std::function<u64()> cntpct;                       // 19.2 MHz counter
};

// Abstract guest CPU. Today it is backed by dynarmic; recompiled functions call back through the same register
// file so that guest and native code can be mixed freely.
class Core {
public:
    virtual ~Core() = default;
    virtual void Run() = 0;  // returns once Halt() has been requested
    virtual void Halt() = 0; // safe to call from SVC handlers on this thread
    virtual void Step() = 0;

    virtual u64 Reg(int i) const = 0;
    virtual void SetReg(int i, u64 v) = 0;
    virtual u64 PC() const = 0;
    virtual void SetPC(u64 v) = 0;
    virtual u64 SP() const = 0;
    virtual void SetSP(u64 v) = 0;
    virtual Vec128 Vector(int i) const = 0;
    virtual void SetVector(int i, Vec128 v) = 0;
    virtual u32 Fpcr() const = 0;
    virtual void SetFpcr(u32 v) = 0;
    virtual u32 Fpsr() const = 0;
    virtual void SetFpsr(u32 v) = 0;
    virtual u32 Pstate() const = 0;
    virtual void SetPstate(u32 v) = 0;
    virtual u64 TpidrEl0() const = 0;
    virtual void SetTpidrEl0(u64 v) = 0;
    virtual void SetTpidrroEl0(u64 v) = 0;
    virtual void InvalidateCache(u64 addr, u64 size) = 0;
    // Runs `fn` on this core's own thread at the next block boundary.
    virtual void RunOnCore(std::function<void()> fn) = 0;
    virtual void ClearExclusive() = 0;
    virtual std::string Disassemble(u64 addr, int count) const { return {}; }
};

// Created once per process; owns the exclusive monitor shared by all cores.
// A host function standing in for a recompiled guest function (game code extensions, e.g. hle/menu_mods.cpp).
// It is called with the guest registers (recompiled-code calling convention: arguments in s.x, result in s.x[0],
// return with s.pc = s.x[30]). Indirect calls and tail jumps to `pc` reach `host`; with `direct`, direct calls from
// recompiled code too: the function's own native code then refuses to run (its enable flag is 0), so `original`
// must be called with `*ok` set to 1 for the duration (CallOriginal in menu_mods.cpp).
struct FunctionOverride {
    u64 pc = 0;
    void (*host)(recomp::State&) = nullptr;
    bool direct = false;
    // Filled when the override is applied (recompiled code is verified lazily, before the first guest instruction).
#if defined(__aarch64__) // (direct execution: a trampoline in guest memory, set once before the hook is live)
    struct Original {
        recomp::Fn fn;
        recomp::Fn load(std::memory_order = std::memory_order_seq_cst) const { return fn; }
        void store(recomp::Fn f, std::memory_order = std::memory_order_seq_cst) { fn = f; }
    } original;
#else
    std::atomic<void (*)(recomp::State&)> original{nullptr};
#endif
    u8* ok = nullptr;
};

class CoreFactory {
public:
    virtual ~CoreFactory() = default;
    virtual std::unique_ptr<Core> Create(CpuCallbacks cb, size_t slot) = 0;
    // Invalidate translated code in every live core (after code patching / module load).
    virtual void InvalidateAll(u64 addr, u64 size) = 0;
    // Registers `o` (kept alive by the caller); applied once the native function table is ready. A pc that is not
    // a recompiled function entry is logged and left alone (o.original stays null).
    virtual void Override(FunctionOverride& o) {}
    // A patch module's table (exefs mods, core/hle/mods_exefs.cpp; kept alive by the caller): once the native table
    // is ready, each of its functions that matches guest memory takes over its entry and resume points. Logs every
    // pc of a recompiled function the patches turned off that no module function covers.
    virtual void AddPatchModule(const recomp::Table* t, const char* name) {}
    // A module's code is in guest memory, game patches and code mods applied, before anything runs it.
    virtual void ModuleLoaded(const char* name, u64 base, u64 text, u64 text_size) {}
    // Every module is loaded and its symbols are known (`find`: a function's address by name, 0 if none).
    virtual void ModulesReady(const std::function<u64(const std::string&)>& find) {}
};

std::unique_ptr<CoreFactory> CreateDynarmicFactory(core::Memory& memory, size_t max_cores);

// Share of guest instructions run by recompiled code over the last 10 s (percent; < 0 until measured).
extern std::atomic<float> g_native_percent;
// Guest threads that have needed the JIT fallback (code without a recompiled version) since boot.
extern std::atomic<u32> g_jit_threads;

} // namespace cpu
