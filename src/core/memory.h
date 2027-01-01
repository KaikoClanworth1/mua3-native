#pragma once
#include <atomic>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "common/common.h"

namespace core {

// Horizon MemoryState values (6.x).
enum MemState : u32 {
    MS_Free = 0x00000000,
    MS_Io = 0x00182001,
    MS_Static = 0x00042002,
    MS_Code = 0x00DC7E03,
    MS_CodeData = 0x03FEBD04,
    MS_Normal = 0x037EBD05,
    MS_Shared = 0x00402006,
    MS_Alias = 0x00482907,
    MS_AliasCode = 0x00DD7E08,
    MS_AliasCodeData = 0x03FFBD09,
    MS_Ipc = 0x005C3C0A,
    MS_Stack = 0x005C3C0B,
    MS_ThreadLocal = 0x0040200C,
    MS_Transfered = 0x015C3C0D,
    MS_SharedTransfered = 0x005C380E,
    MS_SharedCode = 0x0040380F,
    MS_Inaccessible = 0x00000010,
};

enum MemPerm : u32 { MP_None = 0, MP_R = 1, MP_W = 2, MP_X = 4, MP_RW = 3, MP_RX = 5, MP_DontCare = 0x10000000 };

struct MemoryInfo {
    u64 addr;
    u64 size;
    u32 state;
    u32 attr;
    u32 perm;
    u32 ipc_refcount;
    u32 device_refcount;
    u32 pad;
};
static_assert(sizeof(MemoryInfo) == 0x28);

#if defined(__ANDROID__)
// Android: the game's code runs directly, so guest addresses are host addresses and the regions are wherever the
// process had room. Memory's constructor reserves one block and sets these before anything reads them.
namespace layout {
constexpr u64 kSpaceBits = 39;
constexpr u64 kSpaceEnd = 1ull << kSpaceBits; // (the page bitmaps cover this much: the block must end below it)
inline u64 kCodeBase = 0, kAslrBase = 0, kAslrSize = 0, kAliasBase = 0, kHeapBase = 0, kStackBase = 0;
inline u64 kKernelMapBase = 0;
constexpr u64 kCodeSize = 0x0020000000ull;      // modules and the stub pool
constexpr u64 kKernelMapSize = 0x00E0000000ull; // TLS, stacks, shared memory picked by the "kernel"
constexpr u64 kAliasSize = 0x0100000000ull;
constexpr u64 kStackSize = 0x0080000000ull;
constexpr u64 kHeapSize = 0x0180000000ull;
constexpr u64 kTotalMemory = 0xCD500000ull;
} // namespace layout
#else
// 39-bit guest address space layout (application, no ASLR).
namespace layout {
constexpr u64 kSpaceBits = 39;
constexpr u64 kSpaceEnd = 1ull << kSpaceBits;
constexpr u64 kCodeBase = 0x0008000000ull;
constexpr u64 kAslrBase = 0x0008000000ull;
constexpr u64 kAslrSize = kSpaceEnd - kAslrBase;
constexpr u64 kAliasBase = 0x1000000000ull;
constexpr u64 kAliasSize = 0x1000000000ull;
constexpr u64 kHeapBase = 0x2000000000ull;
constexpr u64 kHeapSize = 0x0180000000ull;
constexpr u64 kStackBase = 0x3000000000ull;
constexpr u64 kStackSize = 0x0080000000ull;
constexpr u64 kKernelMapBase = 0x4000000000ull; // where the "kernel" picks addresses (TLS, shared memory)
constexpr u64 kTotalMemory = 0xCD500000ull;     // application pool
} // namespace layout
#endif

#if defined(__ANDROID__)
// A zero-filled array whose pages exist only once touched (the page bitmaps: 16 MB each, mostly never used).
template <typename T>
class LazyArray {
public:
    LazyArray() = default;
    LazyArray(const LazyArray&) = delete;
    LazyArray& operator=(const LazyArray&) = delete;
    ~LazyArray();
    void Reset(size_t count);
    T& operator[](size_t i) { return data_[i]; }
    const T& operator[](size_t i) const { return data_[i]; }
    size_t size() const { return count_; }

private:
    T* data_ = nullptr;
    size_t count_ = 0;
};
using PageBits = LazyArray<std::atomic<u64>>;
#else
using PageBits = std::vector<std::atomic<u64>>;
#endif

class Memory {
public:
    Memory();
    ~Memory();

    u8* Base() const { return base_; }
    template <typename T = u8>
    T* Ptr(u64 addr) const {
        return reinterpret_cast<T*>(base_ + addr);
    }
    bool IsValid(u64 addr, u64 size = 1) const;

    template <typename T>
    T Read(u64 addr) const {
        T v;
        std::memcpy(&v, base_ + addr, sizeof(T));
        return v;
    }
    template <typename T>
    void Write(u64 addr, const T& v) {
        std::memcpy(base_ + addr, &v, sizeof(T));
    }
    void ReadBlock(u64 addr, void* dst, size_t size) const { std::memcpy(dst, base_ + addr, size); }
    void WriteBlock(u64 addr, const void* src, size_t size) { std::memcpy(base_ + addr, src, size); }
    std::string ReadString(u64 addr, size_t max = 0x1000) const;

    // Commits host memory and records the region.
    bool Map(u64 addr, u64 size, u32 state, u32 perm);
    bool Unmap(u64 addr, u64 size);
    void SetState(u64 addr, u64 size, u32 state, u32 perm);
    void SetPerm(u64 addr, u64 size, u32 perm);
    void SetAttr(u64 addr, u64 size, u32 mask, u32 value);
    MemoryInfo Query(u64 addr);
    // Finds a free range inside [region, region+region_size).
    u64 FindFree(u64 region, u64 region_size, u64 size, u64 align = 0x1000);

