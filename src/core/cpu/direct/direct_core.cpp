// Direct execution of the game's AArch64 code on an arm64 host (Android): no recompiled code, no JIT.
//
// The game's modules are loaded at their guest addresses, which are host addresses here, and run as they are. A
// few instructions cannot run inside an Android process; ModuleLoaded turns each, once, into a branch to a stub:
//   svc #n                       a Horizon system call (it would be a Linux one): stub -> mua3_svc_common
//   mrs x, tpidrro_el0           the guest's thread pointer (Linux keeps the register at 0): read from the context
//   mrs / msr tpidr_el0          the host C library's own thread pointer: the context's copy instead
//   mrs x, cntpct_el0 / cntvct   the 19.2 MHz system tick: the kernel's value
// Functions the port replaces (cpu::FunctionOverride) get their first instruction replaced by a branch to a stub
// that calls the host function; a trampoline holds that instruction so the original can still run.
//
// Everything else (stack switching, x18, signals) is in direct_stubs.S.
#include <atomic>
#include <csignal>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include <pthread.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include "core/cpu/cpu.h"
#include "core/cpu/direct/direct_core.h"
#include "core/hle/nvn/nvn_hle.h"
#include "core/memory.h"

extern "C" {
void mua3_enter_guest(cpu::direct::Ctx* ctx);
void mua3_svc_common();
void mua3_hook_common();
void mua3_return_common();
void mua3_signal_entry(int sig, siginfo_t* info, void* uc);
int mua3_svc_entry(cpu::direct::Ctx* ctx);
int mua3_hook_entry(cpu::direct::Ctx* ctx);
void mua3_signal_handler(int sig, siginfo_t* info, void* uc);
}

