#include "core/memory.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#ifdef _WIN32
#include <windows.h>
#else
#include <csetjmp>
#include <sys/mman.h>
#include <unistd.h>
#include "core/cpu/direct/direct_core.h"
#endif

namespace core {

static Memory* g_tracking_memory = nullptr;
static const auto g_start = std::chrono::steady_clock::now(); // unmap times in DescribeHost

#ifndef _WIN32
// ---- host pages (Android). Guest addresses are host addresses: base_ is null.
template <typename T>
void LazyArray<T>::Reset(size_t count) {
    static_assert(std::is_trivially_destructible_v<T>);
    void* p = mmap(nullptr, count * sizeof(T), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED)
        PANIC("Failed to reserve {} MB for a page bitmap", count * sizeof(T) >> 20);
    data_ = static_cast<T*>(p); // (zero pages are valid atomics)
    count_ = count;
}
template <typename T>
LazyArray<T>::~LazyArray() {
    if (data_)
        munmap(data_, count_ * sizeof(T));
}
template class LazyArray<std::atomic<u64>>;

namespace {
// A read of guest memory that may fault (a page unmapped meanwhile): the fault handler jumps back here.
thread_local sigjmp_buf* t_probe = nullptr;

bool OnFault(std::uintptr_t address, bool write) {
    if (t_probe)
        siglongjmp(*t_probe, 1);
    return write && g_tracking_memory && g_tracking_memory->HandleWriteFault(address);
}

void HostProtect(u8* p, u64 size, int prot) {
    if (mprotect(p, size, prot) != 0)
        LOG_ERROR("Memory", "mprotect({:p}, {:#x}, {}) failed: {}", static_cast<void*>(p), size, prot, std::strerror(errno));
}
} // namespace
#else
// First write to a write-tracked page: mark it dirty, make it writable again and retry the instruction.
// Works for JIT code and host code alike (vectored handlers run before dynarmic's own fault handling).
static LONG CALLBACK WriteTrackingHandler(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !g_tracking_memory)
        return EXCEPTION_CONTINUE_SEARCH;
    if (ep->ExceptionRecord->ExceptionInformation[0] != 1) // not a write
        return EXCEPTION_CONTINUE_SEARCH;
    const auto host = static_cast<uintptr_t>(ep->ExceptionRecord->ExceptionInformation[1]);
    return g_tracking_memory->HandleWriteFault(host) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
#endif // _WIN32

Memory::Memory() {
#ifndef _WIN32
    if (sysconf(_SC_PAGESIZE) != 0x1000)
        PANIC("This device uses {} KB memory pages; this build supports 4 KB only", sysconf(_SC_PAGESIZE) >> 10);
    // One block for everything the guest can address: code, the kernel's own mappings, alias, stack and heap
    // regions, then free space the game's system library maps into by itself (it asks for the "ASLR region").
    constexpr u64 kUsed = layout::kCodeSize + layout::kKernelMapSize + layout::kAliasSize + layout::kStackSize + layout::kHeapSize;
    u8* block = nullptr;
    u64 total = 0;
    for (const u64 extra : {16ull << 30, 4ull << 30, 1ull << 30}) {
        total = kUsed + extra;
        // (the hint keeps it low on kernels with a larger address space: the bitmaps cover 512 GB)
        void* p = mmap(reinterpret_cast<void*>(0x1000000000ull), total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p != MAP_FAILED) {
            block = static_cast<u8*>(p);
            break;
        }
    }
    if (!block)
        PANIC("Failed to reserve address space for the game");
    reserve_begin_ = reinterpret_cast<u64>(block);
    reserve_end_ = reserve_begin_ + total;
    if (reserve_end_ > layout::kSpaceEnd)
        PANIC("The game's address block is at {:#x}, above what this build supports", reserve_begin_);
    layout::kCodeBase = reserve_begin_;
    layout::kKernelMapBase = layout::kCodeBase + layout::kCodeSize;
    layout::kAliasBase = layout::kKernelMapBase + layout::kKernelMapSize;
    layout::kStackBase = layout::kAliasBase + layout::kAliasSize;
    layout::kHeapBase = layout::kStackBase + layout::kStackSize;
    layout::kAslrBase = reserve_begin_;
    layout::kAslrSize = total;
    base_ = nullptr;
    page_bits_.Reset(size_t(layout::kSpaceEnd >> 12 >> 6));
    tracked_bits_.Reset(page_bits_.size());
    for (auto& d : dirty_bits_)
        d.Reset(page_bits_.size());
    g_tracking_memory = this;
    cpu::direct::SetFaultHandler(&OnFault);
#else
    base_ = static_cast<u8*>(VirtualAlloc(nullptr, layout::kSpaceEnd, MEM_RESERVE, PAGE_NOACCESS));
    if (!base_)
        PANIC("Failed to reserve {} GB of address space for the guest", layout::kSpaceEnd >> 30);
    page_bits_ = std::vector<std::atomic<u64>>(size_t(layout::kSpaceEnd >> 12 >> 6));
    tracked_bits_ = std::vector<std::atomic<u64>>(page_bits_.size());
    for (auto& d : dirty_bits_)
        d = std::vector<std::atomic<u64>>(page_bits_.size());
    g_tracking_memory = this;
    AddVectoredExceptionHandler(1, WriteTrackingHandler);
#endif
    for (auto& c : clears_) { // (calloc: a large block of zero pages, committed by the system as they are touched)
        c = static_cast<std::atomic<std::atomic<u32>*>*>(std::calloc(size_t(layout::kSpaceEnd >> 12 >> kClearBlockBits), sizeof(*c)));
        if (!c)
            PANIC("Out of memory for the page marks");
    }
    if (std::getenv("MUA3_FAULT_STATS")) {
        fault_stats_ = true;
        owner_.assign(size_t(layout::kSpaceEnd >> 12), 0);
    }
    if (const char* e = std::getenv("MUA3_HOT_PAGES"); !e || *e != '0') { // on unless MUA3_HOT_PAGES=0
        hot_mode_ = true;
#ifdef _WIN32
        hot_bits_ = std::vector<std::atomic<u64>>(page_bits_.size());
#else
        hot_bits_.Reset(page_bits_.size());
#endif
    }
#ifdef _WIN32
    LOG_INFO("Memory", "Guest address space reserved at host {:p}", (void*)base_);
#else
    LOG_INFO("Memory", "Game address block {:#x}-{:#x} ({} GB): code {:#x}, kernel map {:#x}, alias {:#x}, stack {:#x}, heap {:#x}",
             reserve_begin_, reserve_end_, (reserve_end_ - reserve_begin_) >> 30, layout::kCodeBase, layout::kKernelMapBase,
             layout::kAliasBase, layout::kStackBase, layout::kHeapBase);
#endif
}

bool Memory::HandleWriteFault(uintptr_t host_addr) {
    const uintptr_t b = reinterpret_cast<uintptr_t>(base_);
#ifdef _WIN32
    if (host_addr < b || host_addr >= b + layout::kSpaceEnd)
        return false;
#else
    if (host_addr < reserve_begin_ || host_addr >= reserve_end_)
        return false;
#endif
    const u64 page = (host_addr - b) >> 12;
    const u64 bit = 1ull << (page & 63);
    auto& tw = tracked_bits_[size_t(page >> 6)];
    // Under the tracking lock. TrackWrites sets a page's bit first and makes the page read-only afterwards, so a
    // handler running beside it could see "untracked and read-only" and give up (two threads faulting on one page
    // while the renderer tracks it again), or make a page writable just before TrackWrites protects it and then clear
    // its bit, leaving it read-only and untracked for good. Either way a plain guest write then crashed (the stage
    // sweep's memcpy write faults on heap pages in ST090 and ST110). Nothing that holds this lock touches guest
    // memory, so it can't fault here.
    std::lock_guard lk(track_mutex_);
    if (!(tw.load() & bit)) {
#ifdef _WIN32
        // Another thread may have just unprotected it; if the page is writable now, retry.
        MEMORY_BASIC_INFORMATION mbi{};
        VirtualQuery(base_ + (page << 12), &mbi, sizeof(mbi));
        if (mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_READWRITE))
            return true;
        LOG_ERROR("Memory", "write fault at guest {:#x}: page {} and not write-tracked", host_addr - b,
                  mbi.State == MEM_COMMIT ? "read-only" : "not committed");
        return false;
#else
        // Another thread may have just unprotected it: a committed page that is not tracked is writable (nothing
        // else here makes one read-only), so the write is retried. A page that keeps faulting is a real fault.
        static thread_local u64 last_page = ~0ull;
        static thread_local u32 repeats = 0;
        repeats = last_page == page ? repeats + 1 : 0;
        last_page = page;
        if (IsValid(page << 12) && repeats < 64)
            return true;
        LOG_ERROR("Memory", "write fault at guest {:#x}: page {} and not write-tracked", host_addr - b,
                  IsValid(page << 12) ? "not writable" : "not committed");
        return false;
#endif
    }
    for (auto& d : dirty_bits_)
        d[size_t(page >> 6)].fetch_or(bit);
    if (fault_stats_ || hot_mode_) {
        if (fault_stats_)
            faults_by_owner_[owner_[size_t(page)] & 7]++;
        FaultPage& f = fault_pages_[page];
        const u32 now = frame_.load(std::memory_order_relaxed);
        if (f.last_frame != now)
            f.streak = now - f.last_frame <= kHotGap ? f.streak + 1 : 1;
        f.last_frame = now;
        f.count++;
        // kHotStreak faults, each at most kHotGap frames after the last: hot. It stays writable (TrackWrites skips it)
        // and CompareHot marks it dirty when its bytes changed. (No copy yet: dirty when first compared.)
        if (hot_mode_ && f.streak >= kHotStreak && !(hot_bits_[size_t(page >> 6)].fetch_or(bit) & bit)) {
            hot_[page] = {};
            hot_promoted_++;
        }
    }
#ifdef _WIN32
    DWORD old;
    VirtualProtect(base_ + (page << 12), 0x1000, PAGE_READWRITE, &old);
#else
    HostProtect(base_ + (page << 12), 0x1000, PROT_READ | PROT_WRITE);
#endif
    tw.fetch_and(~bit);
    return true;
}

