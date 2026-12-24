#pragma once
// Direct execution of the game's AArch64 code on an arm64 host (Android). See docs/android_plan.md.
#include <cstdint>

#include "core/cpu/direct/guest_state.h"

namespace cpu::direct {

// One guest thread's context. The stubs (direct_stubs.S) use these offsets.
struct Ctx {
    recomp::State st;
    std::uint64_t host_sp;   // the host stack frame of the mua3_enter_guest call that entered the guest
    std::uint64_t host_x18;  // the host's x18 (shadow call stack) while the guest's is in the register
    std::uint32_t in_guest;  // 1 while the registers hold guest values
    std::uint32_t stop;      // leave guest code at the next system call or hook
    std::uint64_t stub_ret;  // return address into the stub that brought the thread out of the guest
    std::uint32_t depth;     // guest calls made from host code that have not returned yet
    std::uint32_t pad;
};
static_assert(offsetof(Ctx, host_sp) == 864 && offsetof(Ctx, host_x18) == 872 && offsetof(Ctx, in_guest) == 880);
static_assert(offsetof(Ctx, stub_ret) == 888);

// A fault the memory layer may own (write tracking): `write` = the access was a store. True: handled, retry.
using FaultHandler = bool (*)(std::uintptr_t address, bool write);
void SetFaultHandler(FaultHandler handler);

// Test counters (MUA3_LATE_LOG): how often a thread left the game's code, by the low 9 bits of its thread id.
// kind 0 = memory faults taken, 1 = system calls.
unsigned ThreadCount(int kind, int tid);
unsigned CallCount(unsigned number); // system calls with this number, all threads
unsigned long long CallNs(unsigned number); // and the time spent inside them (waits included)
void TimeCalls(bool on);

// The calling thread's guest context, or null on a thread that runs no guest code.
Ctx* CurrentCtx();

} // namespace cpu::direct