namespace cpu {

std::atomic<float> g_native_percent{100.0f}; // all guest code runs natively here
std::atomic<u32> g_jit_threads{0};

namespace direct {
namespace {

constexpr u64 kPoolOffset = 0x7000000; // from the code base: within a B's reach (128 MB) of every module
constexpr u64 kPoolSize = 0x200000;
constexpr u64 kCallStubs = 0x100000;   // the first half: 32-byte call stubs, one record each
constexpr u32 kStubSize = 32;
constexpr u32 kMaxStubs = kCallStubs / kStubSize;

enum class Kind : u32 { None, Svc, Counter, Frequency, Hook, Return };
struct Record {
    u64 site = 0; // the patched instruction (Hook: the function's entry)
    Kind kind = Kind::None;
    u32 arg = 0;  // Svc: its number; Counter / Frequency: the destination register
    cpu::FunctionOverride* hook = nullptr;
    recomp::Fn host;
};

core::Memory* g_mem = nullptr;
std::mutex g_pool_mutex;
u64 g_pool = 0;
std::atomic<u32> g_stubs{0};
u64 g_misc = 0, g_misc_end = 0; // other stub code (thread-pointer reads, trampolines)
Record g_records[kMaxStubs];
u64 g_return_stub = 0;
FaultHandler g_fault_handler = nullptr;

struct KernelSigaction {
    void* handler;
    unsigned long flags;
    void* restorer;
    unsigned long mask;
};
KernelSigaction g_old_segv{}, g_old_bus{}, g_old_ill{}, g_old_trap{};

constexpr u32 kTlsCtx = 16;

u32 B(u64 from, u64 to) {
    const s64 off = s64(to) - s64(from);
    if (off >= (1ll << 27) || off < -(1ll << 27))
        PANIC("direct: branch from {:#x} to {:#x} is out of reach", from, to);
    return 0x14000000u | (u32(off >> 2) & 0x03FFFFFFu);
}

void WriteCode(u64 addr, const u32* words, size_t n) {
    std::memcpy(reinterpret_cast<void*>(addr), words, n * 4);
    __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + n * 4));
}
void WriteCode(u64 addr, u32 word) { WriteCode(addr, &word, 1); }

void EnsurePool() { // g_pool_mutex held
    if (g_pool)
        return;
    g_pool = core::layout::kCodeBase + kPoolOffset;
    if (!g_mem->Map(g_pool, kPoolSize, core::MS_Normal, core::MP_RW))
        PANIC("direct: no room for the stub pool at {:#x}", g_pool);
    g_mem->SetPerm(g_pool, kPoolSize, core::MP_RW | core::MP_X);
    g_misc = g_pool + kCallStubs;
    g_misc_end = g_pool + kPoolSize;
}

// A call stub: saves x29 / x30 on the guest stack and calls `common`; `back` is where it continues afterwards
// (0: it never does). Returns its address; its record is g_records[index].
u64 MakeCallStub(void (*common)(), u64 back, Record rec) {
    EnsurePool();
    const u32 index = g_stubs.load(std::memory_order_relaxed);
    if (index >= kMaxStubs)
        PANIC("direct: out of call stubs");
    const u64 stub = g_pool + u64(index) * kStubSize;
    g_records[index] = rec;
    u32 code[8] = {
        0xA9BF7BFDu,                     // stp x29, x30, [sp, #-16]!
        0x580000BEu,                     // ldr x30, <literal at +24>
        0xD63F03C0u,                     // blr x30
        0xA8C17BFDu,                     // ldp x29, x30, [sp], #16
        back ? B(stub + 16, back) : 0xD4200000u, // b back   (or brk #0)
        0xD503201Fu,                     // nop
        0, 0,
    };
    const u64 target = reinterpret_cast<u64>(common);
    std::memcpy(&code[6], &target, 8);
    WriteCode(stub, code, 8);
    g_stubs.store(index + 1, std::memory_order_release);
    return stub;
}

u64 MakeMiscStub(const u32* words, size_t n) {
    EnsurePool();
    const u64 at = g_misc;
    if (at + n * 4 > g_misc_end)
        PANIC("direct: out of stub space");
    WriteCode(at, words, n);
    g_misc = (at + n * 4 + 7) & ~7ull;
    return at;
}

Record* RecordOf(u64 stub_ret) {
    const u64 off = stub_ret - 12 - g_pool;
    if (!g_pool || off >= kCallStubs || off % kStubSize)
        return nullptr;
    return &g_records[off / kStubSize];
}

// System registers by (o0, op1, CRn, CRm, op2), as in bits 19..5 of MRS / MSR.
constexpr u32 kTpidrEl0 = 0x5E82, kTpidrroEl0 = 0x5E83, kCntfrqEl0 = 0x5F00, kCntpctEl0 = 0x5F01, kCntvctEl0 = 0x5F02;
constexpr u32 kFpcr = 0x5A20, kFpsr = 0x5A21, kNzcv = 0x5A10, kCtrEl0 = 0x5801, kDczidEl0 = 0x5807;

u32 LdrFromCtx(u32 rt, u32 base, u32 offset) { return 0xF9400000u | ((offset / 8) << 10) | (base << 5) | rt; }

} // namespace
} // namespace direct

// ---------------------------------------------------------------------------------------------------------------
class DirectFactory;

class DirectCore final : public Core {
public:
    DirectCore(DirectFactory& f, CpuCallbacks cb) : factory_(f), cb_(std::move(cb)) {
        std::memset(&ctx_, 0, sizeof(ctx_));
        ctx_.st.core = this;
    }
    ~DirectCore() override {
        if (alt_stack_)
            munmap(alt_stack_, kAltStack);
    }