void Memory::TrackWrites(u64 addr, u64 size, u32 channel) {
    if (!size || !IsValid(addr, size))
        return;
    std::lock_guard lk(track_mutex_);
    const u64 first = addr >> 12, last = (addr + size - 1) >> 12;
    u64 run_start = 0;
    bool in_run = false;
    const u32 serial = clear_serial_[channel].load(std::memory_order_relaxed) + 1;
    bool cleared = false;
    for (u64 p = first; p <= last + 1; p++) {
        bool need = false;
        if (p <= last) {
            const u64 bit = 1ull << (p & 63);
            if (dirty_bits_[channel][size_t(p >> 6)].fetch_and(~bit) & bit) { // used up: noted for the page's others
                auto& slot = clears_[channel][size_t(p >> kClearBlockBits)];
                std::atomic<u32>* block = slot.load(std::memory_order_relaxed);
                if (!block && (block = static_cast<std::atomic<u32>*>(std::calloc(size_t(1) << kClearBlockBits, sizeof(*block)))))
                    slot.store(block, std::memory_order_release);
                if (block)
                    block[p & ((1u << kClearBlockBits) - 1)].store(serial, std::memory_order_relaxed);
                cleared = true;
            }
            if (hot_mode_ && (hot_bits_[size_t(p >> 6)].load(std::memory_order_relaxed) & bit))
                need = false; // hot: left writable, SubmitTick compares it
            else
                need = !(tracked_bits_[size_t(p >> 6)].fetch_or(bit) & bit);
            if (fault_stats_)
                owner_[size_t(p)] |= u8(1u << channel);
        }
        if (need && !in_run) {
            run_start = p;
            in_run = true;
        } else if (!need && in_run) {
#ifdef _WIN32
            DWORD old;
            VirtualProtect(base_ + (run_start << 12), (p - run_start) << 12, PAGE_READONLY, &old);
#else
            HostProtect(base_ + (run_start << 12), (p - run_start) << 12, PROT_READ);
#endif
            in_run = false;
        }
    }
    if (cleared)
        clear_serial_[channel].store(serial, std::memory_order_release);
}

