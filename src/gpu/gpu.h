#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "common/common.h"
#include "gpu/draw_state.h"

namespace core {
class Memory;
}

namespace gpu {

constexpr u32 kNumSyncpoints = 192;

class Renderer;

// GPU virtual address space (one per nvhost-as-gpu fd; MUA3 uses a single one).
class AddressSpace {
public:
    void Map(u64 gpu_va, u64 cpu_va, u64 size);
    void Unmap(u64 gpu_va, u64 size);
    u64 Allocate(u64 size, u64 align);
    void Reserve(u64 gpu_va, u64 size);
    // Returns the CPU address for `gpu_va`, or 0 if unmapped.
    u64 Translate(u64 gpu_va) const;
    // Like Translate, also returning how many bytes stay contiguous in the same mapping.
    u64 TranslateRun(u64 gpu_va, u64& run) const;

private:
    struct Mapping {
        u64 size;
        u64 cpu_va;
    };
    mutable std::mutex mutex_;
    std::map<u64, Mapping> maps_;
    std::atomic<u64> generation_{1}; // bumped on every Map/Unmap: invalidates the per-thread lookup caches
    u64 next_ = 0x0400000000ull;
};

struct PresentInfo {
    u64 cpu_addr = 0;
    u32 width = 0, height = 0, stride = 0, format = 0;
};

class Gpu {
public:
    explicit Gpu(core::Memory& mem);
    ~Gpu();

    core::Memory& Mem() { return mem_; }
    AddressSpace& As() { return as_; }
    // What the host NVN encoder (gpu/nvn_encoder.cpp) has set; the renderer draws from it. GPU thread.
    DrawState& State() { return state_; }

    // Host-backed GPU memory at [kHostBase, kHostBase + kHostSize): constant buffers the native replay builds itself
    // (driver constants, texture handles). Reads and writes through the helpers below reach it like mapped memory.
    static constexpr u64 kHostBase = 0xFF00000000ull, kHostSize = 0x4000000;
    u8* HostMem() { return host_mem_.get(); }

    void SetRenderer(Renderer* r);
    // Native handle of the GPU command thread (profiling).
    void* NativeThread() { return (void*)thread_.native_handle(); }
    Renderer* GetRenderer() const { return renderer_; }

    // ---- syncpoints
    u32 SyncpointValue(u32 id) const { return id < kNumSyncpoints ? syncpoints_[id].load() : 0; }
    u32 SyncpointMax(u32 id) const { return id < kNumSyncpoints ? syncpoint_max_[id].load() : 0; }
    // Reserves `count` increments on `id` (done when the GPU thread reaches them) and returns the target value.
    u32 ReserveSyncpoint(u32 id, u32 count);
    void IncrementSyncpoint(u32 id, u32 count = 1); // immediate (host-side) increment
    // Waits until syncpoint `id` reaches `value`. timeout_us < 0 waits forever. Returns false on timeout.
    bool WaitSyncpoint(u32 id, u32 value, s64 timeout_us);

    // ---- submission (any thread). Work runs in order on the GPU thread.
    // A GPFIFO submission from the NVN driver (only its channel setup at boot: the host encoder renders everything).
    // There is no command-stream emulation: the pushbuffer is not executed, only the fence it would have reached is
    // completed, in order with the host's work.
    void CompleteFence(u32 syncpt_id, u32 target);
    void QueuePresent(const PresentInfo& p);
    // Runs `fn` on the GPU thread, in order with the command submissions (native NVN replay).
    void SubmitHost(std::function<void()> fn);
    // DMA copy engine LAUNCH (0xB0B5 method 0xC0) with its registers; GPU thread.
    void RunDma(const u32* regs, u32 launch);
    void WaitIdle();
    void* NativeThreadHandle() { return (void*)thread_.native_handle(); }

    // Called on the GPU thread after a frame has been presented (for stats / UI).
    std::function<void(const PresentInfo&)> on_present;

    // ---- helpers used by engines (GPU thread)
    bool ReadGpu(u64 gpu_va, void* dst, size_t size);
    // Reads up to `size` bytes, stopping at the first unmapped page; returns the number of bytes read.
    size_t ReadGpuPartial(u64 gpu_va, void* dst, size_t size);
    bool WriteGpu(u64 gpu_va, const void* src, size_t size);
    // Host pointer for a GPU range if it is mapped contiguously to valid guest memory, else null.
    u8* GpuPtr(u64 gpu_va, size_t size);
    u64 NowNs() const;
    // GPU timestamps the game reads back (counter reports). The game times its GPU frame with them and lowers its
    // render resolution when that looks slow; the host renders a frame far faster than the Switch, so it reports a
    // clock that advances 1 us per report (dynamic resolution then stays at full size).
    u64 GpuTimestamp() {
        static std::atomic<u64> ts{0};
        return ts.fetch_add(1000) + 1000;
    }

    std::atomic<u64> submits{0}, methods{0}, draws{0}, presents{0};
    // Advances whenever guest memory a submit reads may change under it: a submit starting, a GPU-side write (WriteGpu,
    // DMA), a fence completing. Data checked at one value is unchanged while it holds (the game does not rewrite what
    // a submit in flight reads).
    u64 MemEpoch() const { return mem_epoch_.load(std::memory_order_relaxed); }
    void BumpMemEpoch() { mem_epoch_.fetch_add(1, std::memory_order_relaxed); }
    std::atomic<u64> mem_epoch_{1};
    std::atomic<u64> busy_ns{0}, draw_ns{0}; // time the GPU thread spent executing commands / in Renderer::Draw

private:
    struct Job {
        enum Kind { Present, Host } kind;
        std::function<void()> host;
        PresentInfo present;
    };
    void ThreadMain();
    // Logs "GPU thread waiting N s on ..." with the thread's host stack when one job runs 5 s or more (a hang report)
    void WatchdogMain();

    core::Memory& mem_;
    AddressSpace as_;
    DrawState state_;
    std::unique_ptr<u8[]> host_mem_{new u8[kHostSize]{}};
    Renderer* renderer_ = nullptr;

    std::atomic<u32> syncpoints_[kNumSyncpoints]{};
    std::atomic<u32> syncpoint_max_[kNumSyncpoints]{};
    std::mutex sync_mutex_;
    std::condition_variable sync_cv_;

    std::mutex queue_mutex_;
    std::condition_variable queue_cv_, idle_cv_;
    std::deque<Job> queue_;
    bool busy_ = false;
    std::atomic<bool> running_{true};
    std::atomic<u64> job_start_ns_{0}; // when the running job started (0: idle)
    std::atomic<int> job_kind_{-1};
    std::atomic<u64> jobs_done_{0};
    std::thread thread_, watchdog_;
};

Gpu& G();
void Init(core::Memory& mem);

// The movie playing now (#22): CPU addresses of the VIC output planes (luma, chroma; 0 = none; the video engine's
// own addresses are another address space), set at each movie's first frame, so the texture cache can say once per
// movie and plane how the game's shader gets that plane.
void NoteMoviePlanes(u64 luma_cpu, u64 luma_size, u64 chroma_cpu, u64 chroma_size);
// The current movie's number for 10 s after it starts (its planes are watched then), else 0: callers keep the
// number they last reported per plane.
u64 MovieWatch();
// 1 luma, 2 chroma, 0 neither: the plane a CPU address lies in.
int MoviePlaneAt(u64 cpu);

} // namespace gpu