    void Run() override {
        if (!alt_stack_) { // faults are handled off the guest's stack
            alt_stack_ = mmap(nullptr, kAltStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            stack_t ss{};
            ss.ss_sp = alt_stack_;
            ss.ss_size = kAltStack;
            sigaltstack(&ss, nullptr);
        }
        ctx_.stop = 0;
        while (!ctx_.stop) {
            ServiceRequests();
            if (ctx_.stop)
                break;
            mua3_enter_guest(&ctx_);
        }
        stack_t off{};
        off.ss_flags = SS_DISABLE;
        sigaltstack(&off, nullptr);
    }
    void Halt() override { ctx_.stop = 1; }
    void Step() override {}

    u64 Reg(int i) const override { return ctx_.st.x[i]; }
    void SetReg(int i, u64 v) override { ctx_.st.x[i] = v; }
    u64 PC() const override { return ctx_.st.pc; }
    void SetPC(u64 v) override { ctx_.st.pc = v; }
    u64 SP() const override { return ctx_.st.sp; }
    void SetSP(u64 v) override { ctx_.st.sp = v; }
    Vec128 Vector(int i) const override { return {ctx_.st.v[i].lo, ctx_.st.v[i].hi}; }
    void SetVector(int i, Vec128 v) override { ctx_.st.v[i] = {v[0], v[1]}; }
    u32 Fpcr() const override { return ctx_.st.fpcr; }
    void SetFpcr(u32 v) override { ctx_.st.fpcr = v; }
    u32 Fpsr() const override { return ctx_.st.fpsr; }
    void SetFpsr(u32 v) override { ctx_.st.fpsr = v; }
    u32 Pstate() const override { return ctx_.st.nzcv; }
    void SetPstate(u32 v) override { ctx_.st.nzcv = v & 0xF0000000u; }
    u64 TpidrEl0() const override { return ctx_.st.tpidr; }
    void SetTpidrEl0(u64 v) override { ctx_.st.tpidr = v; }
    void SetTpidrroEl0(u64 v) override { ctx_.st.tpidrro = v; }
    void InvalidateCache(u64 addr, u64 size) override {
        __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + size));
    }
    // At the thread's next system call (its registers are in the context there).
    void RunOnCore(std::function<void()> fn) override {
        std::lock_guard lk(mutex_);
        callbacks_.push_back(std::move(fn));
        pending_.store(true, std::memory_order_release);
    }
    void ClearExclusive() override {}

    void ServiceRequests() {
        if (!pending_.exchange(false, std::memory_order_acq_rel))
            return;
        std::vector<std::function<void()>> fns;
        {
            std::lock_guard lk(mutex_);
            fns.swap(callbacks_);
        }
        for (auto& f : fns)
            f();
    }

    direct::Ctx ctx_;
    CpuCallbacks cb_;

private:
    static constexpr size_t kAltStack = 256 * 1024;
    DirectFactory& factory_;
    void* alt_stack_ = nullptr;
    std::mutex mutex_;
    std::vector<std::function<void()>> callbacks_;
    std::atomic<bool> pending_{false};
};

namespace direct {
namespace {
DirectCore& CoreOf(Ctx* c) { return *static_cast<DirectCore*>(c->st.core); }

void InstallSignal(int sig, KernelSigaction* old) {
    KernelSigaction sa{};
    sa.handler = reinterpret_cast<void*>(&mua3_signal_entry);
    sa.flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    // Straight to the kernel: a handler set through the C library is called by the runtime's own signal chain
    // first, which is host code and would run on the guest's x18.
    if (syscall(__NR_rt_sigaction, sig, &sa, old, sizeof(unsigned long)) != 0)
        LOG_ERROR("CPU", "rt_sigaction({}) failed: {}", sig, std::strerror(errno));
}

void InstallSignals() {
    static std::once_flag once;
    std::call_once(once, [] {
        InstallSignal(SIGSEGV, &g_old_segv);
        InstallSignal(SIGBUS, &g_old_bus);
        InstallSignal(SIGILL, &g_old_ill);
        InstallSignal(SIGTRAP, &g_old_trap);
    });
}

// The fault's syndrome register from the signal frame's records, 0 if absent.
u64 EsrOf(const ucontext_t* uc) {
    const u8* p = reinterpret_cast<const u8*>(uc->uc_mcontext.__reserved);
    const u8* end = p + sizeof(uc->uc_mcontext.__reserved);
    while (p + 8 <= end) {
        u32 magic, size;
        std::memcpy(&magic, p, 4);
        std::memcpy(&size, p + 4, 4);
        if (!magic || size < 8)
            break;
        if (magic == 0x45535201u) { // ESR_MAGIC
            u64 esr;
            std::memcpy(&esr, p + 8, 8);
            return esr;
        }
        p += size;
    }
    return 0;
}
} // namespace

static std::atomic<unsigned> g_thread_counts[2][512];
static inline void CountHere(int kind) {
    g_thread_counts[kind][unsigned(gettid()) & 511].fetch_add(1, std::memory_order_relaxed);
}
static std::atomic<unsigned> g_call_counts[256];
static std::atomic<unsigned long long> g_call_ns[256];
static std::atomic<bool> g_time_calls{false};
unsigned long long CallNs(unsigned number) {
    return g_call_ns[number & 255].load(std::memory_order_relaxed);
}
void TimeCalls(bool on) {
    g_time_calls = on;
}
static inline unsigned long long NowNs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}
unsigned CallCount(unsigned number) {
    return g_call_counts[number & 255].load(std::memory_order_relaxed);
}
unsigned ThreadCount(int kind, int tid) {
    return g_thread_counts[kind & 1][unsigned(tid) & 511].load(std::memory_order_relaxed);
}