bool Memory::ConsumeDirty(u64 addr, u64 size, u32 channel, u32 seen) {
    if (!size)
        return false;
    // 64 pages per word: mask the first and last words of the range.
    const u64 first = addr >> 12, last = (addr + size - 1) >> 12;
    for (u64 w = first >> 6; w <= last >> 6; w++) {
        u64 mask = ~0ull;
        if (w == first >> 6)
            mask &= ~0ull << (first & 63);
        if (w == last >> 6)
            mask &= ~0ull >> (63 - (last & 63));
        if (hot_mode_ && (hot_bits_[size_t(w)].load(std::memory_order_relaxed) & mask))
            CompareHot(std::max(first, w << 6), std::min(last, (w << 6) + 63));
        if (dirty_bits_[channel][size_t(w)].load(std::memory_order_relaxed) & mask)
            return true;
    }
    if (seen >= clear_serial_[channel].load(std::memory_order_acquire))
        return false;
    for (u64 p = first; p <= last;) {
        const u64 end = std::min(last + 1, ((p >> kClearBlockBits) + 1) << kClearBlockBits);
        if (const std::atomic<u32>* block = clears_[channel][size_t(p >> kClearBlockBits)].load(std::memory_order_acquire))
            for (u64 q = p; q < end; q++)
                if (block[q & ((1u << kClearBlockBits) - 1)].load(std::memory_order_relaxed) > seen)
                    return true;
        p = end;
    }
    return false;
}

