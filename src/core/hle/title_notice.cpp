// A mod that adds heroes (Slot Expansion) opens the game's "new hero" notice on the title screen by itself. It asks the
// game whether that notice is busy, but not whether the game's text window is open ("In version 1.0.1 ..."), and then
// the title screen hangs: the text stays and ignores every button.
//
// Each window has a word of "input off" bits (+0x50). Opening the text window sets bit 3 in all the others. Opening the
// notice sets its own word aside and clears it; closing it writes that word into the TEXT window. So a notice opened
// while the text is up leaves bit 3 in the text window itself, for good.
//
// Here "is the notice busy?" also says yes while bit 3 is set in the notice's window (only the text window sets it).
// The mod asks again at every frame, so its notice comes right after the text is closed.
//
// Nothing is hooked unless a mod has changed the title screen's update. And the hook is not a `direct` one: the game's own
// two calls of the function do not pass through it, only calls from the mods' code do.
#include "core/hle/title_notice.h"

#include <cstdlib>

#include "core/hle/menu_guest.h"
#include "core/kernel/kernel.h"
#include "core/memory.h"

namespace hle::title_notice {
namespace {

constexpr u64 kTitleUpdate = 0x42a9d4;          // where a mod hooks in: ldr w8, [x21, #0x44]
constexpr u32 kTitleUpdateWord = 0xb94046a8;
constexpr u64 kNoticeBusy = 0x6a2b60;           // () -> 1 while a hero notice is up; adrp x8, main+0x2187000
constexpr u64 kWindowsPtr = 0x2187dc0;          // -> -> the table of windows
constexpr u64 kNoticeWindow = 0xc0, kInputOff = 0x50, kOffByText = 8;

core::Memory* g_mem = nullptr;
u64 g_main = 0;
cpu::FunctionOverride g_hook;
bool g_waiting = false; // (the title screen runs on one thread)

bool TextWindowOpen() {
    const u64 p = g_mem->Read<u64>(g_main + kWindowsPtr);
    const u64 windows = p ? g_mem->Read<u64>(p) : 0;
    const u64 notice = windows ? g_mem->Read<u64>(windows + kNoticeWindow) : 0;
    return notice && (g_mem->Read<u64>(notice + kInputOff) & kOffByText);
}

void NoticeBusy(recomp::State& s) {
    const bool wait = TextWindowOpen();
    if (wait != g_waiting) {
        g_waiting = wait;
        if (wait)
            LOG_INFO("Mods", "title screen: a mod's new hero notice waits until the game's message is closed");
        else
            LOG_INFO("Mods", "title screen: the game's message is closed, new hero notices may come");
    }
    if (wait)
        menu::GuestReturn(s, 1);
    else
        menu::RunOriginal(s, g_hook);
}

} // namespace

void Install(core::Memory& mem, kernel::Kernel& kernel, u64 main_base) {
    if (!mem.IsValid(main_base + kTitleUpdate, 4) || mem.Read<u32>(main_base + kTitleUpdate) == kTitleUpdateWord)
        return; // no mod there
    if ((mem.Read<u32>(main_base + kNoticeBusy) & 0x9f00001f) != 0x90000008 ||
        mem.Read<u32>(main_base + kNoticeBusy + 4) != 0xf946e108) { // ldr x8, [x8, #0xdc0]
        LOG_WARN("Mods", "title screen: unknown code at main+{:#x}, new hero notices are not guarded", kNoticeBusy);
        return;
    }
    if (const char* off = std::getenv("MUA3_TEST_NO_NOTICE_GUARD"); off && *off == '1') {
        LOG_INFO("Mods", "title screen: new hero notices are not guarded (MUA3_TEST_NO_NOTICE_GUARD)");
        return;
    }
    g_mem = &mem;
    g_main = main_base;
    g_hook.pc = main_base + kNoticeBusy;
    g_hook.host = &NoticeBusy;
    kernel.Cpus().Override(g_hook);
    LOG_INFO("Mods", "title screen: a mod adds new hero notices, they wait for the game's messages");
}

} // namespace hle::title_notice
