// Effects attached to a character or object: no crash when their anchor has no position.
//
// Each effect slot of the game's effect manager (0x1b0 bytes) holds an anchor at +0x48 that the slot's emitters ask
// for their parent matrix: vtable main+0x20df2b8, matrix pointer at anchor +8 (slot +0x50). The per-frame update
// (main+0x40cc50) points it at the slot's own matrix (slot +0x70 = anchor +0x28) or, for effects that follow someone
// else's matrix, at slot +0xf0. One path tests +0xf0 for null and falls back to the slot's own matrix; the other
// (main+0x40d074) stores it untested, and a released slot has a null pointer too. The anchor's functions read the
// pointer without a test: an access violation at guest address 0 in main+0x415530, seen by a player in the Klaw fight.
//
// Those four functions are only called through the vtable. With a null pointer they now use the slot's own matrix,
// which is what the game does where it does test: it holds the last matrix, or identity in a slot never used.
#include "core/hle/effect_anchor.h"

#include <atomic>
#include <cstdlib>
#include <utility>

#include "core/hle/menu_guest.h"
#include "core/kernel/kernel.h"
#include "core/memory.h"

namespace hle::effects {
namespace {

// (x0 = anchor, w1 = bone, x2 = out, x3 = local matrix): get, get inverse, get * local, get (a second copy)
constexpr u64 kFunctions[4] = {0x415330, 0x415350, 0x415530, 0x415590};
constexpr u64 kOwnMatrix = 0x28; // from the anchor to its slot's own matrix

core::Memory* g_mem = nullptr;
cpu::FunctionOverride g_hooks[4];
int g_test = 0;
std::atomic<u32> g_calls{0};
std::atomic<u32> g_empty{0};

template <int N>
void Anchor(recomp::State& s) {
    const u64 anchor = s.x[0];
    const u64 matrix = g_mem->Read<u64>(anchor + 8);
    if (matrix && !(g_test && g_calls.fetch_add(1, std::memory_order_relaxed) % 16 == 0)) [[likely]] {
        menu::RunOriginal(s, g_hooks[N]);
        return;
    }
    const u32 n = g_empty.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & (n - 1)) == 0) // (the 1st, 2nd, 4th, 8th ...)
        LOG_INFO("Effects", "an effect's anchor has no position: its last one is used ({} so far)", n);
    g_mem->Write<u64>(anchor + 8, g_test == 2 ? 0 : anchor + kOwnMatrix);
    menu::RunOriginal(s, g_hooks[N]);
    if (g_mem->Read<u64>(anchor + 8) == anchor + kOwnMatrix)
        g_mem->Write<u64>(anchor + 8, matrix); // (the game's own state is left as it was)
}

} // namespace

void Install(core::Memory& mem, kernel::Kernel& kernel, u64 main_base) {
    // the build these offsets come from: the first words of the functions (ldr x1/x8, [x0, #8] in three of them)
    static constexpr std::pair<u64, u32> kExpect[] = {
        {kFunctions[0], 0xf9400401}, {kFunctions[2], 0xf9400408}, {kFunctions[3], 0xf9400401}};
    for (auto [off, word] : kExpect)
        if (!mem.IsValid(main_base + off, 4) || mem.Read<u32>(main_base + off) != word) {
            LOG_WARN("Effects", "unknown game build (main+{:#x}): effect anchors not guarded", off);
            return;
        }
    g_mem = &mem;
    // debug aid: MUA3_TEST_EMPTY_ANCHOR=1 takes every 16th position asked for as missing; 2 = without the fallback
    if (const char* t = std::getenv("MUA3_TEST_EMPTY_ANCHOR"))
        g_test = std::atoi(t);
    static constexpr void (*kHosts[4])(recomp::State&) = {Anchor<0>, Anchor<1>, Anchor<2>, Anchor<3>};
    for (int i = 0; i < 4; i++) {
        g_hooks[i].pc = main_base + kFunctions[i];
        g_hooks[i].host = kHosts[i];
        kernel.Cpus().Override(g_hooks[i]);
    }
}

} // namespace hle::effects