// Compares a hot page with its copy and refreshes the copy: true if the bytes changed. Under SEH: the guest may have
// unmapped the page (then: unchanged, and the copy is dropped).
#ifndef _WIN32
static bool __attribute__((noinline)) HotPageChanged(const u8* page, u8* copy, bool have_copy, bool& unmapped) {
    sigjmp_buf probe;
    if (sigsetjmp(probe, 1) != 0) { // the fault handler came back here
        t_probe = nullptr;
        unmapped = true;
        return false;
    }
    t_probe = &probe;
    const bool same = have_copy && std::memcmp(page, copy, 0x1000) == 0;
    if (!same)
        std::memcpy(copy, page, 0x1000);
    t_probe = nullptr;
    return !same;
}
#else
static bool __declspec(noinline) HotPageChanged(const u8* page, u8* copy, bool have_copy, bool& unmapped) {
    __try {
        if (have_copy && std::memcmp(page, copy, 0x1000) == 0)
            return false;
        std::memcpy(copy, page, 0x1000);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                 : EXCEPTION_CONTINUE_SEARCH) {
        unmapped = true;
        return false;
    }
}
#endif

void Memory::SubmitTick() {
    if (hot_mode_)
        submit_epoch_.fetch_add(1, std::memory_order_relaxed);
}

void Memory::CompareHot(u64 first, u64 last) {
    const u64 epoch = submit_epoch_.load(std::memory_order_relaxed);
    std::lock_guard lk(track_mutex_);
    for (u64 p = first; p <= last; p++) {
        const u64 bit = 1ull << (p & 63);
        if (!(hot_bits_[size_t(p >> 6)].load(std::memory_order_relaxed) & bit))
            continue;
        auto it = hot_.find(p);
        if (it == hot_.end() || it->second.epoch == epoch)
            continue;
        HotPage& h = it->second;
        h.epoch = epoch;
        const bool have = !h.copy.empty();
        if (!have)
            h.copy.resize(0x1000);
        bool unmapped = false;
        if (!HotPageChanged(base_ + (p << 12), h.copy.data(), have, unmapped)) {
            if (unmapped)
                h.copy.clear();
            else
                hot_same_++;
            continue;
        }
        hot_changed_++;
        for (auto& d : dirty_bits_)
            d[size_t(p >> 6)].fetch_or(bit);
    }
}

void Memory::NoteHostWrite(u64 addr, u64 size) {
    if (!hot_mode_ || !size)
        return;
    for (u64 p = addr >> 12, e = (addr + size - 1) >> 12; p <= e; p++) {
        const u64 bit = 1ull << (p & 63);
        if (hot_bits_[size_t(p >> 6)].load(std::memory_order_relaxed) & bit)
            for (auto& d : dirty_bits_)
                d[size_t(p >> 6)].fetch_or(bit);
    }
}