    // svcSetHeapSize.
    bool SetHeapSize(u64 size);
    u64 HeapSize() const { return heap_size_; }
    u64 UsedMemory() const { return used_; }

    std::mutex& Lock() { return mutex_; }

    // Write tracking (used to invalidate host copies of guest textures written by the CPU).
    // Pages are write-protected until the first write, which marks them dirty.
    // Each consumer has its own channel of dirty bits (0: texture cache, 1: compute buffers, 2: index/vertex buffers,
    // 3: shader code), so one re-tracking a page does not hide the write from the others.
    static constexpr u32 kDirtyChannels = 4;
    void TrackWrites(u64 addr, u64 size, u32 channel = 0);
    // True if any page in the range was written since it was last tracked on this channel. The mark is one per page and
    // channel, and tracking uses it up: of two buffers on one page, the first to look hid the write from the second
    // (GitHub #24: the credits' lines kept the text of older ones). A caller that keeps a copy therefore passes `seen`,
    // ClearSerial() as it was right after its own TrackWrites: marks used up by others since then count too.
    bool ConsumeDirty(u64 addr, u64 size, u32 channel = 0, u32 seen = ~0u);
    u32 ClearSerial(u32 channel = 0) const { return clear_serial_[channel].load(std::memory_order_acquire); }
    bool HandleWriteFault(uintptr_t host_addr);
    // Once per presented frame (GPU thread): MUA3_FAULT_STATS=1 logs the write faults every 300 frames.
    void FrameTick();
    // Hot pages (on; MUA3_HOT_PAGES=0 turns them off): a tracked page the guest keeps writing (kHotStreak faults,
    // each at most kHotGap frames apart) stops being write-protected (each write was a fault, and tracking it again
    // a VirtualProtect). The first ConsumeDirty that covers a hot page after a GPU submit compares the page with a
    // copy, and a page whose bytes changed is dirty on all channels: consumers see a dirty page only when its bytes
    // changed. Every kHotProbeFrames frames they all go back to plain tracking. SubmitTick: at each GPU submit (guest
    // writes made before it are compared for).
    void SubmitTick();
    // Host code on the GPU thread wrote guest memory (DMA, copy-backs): hot pages in the range are dirty at once,
    // as a fault would have made them.
    void NoteHostWrite(u64 addr, u64 size);
    // For a crash at host address `host`: the guest address, its region and the recent unmaps near it (empty when
    // `host` is outside the guest space). Takes no locks: it runs in the crash handler.
    std::string DescribeHost(uintptr_t host) const;

private:
    struct Vma {
        u64 size;
        u32 state;
        u32 perm;
        u32 attr;
    };
    void SplitAt(u64 addr);
    void Insert(u64 addr, u64 size, u32 state, u32 perm, u32 attr);

    void MarkPages(u64 addr, u64 size, bool committed);

    u8* base_ = nullptr;
    PageBits page_bits_; // 1 bit per committed 4 KiB page
    PageBits tracked_bits_, dirty_bits_[kDirtyChannels];
#if defined(__ANDROID__)
    u64 reserve_begin_ = 0, reserve_end_ = 0; // the one block every guest address is in
#endif
    // Per page and channel: the serial of the TrackWrites that last used its mark up, in blocks made when first needed.
    static constexpr u32 kClearBlockBits = 10; // pages a block
    std::atomic<std::atomic<u32>*>* clears_[kDirtyChannels]{};
    std::atomic<u32> clear_serial_[kDirtyChannels]{};
    std::mutex track_mutex_;
    // Write-fault statistics (MUA3_FAULT_STATS=1, under track_mutex_): which channels tracked each page (bit per
    // channel), and per faulting page its last fault frame, consecutive-frame streak and faults in the window.
    struct FaultPage {
        u32 last_frame = 0, streak = 0, count = 0;
    };
    bool fault_stats_ = false;
    std::vector<u8> owner_;
    std::unordered_map<u64, FaultPage> fault_pages_;
    u64 faults_by_owner_[8]{};
    std::atomic<u32> frame_{1};
    // hot: kHotStreak faults in a row, each at most kHotGap frames after the last (the game rewrites some textures
    // every 3rd frame: three buffers in turn)
    static constexpr u32 kHotStreak = 6, kHotGap = 4, kHotProbeFrames = 256;
    struct HotPage {
        std::vector<u8> copy; // its bytes when last compared (empty: none yet)
        u64 epoch = 0;        // the submit it was last compared in
    };
    bool hot_mode_ = false;
    PageBits hot_bits_;
    std::unordered_map<u64, HotPage> hot_; // by page
    std::atomic<u64> submit_epoch_{1};
    void CompareHot(u64 first, u64 last); // the hot pages in [first, last] not yet compared in this submit
    u64 hot_changed_ = 0, hot_same_ = 0, hot_promoted_ = 0, hot_demoted_ = 0;
    std::map<u64, Vma> vmas_; // non-free regions only
    u64 heap_size_ = 0;
    u64 used_ = 0;
    std::recursive_mutex vma_mutex_;
    std::mutex mutex_;
    // The last unmaps (address, size, milliseconds since start), for DescribeHost.
    struct UnmapRecord {
        u64 addr, size, ms;
    };
    static constexpr u32 kUnmapRing = 256;
    UnmapRecord unmaps_[kUnmapRing]{};
    std::atomic<u32> unmap_next_{0};
};

} // namespace core