void SetFaultHandler(FaultHandler handler) {
    g_fault_handler = handler;
    InstallSignals();
}

Ctx* CurrentCtx() {
    u64 tp;
    __asm__("mrs %0, tpidr_el0" : "=r"(tp));
    return *reinterpret_cast<Ctx**>(tp + kTlsCtx);
}

} // namespace direct

// ---------------------------------------------------------------------------------------------------------------
class DirectFactory final : public CoreFactory {
public:
    explicit DirectFactory(core::Memory& mem) {
        direct::g_mem = &mem;
        direct::InstallSignals();
    }

    std::unique_ptr<Core> Create(CpuCallbacks cb, size_t) override {
        return std::make_unique<DirectCore>(*this, std::move(cb));
    }
    void InvalidateAll(u64 addr, u64 size) override {
        __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + size));
    }

    // A module's code is in place (game patches and code mods applied): patch what cannot run here.
    void ModuleLoaded(const char* name, u64 base, u64 text, u64 text_size) override {
        using namespace direct;
        std::lock_guard lk(g_pool_mutex);
        EnsurePool();
        if (text + text_size > g_pool)
            PANIC("direct: module {} ends at {:#x}, past the stub pool at {:#x}", name, text + text_size, g_pool);
        u32 svcs = 0, tls = 0, counters = 0, other = 0, cache_ops = 0;
        for (u64 a = text; a + 4 <= text + text_size; a += 4) {
            u32 w;
            std::memcpy(&w, reinterpret_cast<void*>(a), 4);
            if ((w & 0xFFE0001Fu) == 0xD4000001u) { // svc #imm
                const u32 imm = (w >> 5) & 0xFFFF;
                const u64 stub = MakeCallStub(&mua3_svc_common, a + 4, Record{a, Kind::Svc, imm});
                WriteCode(a, B(a, stub));
                svcs++;
                continue;
            }
            if ((w & 0xFFF80000u) == 0xD5080000u) { // sys (cache maintenance): runs as it is
                cache_ops++;
                continue;
            }
            const bool mrs = (w & 0xFFF00000u) == 0xD5300000u, msr = (w & 0xFFF00000u) == 0xD5100000u;
            if (!mrs && !msr)
                continue;
            const u32 reg = (w >> 5) & 0x7FFF, rt = w & 31;
            if (reg == kFpcr || reg == kFpsr || reg == kNzcv || (mrs && (reg == kCtrEl0 || reg == kDczidEl0)))
                continue; // these run as they are
            if (mrs && (reg == kTpidrroEl0 || reg == kTpidrEl0)) {
                const u32 off = reg == kTpidrroEl0 ? u32(offsetof(recomp::State, tpidrro)) : u32(offsetof(recomp::State, tpidr));
                if (rt == 31) {
                    WriteCode(a, 0xD503201Fu); // nop
                } else {
                    u32 code[4] = {0xD53BD040u | rt, LdrFromCtx(rt, rt, kTlsCtx), LdrFromCtx(rt, rt, off), 0};
                    const u64 stub = MakeMiscStub(code, 4);
                    WriteCode(stub + 12, B(stub + 12, a + 4));
                    WriteCode(a, B(a, stub));
                }
                tls++;
            } else if (msr && reg == kTpidrEl0) {
                const u32 s = rt == 17 ? 16 : 17; // a scratch register, kept on the guest stack meanwhile
                u32 code[6] = {
                    0xF81F0FE0u | s,                 // str xs, [sp, #-16]!
                    0xD53BD040u | s,                 // mrs xs, tpidr_el0
                    LdrFromCtx(s, s, kTlsCtx),       // ldr xs, [xs, #16]
                    0xF9000000u | ((u32(offsetof(recomp::State, tpidr)) / 8) << 10) | (s << 5) | rt, // str xt, [xs, #tpidr]
                    0xF84107E0u | s,                 // ldr xs, [sp], #16
                    0,
                };
                const u64 stub = MakeMiscStub(code, 6);
                WriteCode(stub + 20, B(stub + 20, a + 4));
                WriteCode(a, B(a, stub));
                tls++;
            } else if (mrs && (reg == kCntpctEl0 || reg == kCntvctEl0 || reg == kCntfrqEl0)) {
                const Kind k = reg == kCntfrqEl0 ? Kind::Frequency : Kind::Counter;
                const u64 stub = MakeCallStub(&mua3_svc_common, a + 4, Record{a, k, rt});
                WriteCode(a, B(a, stub));
                counters++;
            } else {
                LOG_ERROR("CPU", "{}+{:#x}: system register access {:08x} is not handled", name, a - base, w);
                other++;
            }
        }
        LOG_INFO("CPU", "{}: {} system calls, {} thread-pointer accesses and {} counter reads patched; {} cache "
                        "instructions left as they are",
                 name, svcs, tls, counters, cache_ops);
        if (other)
            PANIC("direct: {} has {} system register accesses this build does not know", name, other);
    }

    // The function's first instruction becomes a branch to a stub that calls o.host; o.original runs a
    // trampoline with that instruction.
    void Override(FunctionOverride& o) override {
        using namespace direct;
        std::lock_guard lk(g_pool_mutex);
        EnsurePool();
        u32 first;
        std::memcpy(&first, reinterpret_cast<void*>(o.pc), 4);
        const u64 tramp = MakeTrampoline(o.pc, first);
        if (!tramp) {
            LOG_WARN("CPU", "host override at {:#x} not applied: its first instruction {:08x} cannot be moved", o.pc, first);
            return;
        }
        static u8 always_on = 1;
        o.ok = &always_on;
        o.original.store(recomp::Fn::Guest(tramp), std::memory_order_release);
        Record rec{o.pc, Kind::Hook, 0, &o, recomp::Fn(o.host)};
        const u64 stub = MakeCallStub(&mua3_hook_common, 0, rec);
        WriteCode(o.pc, B(o.pc, stub));
    }

    // Host code in place of the guest function at `pc` (the NVN layer): as Override, without a FunctionOverride.
    // Returns the trampoline that runs the original, 0 if the entry cannot be patched.
    u64 OverrideWithHost(u64 pc, recomp::Fn host) {
        using namespace direct;
        std::lock_guard lk(g_pool_mutex);
        EnsurePool();
        u32 first;
        std::memcpy(&first, reinterpret_cast<void*>(pc), 4);
        const u64 tramp = MakeTrampoline(pc, first);
        if (!tramp)
            return 0;
        Record rec{pc, Kind::Hook, 0, nullptr, host};
        const u64 stub = MakeCallStub(&mua3_hook_common, 0, rec);
        WriteCode(pc, B(pc, stub));
        return tramp;
    }

    // ---- NVN (the graphics API). The game asks the console's driver for each entry point by name:
    // nvnBootstrapLoader("nvnDeviceGetProcAddress"), then that function for the other names. Both are hooked: for a
    // name the port implements, the game gets the address of a stub that calls the host function, and the host
    // function keeps the driver's own function to call (hle/nvn/nvn_hle.cpp). The driver's code is not patched.
    void ModulesReady(const std::function<u64(const std::string&)>& find) override {
        g_factory = this;
        boot_hook_.pc = find("nvnBootstrapLoader");
        if (!boot_hook_.pc) {
            LOG_ERROR("NVN", "nvnBootstrapLoader not found in the game's modules: no graphics");
            return;
        }
        boot_hook_.host = [](recomp::State& s) { g_factory->OnBootstrapLoader(s); };
        Override(boot_hook_);
    }

    static std::string GuestString(u64 a) {
        std::string s;
        if (direct::g_mem->IsValid(a, 1))
            for (const char* p = reinterpret_cast<const char*>(a); *p && s.size() < 96; p++)
                s.push_back(*p);
        return s;
    }

    // What the game gets for `name` whose driver function is `ptr`.
    u64 ResolveNvn(const std::string& name, u64 ptr) {
        if (!ptr || name.rfind("nvn", 0) != 0)
            return ptr;
        const recomp::Fn host = hle::nvn::Find(name, recomp::Fn::Guest(ptr), ptr);
        if (!host || !host.host)
            return ptr;
        std::lock_guard lk(nvn_mutex_);
        auto [it, fresh] = nvn_stubs_.try_emplace(host.host, 0);
        if (fresh) {
            std::lock_guard pl(direct::g_pool_mutex);
            it->second = direct::MakeCallStub(&mua3_hook_common, 0, direct::Record{ptr, direct::Kind::Hook, 0, nullptr, host});
            LOG_INFO("NVN", "{} -> host implementation (driver function {:#x})", name, ptr);
        }
        return it->second;
    }

    void OnBootstrapLoader(recomp::State& s) {
        const std::string name = GuestString(s.x[0]);
        boot_hook_.original.load()(s); // the driver's own lookup; returns to the caller
        if (name == "nvnDeviceGetProcAddress" && s.x[0]) {
            std::lock_guard lk(nvn_mutex_);
            if (!getproc_pc_) {
                getproc_pc_ = s.x[0];
                getproc_original_ = OverrideWithHost(getproc_pc_, recomp::Fn([](recomp::State& st) { g_factory->OnGetProcAddress(st); }));
                LOG_INFO("NVN", "NVN name lookup function at {:#x}", getproc_pc_);
            }
        } else {
            s.x[0] = ResolveNvn(name, s.x[0]);
        }
    }

    void OnGetProcAddress(recomp::State& s) {
        const u64 device = s.x[0];
        const std::string name = GuestString(s.x[1]);
        const recomp::Fn original = recomp::Fn::Guest(getproc_original_);
        original(s);
        s.x[0] = ResolveNvn(name, s.x[0]);
        bool all = false;
        {
            std::lock_guard lk(nvn_mutex_);
            if (name.rfind("nvn", 0) == 0 && nvn_names_.insert(name).second && nvn_names_.size() == 519 && !nvn_missing_done_)
                all = nvn_missing_done_ = true; // the game resolves 519 names
        }
        if (all) { // the host functions whose names the game never asks for still need their driver functions
            LOG_INFO("NVN", "{} NVN entry points resolved", 519);
            hle::nvn::ResolveMissing(s, original, getproc_original_, device, [this](const char* n, u64 ptr) { ResolveNvn(n, ptr); });
        }
    }