void Memory::FrameTick() {
    const u32 frame = frame_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hot_mode_ && frame % kHotProbeFrames == 0) {
        // Back to plain tracking, all of them: dirty now, so their consumers track them again; a page still written
        // every frame faults once more and is hot again (its streak is kept one short of kHotStreak).
        std::lock_guard lk(track_mutex_);
        for (const auto& [page, h] : hot_) {
            const u64 w = page >> 6, bit = 1ull << (page & 63);
            hot_bits_[size_t(w)].fetch_and(~bit);
            for (auto& d : dirty_bits_)
                d[size_t(w)].fetch_or(bit);
            FaultPage& f = fault_pages_[page];
            f.last_frame = frame, f.streak = kHotStreak - 1;
        }
        hot_demoted_ += hot_.size();
        hot_.clear();
    }
    if (frame % 300)
        return;
    std::lock_guard lk(track_mutex_);
    if (hot_mode_)
        LOG_INFO("Memory", "hot pages: {} now; a frame: {:.1f} changed, {:.1f} unchanged when compared, {:.2f} "
                           "made hot, {:.2f} probed", hot_.size(), hot_changed_ / 300.0, hot_same_ / 300.0,
                 hot_promoted_ / 300.0,
                 hot_demoted_ / 300.0);
    hot_changed_ = hot_same_ = hot_promoted_ = hot_demoted_ = 0;
    if (!fault_stats_) {
        for (auto it = fault_pages_.begin(); it != fault_pages_.end();)
            it = frame - it->second.last_frame > kHotGap ? fault_pages_.erase(it) : std::next(it);
        return;
    }
    u64 faults = 0, hot = 0, hot_faults = 0;
    std::vector<std::pair<u32, u64>> top; // faults, page
    for (auto& [page, f] : fault_pages_) {
        faults += f.count;
        if (f.streak >= kHotStreak && frame - f.last_frame <= kHotGap)
            hot++, hot_faults += f.count;
        top.push_back({f.count, page});
    }
    std::sort(top.rbegin(), top.rend());
    std::string tops;
    for (size_t i = 0; i < top.size() && i < 10; i++)
        tops += fmt::format(" {:#x}:{}({})", top[i].second << 12, top[i].first, owner_[size_t(top[i].second)] & 7);
    // owner mask: 1 textures, 2 compute buffers, 4 index/vertex buffers
    std::string owners;
    for (int m = 0; m < 8; m++)
        if (faults_by_owner_[m])
            owners += fmt::format(" {}:{:.1f}", m, faults_by_owner_[m] / 300.0);
    LOG_INFO("Memory", "write faults: {:.1f} a frame on {} pages; by owner mask (1 tex, 2 compute, 4 geometry), a "
                       "frame:{}; pages hot by the rule (6+ faults at most 4 frames apart): {} ({:.1f} faults a "
                       "frame); top (faults, owner):{}",
             faults / 300.0, fault_pages_.size(), owners, hot, hot_faults / 300.0, tops);
    // keep the streaks of pages still faulting; the window's counts start again
    for (auto it = fault_pages_.begin(); it != fault_pages_.end();)
        if (frame - it->second.last_frame > kHotGap)
            it = fault_pages_.erase(it);
        else
            it->second.count = 0, ++it;
    for (auto& n : faults_by_owner_)
        n = 0;
}

void Memory::MarkPages(u64 addr, u64 size, bool committed) {
    for (u64 p = addr >> 12, e = (addr + size + 0xFFF) >> 12; p < e; p++) {
        const u64 bit = 1ull << (p & 63);
        if (committed)
            page_bits_[size_t(p >> 6)].fetch_or(bit);
        else
            page_bits_[size_t(p >> 6)].fetch_and(~bit);
    }
}

std::string Memory::DescribeHost(uintptr_t host) const {
    const uintptr_t b = reinterpret_cast<uintptr_t>(base_);
#ifdef _WIN32
    if (host < b || host >= b + layout::kSpaceEnd)
        return {};
#else
    if (host < reserve_begin_ || host >= reserve_end_)
        return {};
#endif
    const u64 g = host - b;
    const char* region = g >= layout::kKernelMapBase                                      ? "kernel map"
                         : g >= layout::kStackBase                                        ? "stack"
                         : g >= layout::kHeapBase                                         ? "heap"
                         : g >= layout::kAliasBase                                        ? "alias"
                         : g >= layout::kCodeBase                                         ? "code"
                                                                                          : "below code";
    std::string s = fmt::format("guest address {:#x} ({} region), page {}", g, region,
                                IsValid(g) ? "committed" : "not committed");
    // The VMA covering it (read without the lock: the process is going down).
    auto it = vmas_.upper_bound(g);
    if (it != vmas_.begin()) {
        --it;
        if (it->first + it->second.size > g)
            s += fmt::format("; in region {:#x}+{:#x} state {:#x}", it->first, it->second.size, it->second.state);
        else
            s += fmt::format("; free, after region {:#x}+{:#x}", it->first, it->second.size);
    }
    const u32 n = std::min<u32>(unmap_next_.load(), kUnmapRing);
    for (u32 k = 0; k < n; k++) {
        const UnmapRecord& u = unmaps_[(unmap_next_.load() - 1 - k) % kUnmapRing];
        if (g + 0x100000 >= u.addr && g < u.addr + u.size + 0x100000)
            s += fmt::format("; unmapped {:#x}+{:#x} at {:.3f} s", u.addr, u.size, double(u.ms) / 1000.0);
    }
    return s;
}

