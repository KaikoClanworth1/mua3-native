#pragma once
// arm64 hosts (Android): the game's own AArch64 code runs directly (see docs/android_plan.md), so there is no
// recompiled code and no recomp_rt.h. This header keeps the part of that interface the rest of the runtime uses:
// the guest register block that hooks and the NVN layer read and write, and guest memory access.
//
// Guest addresses are host addresses here (State::mem is null).
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace recomp {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;
using s64 = std::int64_t;

struct alignas(16) V128 {
    u64 lo, hi;
};
inline u64 Lo(const V128& v) { return v.lo; }
inline u64 Hi(const V128& v) { return v.hi; }
inline V128 Make(u64 lo, u64 hi) { return V128{lo, hi}; }

// The guest registers of one thread, as they were when it last left guest code (a system call, a hooked function's
// entry, a return to the host). Same layout as the x64 build's State; the stubs in direct_stubs.S use these offsets.
struct State {
    u64 x[31];
    u64 sp;
    u64 pc;
    u32 nzcv;
    u32 fpcr, fpsr;
    u32 pad;
    alignas(16) V128 v[32];
    u64 tpidr, tpidrro;
    u8* mem;            // null: guest addresses are host addresses
    volatile u32* halt; // unused here
    u64 icount;         // unused here (kept so shared code compiles)
    void* core;         // owning cpu core
    u64 stack_limit;    // unused here
};
static_assert(offsetof(State, sp) == 248 && offsetof(State, pc) == 256 && offsetof(State, nzcv) == 264);
static_assert(offsetof(State, fpcr) == 268 && offsetof(State, fpsr) == 272 && offsetof(State, v) == 288);
static_assert(offsetof(State, tpidr) == 800 && offsetof(State, tpidrro) == 808 && sizeof(State) == 864);

// Runs the guest function at `pc` for the caller: arguments and return address as they are in `s`; comes back
// when it returns there (s.pc = that return address). Defined in direct_core.cpp.
void RunGuestFunction(State& s, u64 pc);

// Something that runs "a guest function" on a State: host code standing in for one (a plain function, as in the
// x64 build, where every Fn is one), or the game's own function at a guest address.
struct Fn {
    void (*host)(State&) = nullptr;
    u64 pc = 0;
    constexpr Fn() = default;
    constexpr Fn(std::nullptr_t) {}
    constexpr Fn(void (*host_fn)(State&)) : host(host_fn) {}
    static constexpr Fn Guest(u64 guest_pc) {
        Fn f;
        f.pc = guest_pc;
        return f;
    }
    void operator()(State& s) const {
        if (host)
            host(s);
        else
            RunGuestFunction(s, pc);
    }
    constexpr explicit operator bool() const { return host || pc; }
    friend constexpr bool operator==(const Fn& a, const Fn& b) { return a.host == b.host && a.pc == b.pc; }
    friend constexpr bool operator==(const Fn& a, std::nullptr_t) { return !a.host && !a.pc; }
};

template <typename T>
inline T Rd(State&, u64 a) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof(T));
    return v;
}
template <typename T>
inline void Wr(State&, u64 a, T v) {
    std::memcpy(reinterpret_cast<void*>(a), &v, sizeof(T));
}

} // namespace recomp