private:
    static inline DirectFactory* g_factory = nullptr;
    FunctionOverride boot_hook_;
    std::mutex nvn_mutex_;
    u64 getproc_pc_ = 0, getproc_original_ = 0;
    std::unordered_map<void (*)(recomp::State&), u64> nvn_stubs_;
    std::set<std::string> nvn_names_;
    bool nvn_missing_done_ = false;

    // The instruction `w` of address `at`, made to run elsewhere, followed by a branch to at + 4.
    static u64 MakeTrampoline(u64 at, u32 w) {
        using namespace direct;
        u32 code[4]{};
        size_t n = 0;
        const u64 t = g_misc; // where MakeMiscStub will put it
        auto sx = [](u64 v, int bits) { return s64(v << (64 - bits)) >> (64 - bits); };
        if ((w & 0x7C000000u) == 0x14000000u) { // b / bl
            const u64 target = at + u64(sx(w & 0x03FFFFFF, 26) * 4);
            code[n++] = (w & 0x80000000u) | B(t, target);
        } else if ((w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u) { // b.cond, cbz / cbnz
            const u64 target = at + u64(sx((w >> 5) & 0x7FFFF, 19) * 4);
            code[n++] = (w & ~(0x7FFFFu << 5)) | (2u << 5); // taken: over the next instruction
            code[n++] = B(t + 4, at + 4);
            code[n++] = B(t + 8, target);
            return MakeMiscStub(code, n);
        } else if ((w & 0x7E000000u) == 0x36000000u) { // tbz / tbnz
            const u64 target = at + u64(sx((w >> 5) & 0x3FFF, 14) * 4);
            code[n++] = (w & ~(0x3FFFu << 5)) | (2u << 5);
            code[n++] = B(t + 4, at + 4);
            code[n++] = B(t + 8, target);
            return MakeMiscStub(code, n);
        } else if ((w & 0x1F000000u) == 0x10000000u) { // adr / adrp: the value as a literal
            const s64 imm = sx((u64((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3), 21);
            const u64 value = (w & 0x80000000u) ? (at & ~0xFFFull) + u64(imm << 12) : at + u64(imm);
            code[0] = 0x58000040u | (w & 31); // ldr xd, <literal at +8>
            code[1] = B(t + 4, at + 4);
            std::memcpy(&code[2], &value, 8);
            return MakeMiscStub(code, 4);
        } else if ((w & 0x3B000000u) == 0x18000000u) { // ldr (literal): not needed so far
            return 0;
        } else {
            code[n++] = w;
        }
        code[n] = B(t + n * 4, at + 4);
        n++;
        return MakeMiscStub(code, n);
    }
};

std::unique_ptr<CoreFactory> CreateDynarmicFactory(core::Memory& memory, size_t) {
    return std::make_unique<DirectFactory>(memory);
}

} // namespace cpu

// ---------------------------------------------------------------------------------------------------------------
namespace recomp {

// Runs the guest function at `pc` on the calling guest thread, from host code (a hook, the NVN layer), until it
// returns to the address in x30.
void RunGuestFunction(State& s, u64 pc) {
    using namespace cpu::direct;
    Ctx* c = reinterpret_cast<Ctx*>(&s); // (the State is the context's first member)
    {
        std::lock_guard lk(g_pool_mutex);
        if (!g_return_stub)
            g_return_stub = MakeCallStub(&mua3_return_common, 0, Record{0, Kind::Return});
    }
    const u64 lr = s.x[30];
    s.x[30] = g_return_stub;
    s.pc = pc;
    c->depth++;
    mua3_enter_guest(c);
    c->depth--;
    if (c->stop)
        PANIC("direct: thread asked to stop inside a guest call made from host code (at {:#x})", pc);
    s.x[30] = lr;
    s.pc = lr;
}

} // namespace recomp

// ---------------------------------------------------------------------------------------------------------------
extern "C" int mua3_svc_entry(cpu::direct::Ctx* c) {
    using namespace cpu::direct;
    Record* r = RecordOf(c->stub_ret);
    if (!r)
        PANIC("direct: system call from an unknown stub ({:#x})", c->stub_ret);
    auto& core = CoreOf(c);
    const u64 next = r->site + 4;
    c->st.pc = next;
    switch (r->kind) {
    case Kind::Svc:
        CountHere(1);
        g_call_counts[r->arg & 255].fetch_add(1, std::memory_order_relaxed);
        core.ServiceRequests();
        if (g_time_calls.load(std::memory_order_relaxed)) {
            const unsigned long long t0 = NowNs();
            core.cb_.svc(r->arg);
            g_call_ns[r->arg & 255].fetch_add(NowNs() - t0, std::memory_order_relaxed);
        } else {
            core.cb_.svc(r->arg);
        }
        break;
    case Kind::Counter:
        if (r->arg != 31)
            c->st.x[r->arg] = core.cb_.cntpct();
        break;
    case Kind::Frequency:
        if (r->arg != 31)
            c->st.x[r->arg] = 19200000;
        break;
    default:
        PANIC("direct: stub record {} at a system call", int(r->kind));
    }
    if (c->stop) {
        if (c->depth)
            PANIC("direct: thread exit inside a guest call made from host code");
        return 2;
    }
    return c->st.pc != next ? 1 : 0;
}

extern "C" int mua3_hook_entry(cpu::direct::Ctx* c) {
    using namespace cpu::direct;
    Record* r = RecordOf(c->stub_ret);
    if (!r || r->kind != Kind::Hook)
        PANIC("direct: hook from an unknown stub ({:#x})", c->stub_ret);
    c->st.pc = r->site;
    r->host(c->st); // leaves the next guest pc (usually the caller's return address)
    if (c->stop && !c->depth)
        return 2;
    return 0;
}

extern "C" void mua3_signal_handler(int sig, siginfo_t* info, void* ucv) {
    using namespace cpu::direct;
    auto* uc = static_cast<ucontext_t*>(ucv);
    const auto addr = reinterpret_cast<std::uintptr_t>(info->si_addr);
    if (sig == SIGSEGV && g_fault_handler) {
        const u64 esr = EsrOf(uc);
        const bool data_abort = (esr >> 26) == 0x24 || (esr >> 26) == 0x25;
        CountHere(0);
        if (g_fault_handler(addr, data_abort && (esr & 0x40)))
            return;
    }
    const u64 pc = uc->uc_mcontext.pc;
    Ctx* c = CurrentCtx();
    if (c && c->in_guest && g_mem && g_mem->IsValid(pc, 4)) {
        // A fault in the game's own code: its registers into the context, then the kernel's report (which stops).
        for (int i = 0; i < 31; i++)
            c->st.x[i] = uc->uc_mcontext.regs[i];
        c->st.sp = uc->uc_mcontext.sp;
        c->st.pc = pc;
        c->in_guest = 0;
        LOG_ERROR("CPU", "signal {} in guest code at {:#x}, fault address {:#x}", sig, pc, addr);
        CoreOf(c).cb_.exception(pc, sig);
    }
    // Not ours: the handler that was there before (the Android runtime's, then the system's crash reporter). The
    // runtime raises these on purpose in its own threads (null checks, its garbage collector): nothing is logged.
    const KernelSigaction& old = sig == SIGSEGV ? g_old_segv : sig == SIGBUS ? g_old_bus : sig == SIGILL ? g_old_ill : g_old_trap;
    if (old.handler && old.handler != reinterpret_cast<void*>(SIG_DFL) && old.handler != reinterpret_cast<void*>(SIG_IGN)) {
        if (old.flags & SA_SIGINFO)
            reinterpret_cast<void (*)(int, siginfo_t*, void*)>(old.handler)(sig, info, ucv);
        else
            reinterpret_cast<void (*)(int)>(old.handler)(sig);
        return;
    }
    KernelSigaction dfl{};
    syscall(__NR_rt_sigaction, sig, &dfl, nullptr, sizeof(unsigned long));
}