Memory::~Memory() {
#ifdef _WIN32
    if (base_)
        VirtualFree(base_, 0, MEM_RELEASE);
#else
    if (reserve_begin_)
        munmap(reinterpret_cast<void*>(reserve_begin_), reserve_end_ - reserve_begin_);
#endif
}

bool Memory::IsValid(u64 addr, u64 size) const {
    if (addr >= layout::kSpaceEnd || addr + size > layout::kSpaceEnd || addr + size < addr || !size)
        return size == 0 && addr < layout::kSpaceEnd;
    for (u64 p = addr >> 12, e = (addr + size - 1) >> 12; p <= e; p++)
        if (!(page_bits_[size_t(p >> 6)].load(std::memory_order_relaxed) & (1ull << (p & 63))))
            return false;
    return true;
}

std::string Memory::ReadString(u64 addr, size_t max) const {
    std::string s;
    if (!IsValid(addr))
        return s;
    for (size_t i = 0; i < max; i++) {
        const char c = char(base_[addr + i]);
        if (!c)
            break;
        s.push_back(c);
    }
    return s;
}

void Memory::SplitAt(u64 addr) {
    auto it = vmas_.upper_bound(addr);
    if (it == vmas_.begin())
        return;
    --it;
    const u64 start = it->first;
    if (start == addr || start + it->second.size <= addr)
        return;
    Vma tail = it->second;
    tail.size = start + it->second.size - addr;
    it->second.size = addr - start;
    vmas_.emplace(addr, tail);
}

void Memory::Insert(u64 addr, u64 size, u32 state, u32 perm, u32 attr) {
    SplitAt(addr);
    SplitAt(addr + size);
    vmas_.erase(vmas_.lower_bound(addr), vmas_.lower_bound(addr + size));
    if (state != MS_Free)
        vmas_.emplace(addr, Vma{size, state, perm, attr});
}

bool Memory::Map(u64 addr, u64 size, u32 state, u32 perm) {
    std::lock_guard lk(vma_mutex_);
    if (!size)
        return true;
    if (addr + size > layout::kSpaceEnd || (addr & 0xFFF) || (size & 0xFFF))
        return false;
#ifdef _WIN32
    if (!VirtualAlloc(base_ + addr, size, MEM_COMMIT, PAGE_READWRITE)) {
        LOG_ERROR("Memory", "Commit failed at {:#x} size {:#x} (err {})", addr, size, GetLastError());
        return false;
    }
#else
    // (inside the block only: anything else belongs to the host process. Pages there read as zero until written:
    // fresh, or dropped by Unmap.)
    if (addr < reserve_begin_ || addr + size > reserve_end_ || mprotect(base_ + addr, size, PROT_READ | PROT_WRITE) != 0) {
        LOG_ERROR("Memory", "Commit failed at {:#x} size {:#x} ({})", addr, size,
                  addr < reserve_begin_ || addr + size > reserve_end_ ? "outside the game's block" : std::strerror(errno));
        return false;
    }
#endif
    Insert(addr, size, state, perm, 0);
    MarkPages(addr, size, true);
    used_ += size;
    return true;
}

bool Memory::Unmap(u64 addr, u64 size) {
    std::lock_guard lk(vma_mutex_);
    if (!size)
        return true;
    MarkPages(addr, size, false);
    {
        const u64 ms = u64(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_start).count());
        unmaps_[unmap_next_++ % kUnmapRing] = {addr, size, ms};
    }
    for (u64 p = addr >> 12, e = (addr + size + 0xFFF) >> 12; p < e; p++) {
        const u64 bit = 1ull << (p & 63);
        tracked_bits_[size_t(p >> 6)].fetch_and(~bit);
        for (auto& d : dirty_bits_)
            d[size_t(p >> 6)].fetch_and(~bit);
    }
#ifdef _WIN32
    VirtualFree(base_ + addr, size, MEM_DECOMMIT);
#else
    if (addr >= reserve_begin_ && addr + size <= reserve_end_) // (drops the pages and makes the range inaccessible)
        mmap(base_ + addr, common::AlignUp(size, 0x1000), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
#endif
    Insert(addr, size, MS_Free, MP_None, 0);
    used_ = used_ > size ? used_ - size : 0;
    return true;
}

void Memory::SetState(u64 addr, u64 size, u32 state, u32 perm) {
    std::lock_guard lk(vma_mutex_);
    Insert(addr, size, state, perm, 0);
#ifndef _WIN32
    // Code runs where it is. It stays writable: the loader patches it, and hooks do later.
    if ((perm & MP_X) && addr >= reserve_begin_ && addr + size <= reserve_end_)
        HostProtect(base_ + addr, common::AlignUp(size, 0x1000), PROT_READ | PROT_WRITE | PROT_EXEC);
#endif
}

void Memory::SetPerm(u64 addr, u64 size, u32 perm) {
    std::lock_guard lk(vma_mutex_);
#ifndef _WIN32
    if ((perm & MP_X) && addr >= reserve_begin_ && addr + size <= reserve_end_)
        HostProtect(base_ + addr, common::AlignUp(size, 0x1000), PROT_READ | PROT_WRITE | PROT_EXEC);
#endif
    SplitAt(addr);
    SplitAt(addr + size);
    for (auto it = vmas_.lower_bound(addr); it != vmas_.end() && it->first < addr + size; ++it)
        it->second.perm = perm;
}

void Memory::SetAttr(u64 addr, u64 size, u32 mask, u32 value) {
    std::lock_guard lk(vma_mutex_);
    SplitAt(addr);
    SplitAt(addr + size);
    for (auto it = vmas_.lower_bound(addr); it != vmas_.end() && it->first < addr + size; ++it)
        it->second.attr = (it->second.attr & ~mask) | (value & mask);
}

MemoryInfo Memory::Query(u64 addr) {
    std::lock_guard lk(vma_mutex_);
    MemoryInfo mi{};
    if (addr >= layout::kSpaceEnd) {
        mi.addr = layout::kSpaceEnd;
        mi.size = 0ull - layout::kSpaceEnd;
        mi.state = MS_Inaccessible;
        return mi;
    }
    auto it = vmas_.upper_bound(addr);
    if (it != vmas_.begin()) {
        auto prev = std::prev(it);
        if (prev->first + prev->second.size > addr) {
            mi.addr = prev->first;
            mi.size = prev->second.size;
            mi.state = prev->second.state;
            mi.perm = prev->second.perm;
            mi.attr = prev->second.attr;
            // Merge adjacent identical regions, like the kernel does.
            for (auto n = it; n != vmas_.end() && n->first == mi.addr + mi.size && n->second.state == mi.state &&
                              n->second.perm == mi.perm && n->second.attr == mi.attr;
                 ++n)
                mi.size += n->second.size;
            return mi;
        }
    }
    // Free gap
    u64 start = 0;
    if (it != vmas_.begin()) {
        auto prev = std::prev(it);
        start = prev->first + prev->second.size;
    }
    const u64 end = it == vmas_.end() ? layout::kSpaceEnd : it->first;
    mi.addr = start;
    mi.size = end - start;
    mi.state = MS_Free;
    return mi;
}

u64 Memory::FindFree(u64 region, u64 region_size, u64 size, u64 align) {
    std::lock_guard lk(vma_mutex_);
    u64 addr = common::AlignUp(region, align);
#if defined(__ANDROID__)
    if (region == layout::kKernelMapBase) // (callers ask for the console's 64 GB window)
        region_size = std::min(region_size, layout::kKernelMapSize);
#endif
    const u64 end = region + region_size;
    while (addr + size <= end) {
        auto it = vmas_.upper_bound(addr);
        if (it != vmas_.begin()) {
            auto prev = std::prev(it);
            if (prev->first + prev->second.size > addr) {
                addr = common::AlignUp(prev->first + prev->second.size, align);
                continue;
            }
        }
        if (it == vmas_.end() || it->first >= addr + size)
            return addr;
        addr = common::AlignUp(it->first + it->second.size, align);
    }
    return 0;
}

bool Memory::SetHeapSize(u64 size) {
    std::lock_guard lk(vma_mutex_);
    if (size > layout::kHeapSize)
        return false;
    if (size > heap_size_) {
        if (!Map(layout::kHeapBase + heap_size_, size - heap_size_, MS_Normal, MP_RW))
            return false;
    } else if (size < heap_size_) {
        Unmap(layout::kHeapBase + size, heap_size_ - size);
    }
    heap_size_ = size;
    return true;
}

} // namespace core
