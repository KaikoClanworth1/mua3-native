#include "core/hle/nvn/nvn_hle.h"

#include "core/hle/frame_limit.h"

#include <algorithm>
#ifndef _WIN32
#include <windows.h> // (src/android/compat: the few Win32 calls below)
#endif
#include <intrin.h>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <thread>
#include <bit>
#include <set>
#include <tuple>
#include <fstream>
#include <atomic>
#include <cstdlib>
#ifndef _WIN32
#include "core/cpu/direct/direct_core.h"
#include <dirent.h>
#include <cstdio>
#include <map>
#include <vector>
#include <time.h>
#endif
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "common/common.h"
#include "common/profiler.h"
#include "gpu/gpu.h"
#include "gpu/shader/anticipate.h"

namespace hle::nvn {
namespace {

using recomp::State;
using recomp::s32;
using recomp::s64;
using recomp::u32;
using recomp::u64;

void Return(State& s, u64 value) {
    s.x[0] = value;
    s.pc = s.x[30];
    s.icount++; // progress for the runtime (and the native-instruction statistics)
}

// Every NVN entry point's driver implementation, by name (filled as the game resolves them).
std::mutex g_names_mutex;
struct DriverEntry {
    recomp::Fn fn;
    u64 pc; // guest entry address (recompiled functions dispatch on s.pc)
};
std::unordered_map<std::string, DriverEntry>& Driver() {
    static std::unordered_map<std::string, DriverEntry> m;
    return m;
}
DriverEntry DriverFn(const char* name) {
    std::lock_guard lk(g_names_mutex);
    auto it = Driver().find(name);
    return it == Driver().end() ? DriverEntry{} : it->second;
}

// Calls a driver function from host code with the guest calling convention; the guest registers are restored
// afterwards. Returns false if the function left recompiled code (it then has not finished).
constexpr u64 kHostReturn = 0xFFFF'FFFF'FFFF'F000ull;
bool CallDriver(State& s, const char* name, u64& result, u64 a0, u64 a1 = 0) {
    const DriverEntry fn = DriverFn(name);
    if (!fn.fn)
        return false;
    State saved;
    std::memcpy(&saved, &s, sizeof(State));
    s.x[0] = a0;
    s.x[1] = a1;
    s.x[30] = kHostReturn;
    s.pc = fn.pc;
    fn.fn(s);
    const bool ok = s.pc == kHostReturn;
    result = s.x[0];
    const u64 icount = s.icount;
    std::memcpy(&s, &saved, sizeof(State));
    s.icount = icount;
    return ok;
}
u64 Get(State& s, const char* name, u64 object) {
    u64 r = 0;
    return CallDriver(s, name, r, object) ? r : 0;
}

// ---- pure host implementations

// NVNtextureHandle nvnDeviceGetTextureHandle(const NVNdevice*, int textureID, int samplerID): the driver packs
// both pool indices (texture in bits 0-19, sampler from bit 20) with bit 32 set.
void DeviceGetTextureHandle(State& s) {
    const u32 packed = u32(s.x[1]) | (u32(s.x[2]) << 20);
    Return(s, u64(s64(s32(packed))) | 0x100000000ull);
}

// ---- observed objects (step 2 of docs/native_renderer_plan.md): the driver still does the work; after each
// object is initialized its real properties are read back through the driver's own getters, building the
// host-side model of the game's memory pools, buffers and textures that native rendering needs.

struct PoolDesc {
    u64 size = 0, cpu = 0, gpu = 0;
    u32 flags = 0;
    u64 tex_delta = ~0ull; // texture mapping vs buffer address, learned from registered descriptors (~0: unknown)
};
struct BufferDesc {
    u64 pool = 0, offset = 0, size = 0, gpu = 0;
};
struct TextureDesc {
    u64 pool = 0, offset = 0, storage = 0;
    u64 va = 0; // texture mapping address, from its descriptor once registered (0: unknown)
    u32 flags = 0;
    u32 width = 0, height = 0, depth = 0, levels = 0, format = 0, target = 0;
};
u64 TextureVa(const PoolDesc& p, const TextureDesc& d);
struct Objects {
    std::mutex mutex;
    std::unordered_map<u64, PoolDesc> pools;
    std::unordered_map<u64, BufferDesc> buffers;
    std::unordered_map<u64, TextureDesc> textures;
    // texture/sampler pool slots: the IDs packed into texture handles (nvnDeviceGetTextureHandle)
    std::unordered_map<u32, std::pair<u64, u64>> texture_ids; // id -> (texture, texture view or 0)
    std::unordered_map<u32, u64> sampler_ids;                 // id -> sampler
    std::unordered_map<u64, u64> texture_pools;               // NVNtexturePool -> descriptor GPU address
    std::unordered_map<u32, u64> learned_formats;             // NVN format -> TIC word 0 (MUA3_NVN_LEARN)
    u64 pool_bytes = 0, texture_inits = 0;
};
Objects& Obj() {
    static Objects o;
    return o;
}

enum Wrapped {
    kMemoryPoolInitialize,
    kMemoryPoolFinalize,
    kBufferInitialize,
    kBufferFinalize,
    kTextureInitialize,
    kTextureFinalize,
    kTexturePoolRegisterTexture,
    kSamplerPoolRegisterSampler,
    kTexturePoolInitialize,
    kSamplerPoolInitialize,
    // command recording (MUA3_NVN_RECORD=1)
    kCommandBufferBeginRecording,
    kCommandBufferEndRecording,
    kQueueSubmitCommands,
    kCommandBufferCallCommands,
    kCommandBufferCopyCommands,
    // queue, sync and window (host in MUA3_NVN_NATIVE: no driver submission at all)
    kQueueFenceSync,
    kSyncWait,
    kQueueWaitSync,
    kQueueFlush,
    kQueueFinish,
    kWindowBuilderSetTextures,
    kWindowInitialize,
    kWindowAcquireTexture,
    kQueuePresentTexture,
    kWrappedCount
};
std::array<recomp::Fn, kWrappedCount> g_driver{}; // the sdk driver's implementation of each wrapped function
std::array<std::string_view, kWrappedCount> g_driver_name{};
std::array<std::atomic<u64>, kWrappedCount> g_through_calls{}, g_through_ns{}; // driver time per wrapped function

// Runs the driver function; returns false if it left recompiled code mid-way (the call is then not observed).
bool Through(State& s, Wrapped w, u64& object, u64& result) {
    object = s.x[0];
    const u64 ret = s.x[30];
    const auto t0 = std::chrono::steady_clock::now();
    g_driver[w](s);
    g_through_ns[w].fetch_add(u64((std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    g_through_calls[w].fetch_add(1, std::memory_order_relaxed);
    result = s.x[0];
    return s.pc == ret;
}

void MemoryPoolInitialize(State& s) {
    u64 pool, ok;
    if (!Through(s, kMemoryPoolInitialize, pool, ok) || !(ok & 1))
        return;
    const PoolDesc d{Get(s, "nvnMemoryPoolGetSize", pool), Get(s, "nvnMemoryPoolMap", pool),
                     Get(s, "nvnMemoryPoolGetBufferAddress", pool), u32(Get(s, "nvnMemoryPoolGetFlags", pool))};
    auto& o = Obj();
    std::lock_guard lk(o.mutex);
    o.pools[pool] = d;
    o.pool_bytes += d.size;
    LOG_INFO("NVN", "memory pool {:#x}: {:#x} bytes, cpu {:#x} gpu {:#x} flags {:#x} ({} pools, {} MB)", pool, d.size,
             d.cpu, d.gpu, d.flags, o.pools.size(), o.pool_bytes >> 20);
}
void MemoryPoolFinalize(State& s) {
    u64 pool, r;
    if (!Through(s, kMemoryPoolFinalize, pool, r))
        return;
    auto& o = Obj();
    std::lock_guard lk(o.mutex);
    if (auto it = o.pools.find(pool); it != o.pools.end()) {
        o.pool_bytes -= it->second.size;
        o.pools.erase(it);
    }
}
void BufferInitialize(State& s) {
    u64 buffer, ok;
    if (!Through(s, kBufferInitialize, buffer, ok) || !(ok & 1))
        return;
    const BufferDesc d{Get(s, "nvnBufferGetMemoryPool", buffer), Get(s, "nvnBufferGetMemoryOffset", buffer),
                       Get(s, "nvnBufferGetSize", buffer), Get(s, "nvnBufferGetAddress", buffer)};
    auto& o = Obj();
    std::lock_guard lk(o.mutex);
    o.buffers[buffer] = d;
}
void BufferFinalize(State& s) {
    u64 buffer, r;
    if (!Through(s, kBufferFinalize, buffer, r))
        return;
    auto& o = Obj();
    std::lock_guard lk(o.mutex);
    o.buffers.erase(buffer);
}
std::atomic<u64> g_texture_generation{1}; // bumped by every texture Initialize/Finalize
// Per-texture generation for the registration cache: a registration is stale once its own texture was
// initialized or finalized again (other textures changing does not touch its descriptor).
struct TexGen {
    std::mutex mutex;
    std::unordered_map<u64, u64> gen;
    struct Tic {
        u64 generation = 0;
        u8 bytes[32]{};
    };
    std::unordered_map<u64, Tic> tics;       // hash of (texture, view contents) -> descriptor the driver wrote
    std::unordered_map<u64, u64> pool_base;  // texture pool -> descriptor memory (from Obj().texture_pools)
};
TexGen& TG() {
    static TexGen t;
    return t;
}
void BumpTexGen(u64 tex) {
    auto& t = TG();
    std::lock_guard lk(t.mutex);
    ++t.gen[tex];
}
u64 GetTexGen(u64 tex) {
    auto& t = TG();
    std::lock_guard lk(t.mutex);
    auto it = t.gen.find(tex);
    return it == t.gen.end() ? 0 : it->second;
}
std::atomic<u64> g_bt_heads{0}, g_bt_batched[3]{}; // BindTexture commands, and binds added to them (x, raw, heap)
std::atomic<u64> g_reg_calls{0}, g_reg_hits{0}, g_list_grows{0}, g_list_new{0}, g_list_new_big{0}; // lists ExactList allocated (>= 512 KB)
TextureDesc DescribeTexture(State& s, u64 tex) {
    TextureDesc d;
    d.pool = Get(s, "nvnTextureGetMemoryPool", tex);
    d.offset = Get(s, "nvnTextureGetMemoryOffset", tex);
    d.storage = Get(s, "nvnTextureGetStorageSize", tex);
    d.width = u32(Get(s, "nvnTextureGetWidth", tex));
    d.height = u32(Get(s, "nvnTextureGetHeight", tex));
    d.depth = u32(Get(s, "nvnTextureGetDepth", tex));
    d.levels = u32(Get(s, "nvnTextureGetLevels", tex));
    d.format = u32(Get(s, "nvnTextureGetFormat", tex));
    d.target = u32(Get(s, "nvnTextureGetTarget", tex));
    d.flags = u32(Get(s, "nvnTextureGetFlags", tex));
    // the texture mapping address (pools can be mapped several times, by memory kind)
    d.va = Get(s, "nvnTextureGetTextureAddress", tex);
    return d;
}
// Textures the Initialize wrapper did not see (render targets made before the hooks, or by unobserved code) are
// described when first bound.
void EnsureTexture(State& s, u64 tex) {
    if (!tex)
        return;
    {
        auto& o = Obj();
        std::lock_guard lk(o.mutex);
        if (o.textures.count(tex))
            return;
    }
    const TextureDesc d = DescribeTexture(s, tex);
    if (!d.width)
        return;
    auto& o = Obj();
    std::lock_guard lk(o.mutex);
    o.textures[tex] = d;
    LOG_INFO("NVN", "texture {:#x} described at bind: {}x{} format {:#x} pool {:#x}+{:#x}", tex, d.width, d.height,
             d.format, d.pool, d.offset);
}
// The texture as it is now, in kTextureSnapshotWords words (UnpackTexture), for a command being recorded.
void SnapTexture(State& s, u64 tex, u64* w) {
    EnsureTexture(s, tex);
    TextureInfo t;
    if (!tex || !QueryTexture(tex, t)) {
        w[0] = w[1] = w[2] = w[3] = 0;
        return;
    }
    w[0] = t.gpu;
    w[1] = t.width | u64(t.height) << 32;
    w[2] = t.depth | u64(t.levels) << 32;
    w[3] = t.format | u64(t.target) << 32;
}
void TextureInitialize(State& s) {
    BumpTexGen(s.x[0]); // (before the global counter: the registration fast path reads them in the other order)
    g_texture_generation.fetch_add(1, std::memory_order_release);
    u64 tex, ok;
    if (!Through(s, kTextureInitialize, tex, ok) || !(ok & 1))
        return;
    const TextureDesc d = DescribeTexture(s, tex);
    auto& o = Obj();
    std::lock_guard lk(o.mutex);
    o.textures[tex] = d;
    if (++o.texture_inits % 500 == 1)
        LOG_INFO("NVN", "texture {}x{}x{} levels {} format {:#x} target {} storage {:#x} in pool {:#x}+{:#x} "
                        "({} live textures, {} buffers, {} pools, {} texture ids, {} sampler ids)",
                 d.width, d.height, d.depth, d.levels, d.format, d.target, d.storage, d.pool, d.offset,
                 o.textures.size(), o.buffers.size(), o.pools.size(), o.texture_ids.size(), o.sampler_ids.size());
}
void TextureFinalize(State& s) {
    BumpTexGen(s.x[0]); // (before the global counter: the registration fast path reads them in the other order)
    g_texture_generation.fetch_add(1, std::memory_order_release);
    u64 tex, r;
    if (!Through(s, kTextureFinalize, tex, r))
        return;
    auto& o = Obj();
    std::lock_guard lk(o.mutex);
    o.textures.erase(tex);
}

// NVNboolean nvnTexturePoolInitialize(NVNtexturePool*, const NVNmemoryPool*, ptrdiff_t offset, int numDescriptors)
void ForgetPoolBase(u64 pool) {
    g_texture_generation.fetch_add(1, std::memory_order_release); // (drops the registration fast-path entries)
    auto& t = TG();
    std::lock_guard lk(t.mutex);
    t.pool_base.erase(pool);
}
void TexturePoolInitialize(State& s) {
    const u64 mem_pool = s.x[1], offset = s.x[2];
    u64 pool, ok;
    if (!Through(s, kTexturePoolInitialize, pool, ok) || !(ok & 1))
        return;
    auto& o = Obj();
    std::lock_guard lk(o.mutex);
    if (auto p = o.pools.find(mem_pool); p != o.pools.end()) {
        o.texture_pools[pool] = p->second.gpu + offset;
        ForgetPoolBase(pool);
        LOG_INFO("NVN", "texture pool {:#x}: descriptors at {:#x}", pool, p->second.gpu + offset);
    }
}

// NVNboolean nvnSamplerPoolInitialize(NVNsamplerPool*, const NVNmemoryPool*, ptrdiff_t offset, int numDescriptors)
void SamplerPoolInitialize(State& s) {
    const u64 mem_pool = s.x[1], offset = s.x[2];
    u64 pool, ok;
    if (!Through(s, kSamplerPoolInitialize, pool, ok) || !(ok & 1))
        return;
    auto& o = Obj();
    std::lock_guard lk(o.mutex);
    if (auto p = o.pools.find(mem_pool); p != o.pools.end()) {
        o.texture_pools[pool] = p->second.gpu + offset;
        LOG_INFO("NVN", "sampler pool {:#x}: descriptors at {:#x}", pool, p->second.gpu + offset);
    }
}

// void nvnTexturePoolRegisterTexture(const NVNtexturePool*, int id, const NVNtexture*, const NVNtextureView*):
// KTGL re-registers the textures it binds every frame (~3,200 calls per frame in ST010).
// Per-thread registration cache (TexturePoolRegisterTexture): the exact (pool, texture, view words) seen before with
// the descriptor the driver wrote for them. The lookup's compare fields share the first cache line; an entry is one
// aligned 128-byte pair of lines. `next` is the entry hit right after this one last time: KTGL registers the same
// sequence every frame, so each hit prefetches the next one's entry (a cold line was most of a hit's cost).
struct alignas(128) FastReg {
    bool valid = false;
    u64 pool = 0, words[6]{};
    u64 base = 0, global_gen = 0, tex_gen = 0;
    u8 bytes[32]{};
    FastReg* next = nullptr;
};
constexpr u32 kFastRegs = 2048;
thread_local std::unique_ptr<FastReg[]> t_fast_regs;
thread_local FastReg* t_last_reg = nullptr;
inline void RegChain(FastReg* fr) {
    if (FastReg* last = t_last_reg; last && last != fr && last->next != fr)
        last->next = fr;
    t_last_reg = fr;
    if (const FastReg* n = fr->next) {
        _mm_prefetch(reinterpret_cast<const char*>(n), _MM_HINT_T0);
        _mm_prefetch(reinterpret_cast<const char*>(n) + 64, _MM_HINT_T0);
    }
}
bool RegCacheOn() {
    static const bool on = std::getenv("MUA3_NVN_NO_REGCACHE") == nullptr;
    return on;
}
inline u64 RegKey(State& s, u64 words[6]) {
    if (const u64 view = s.x[3])
        for (u32 k = 0; k < 5; k++)
            words[1 + k] = recomp::Rd<u64>(s, view + k * 8);
    u64 key = 0xcbf29ce484222325ull;
    for (int k = 0; k < 6; k++) {
        key = (key ^ words[k]) * 0x100000001b3ull;
        key ^= key >> 29;
    }
    return key;
}
inline FastReg* RegSlot(State& s, u64 key) {
    return &t_fast_regs[(key ^ (s.x[0] * 0x9E3779B97F4A7C15ull) >> 40) & (kFastRegs - 1)];
}
__declspec(noinline) void RegisterTextureSlow(State& s);
// void nvnTexturePoolRegisterTexture(const NVNtexturePool*, int id, const NVNtexture*, const NVNtextureView*):
// the cache hit (nearly every call) in a small function of its own; anything else goes the full way.
void TexturePoolRegisterTexture(State& s) {
    if (RegCacheOn() && t_fast_regs) {
        u64 words[6] = {s.x[2], 0, 0, 0, 0, 0};
        FastReg* fr = RegSlot(s, RegKey(s, words));
        if (fr->valid && fr->pool == s.x[0] && std::memcmp(fr->words, words, sizeof(words)) == 0 &&
            fr->global_gen == g_texture_generation.load(std::memory_order_acquire) &&
            gpu::G().WriteGpu(fr->base + u64(u32(s.x[1])) * 32, fr->bytes, sizeof(fr->bytes))) {
            g_reg_calls.fetch_add(1, std::memory_order_relaxed);
            g_reg_hits.fetch_add(1, std::memory_order_relaxed);
            RegChain(fr);
            return Return(s, 0);
        }
    }
    RegisterTextureSlow(s);
}
void RegisterTextureSlow(State& s) {
    const u32 id = u32(s.x[1]);
    const u64 tex = s.x[2], view = s.x[3];
    // The descriptor the driver writes for a (texture, view) pair is the same whichever slot it goes to, and KTGL
    // registers the same pairs under fresh ids every frame (thousands a frame): once the driver has written one,
    // later registrations copy those 32 bytes into the new slot on the host. A texture initialized or finalized
    // again gets a new descriptor (its generation).
    const bool cache = RegCacheOn();
    u64 key = 0, desc_va = 0, generation = 0;
    // Per-thread fast path in front of the shared cache: the exact (pool, texture, view words) seen before with the
    // texture generation unchanged since (any texture Initialize/Finalize or pool re-initialization bumps the
    // global counter; then the texture's own generation is checked once under the lock). No lock, no map lookups.
    auto& fast_regs = t_fast_regs;
    FastReg* fr = nullptr;
    u64 words[6] = {tex, 0, 0, 0, 0, 0};
    u64 snap_gen = 0;
    auto remember = [&](const u8* bytes) {
        if (!fr || !desc_va)
            return;
        fr->pool = s.x[0];
        std::memcpy(fr->words, words, sizeof(words));
        fr->base = desc_va - u64(id) * 32;
        fr->global_gen = snap_gen;
        fr->tex_gen = generation;
        std::memcpy(fr->bytes, bytes, sizeof(fr->bytes));
        fr->valid = true;
        RegChain(fr);
    };
    if (cache) {
        g_reg_calls.fetch_add(1, std::memory_order_relaxed);
        if (view)
            for (u32 k = 0; k < 5; k++)
                words[1 + k] = recomp::Rd<u64>(s, view + k * 8);
        key = 0xcbf29ce484222325ull;
        for (u64 w : words) {
            key = (key ^ w) * 0x100000001b3ull;
            key ^= key >> 29;
        }
        if (!fast_regs)
            fast_regs.reset(new FastReg[kFastRegs]);
        fr = &fast_regs[(key ^ (s.x[0] * 0x9E3779B97F4A7C15ull) >> 40) & (kFastRegs - 1)];
        if (fr->valid && fr->pool == s.x[0] && std::memcmp(fr->words, words, sizeof(words)) == 0) {
            const u64 now_gen = g_texture_generation.load(std::memory_order_acquire);
            bool ok = fr->global_gen == now_gen;
            if (!ok && GetTexGen(tex) == fr->tex_gen) { // something else changed: this texture did not
                fr->global_gen = now_gen;
                ok = true;
            }
            if (ok && gpu::G().WriteGpu(fr->base + u64(id) * 32, fr->bytes, sizeof(fr->bytes))) {
                g_reg_hits.fetch_add(1, std::memory_order_relaxed);
                RegChain(fr);
                return Return(s, 0);
            }
            fr->valid = false;
        }
        snap_gen = g_texture_generation.load(std::memory_order_acquire); // (before this texture's generation is read)
        auto& t = TG();
        std::unique_lock lk(t.mutex);
        if (auto g = t.gen.find(tex); g != t.gen.end())
            generation = g->second;
        if (auto pb = t.pool_base.find(s.x[0]); pb != t.pool_base.end())
            desc_va = pb->second + u64(id) * 32;
        else {
            lk.unlock();
            u64 base = 0;
            {
                auto& o = Obj();
                std::lock_guard ok(o.mutex);
                if (auto tp = o.texture_pools.find(s.x[0]); tp != o.texture_pools.end())
                    base = tp->second;
            }
            lk.lock();
            if (base) {
                t.pool_base[s.x[0]] = base;
                desc_va = base + u64(id) * 32;
            }
        }
        if (desc_va)
            if (auto it = t.tics.find(key); it != t.tics.end() && it->second.generation == generation &&
                gpu::G().WriteGpu(desc_va, it->second.bytes, sizeof(it->second.bytes))) {
                g_reg_hits.fetch_add(1, std::memory_order_relaxed);
                remember(it->second.bytes);
                return Return(s, 0);
            }
    }
    u64 pool, r;
    if (!Through(s, kTexturePoolRegisterTexture, pool, r))
        return;
    if (desc_va) { // remember what the driver wrote
        TexGen::Tic d;
        d.generation = generation;
        if (gpu::G().ReadGpu(desc_va, d.bytes, sizeof(d.bytes))) {
            auto& t = TG();
            std::lock_guard lk(t.mutex);
            if (t.tics.size() > 1 << 16)
                t.tics.clear();
            t.tics[key] = d;
            remember(d.bytes);
        }
    }
    static const bool learn_va = std::getenv("MUA3_NVN_LEARN") != nullptr;
    if (!learn_va) // (the rest is diagnostics)
        return;
    auto& o = Obj();
    std::lock_guard lk(o.mutex);
    o.texture_ids[id] = {tex, view};
    // MUA3_NVN_LEARN: check the texture addresses against the descriptor the driver just wrote
    {
        // Where textures of this pool are mapped: the descriptor holds the texture's address (offset by any view's base
        // layer, so the smallest difference wins).
        if (auto t = o.textures.find(tex); t != o.textures.end())
            if (auto tp = o.texture_pools.find(pool); tp != o.texture_pools.end())
                if (auto mp = o.pools.find(t->second.pool); mp != o.pools.end()) {
                    u32 tic[3]{};
                    if (gpu::G().ReadGpu(tp->second + u64(id) * 32, tic, sizeof(tic))) {
                        const u64 va = (u64(tic[2] & 0xFFFF) << 32) | tic[1];
                        const u64 base = mp->second.gpu + t->second.offset;
                        if (va >= base) { // (learning table: which mapping each kind of texture uses)
                            static std::set<std::tuple<u64, u32, u64>> seen;
                            const u64 mult = mp->second.size ? (va - base) / mp->second.size : 0;
                            if (seen.insert({t->second.pool, t->second.flags, mult}).second)
                                LOG_INFO("NVN", "texture mapping: pool {:#x} (flags {:#x}) texture flags {:#x} format {:#x} -> + {} x pool size (+{:#x})",
                                         t->second.pool, mp->second.flags, t->second.flags, t->second.format, mult, (va - base) % std::max<u64>(mp->second.size, 1));
                        }
                        static int mismatches = 0;
                        if (va != TextureVa(mp->second, t->second) && mismatches++ < 8) // (views with a base layer differ)
                            LOG_WARN("NVN", "texture {:#x}: descriptor address {:#x}, nvnTextureGetTextureAddress {:#x}", tex, va,
                                     t->second.va);
                        if (va >= base && va - base < (1ull << 36) && va - base < mp->second.tex_delta) {
                            if (mp->second.tex_delta == ~0ull)
                                LOG_INFO("NVN", "memory pool {:#x}: textures mapped at buffer address + {:#x}", t->second.pool, va - base);
                            mp->second.tex_delta = va - base;
                        }
                    }
                }
    }
    // MUA3_NVN_LEARN: the hardware descriptor the driver just wrote, per NVN format (the renderer maps TIC formats)
    static const bool learn = std::getenv("MUA3_NVN_LEARN") != nullptr;
    if (learn) { // (KTGL always passes a view; it rarely changes the format)
        auto t = o.textures.find(tex);
        auto p = o.texture_pools.find(pool);
        if (t != o.textures.end() && p != o.texture_pools.end() && !o.learned_formats.count(t->second.format)) {
            u32 tic[8]{};
            if (gpu::G().ReadGpu(p->second + u64(id) * 32, tic, sizeof(tic))) {
                o.learned_formats[t->second.format] = tic[0];
                LOG_INFO("Learn", "nvn format {:#x} -> tic {:08x} {:08x} ({}x{})", t->second.format, tic[0], tic[1],
                         t->second.width, t->second.height);
            }
        }
    }
}
// void nvnSamplerPoolRegisterSampler(const NVNsamplerPool*, int id, const NVNsampler*)
void SamplerPoolRegisterSampler(State& s) {
    const u32 id = u32(s.x[1]);
    const u64 sampler = s.x[2];
    u64 pool, r;
    if (!Through(s, kSamplerPoolRegisterSampler, pool, r))
        return;
    auto& o = Obj();
    std::lock_guard lk(o.mutex);
    o.sampler_ids[id] = sampler;
}

// ---- command recording (step 3, observe mode): host command lists built from the game's command buffer calls,
// keyed by the command handle EndRecording returns, and summarized when the queue submits them. This is the
// stream the native D3D11 replay will execute.
// Every nvnCommandBuffer* command and every state-object setter goes through a generic wrapper (one template
// instance per resolved name) that records the call's registers before the driver runs.
// Commands are recorded directly in their replay form: `extra` holds Call/CopyCommands' nested handles,
// ProgramSetShaders' stage data pairs and SetRenderTargets' colour textures; `raw` the memory the command points at
// (read at record time); `objects` the bound state objects' setter calls as of record time.
using Command = ReplayCommand;
using CommandList = std::shared_ptr<std::vector<Command>>;
// Finished lists come back here when their last user (a replay on the GPU thread, or a newer recording under the
// same handle) drops them; recordings reuse their storage instead of allocating (and page-faulting in) megabytes
// per frame.
struct ListPool {
    std::mutex mutex;
    std::vector<std::vector<Command>> free;
};
ListPool& Pool() {
    static ListPool p;
    return p;
}
CommandList Publish(std::vector<Command>&& list) {
    return CommandList(new std::vector<Command>(std::move(list)), [](std::vector<Command>* v) {
        v->clear();
        {
            auto& p = Pool();
            std::lock_guard lk(p.mutex);
            if (p.free.size() < 64)
                p.free.push_back(std::move(*v));
        }
        delete v;
    });
}
// Storage for a published list of exactly `want` commands: a recycled list that fits without wasting more than
// half of itself, else a new one. Published lists must not carry spare capacity: the handle map keeps up to 4,096
// of them alive (one per command memory handle), and lists that inherited a recording buffer's capacity (up to
// 26k commands, ~8 MB each) held 10-20 GB of mostly empty memory in gameplay.
std::vector<Command> ExactList(size_t want) {
    std::vector<Command> v;
    {
        auto& p = Pool();
        std::lock_guard lk(p.mutex);
        size_t best = p.free.size();
        for (size_t i = 0; i < p.free.size(); i++) {
            const size_t c = p.free[i].capacity();
            if (c >= want && c <= want * 2 + 16 && (best == p.free.size() || c < p.free[best].capacity()))
                best = i;
        }
        if (best < p.free.size()) {
            v = std::move(p.free[best]);
            p.free[best] = std::move(p.free.back());
            p.free.pop_back();
        }
    }
    if (v.capacity() < want) {
        v.reserve(want);
        g_list_new.fetch_add(1, std::memory_order_relaxed);
        if (want * sizeof(Command) >= (512u << 10)) // (allocations this size are fresh pages from the OS)
            g_list_new_big.fetch_add(1, std::memory_order_relaxed);
    }
    return v;
}
enum class Kind { Command, Setter };
struct GenericSlot {
    std::string name;
    recomp::Fn driver = nullptr;
    Kind kind = Kind::Command;
    bool draw = false, indirect = false, dispatch = false, defaults = false, shaders = false, rts = false;
    // replay capture: x[raw_ptr] points at raw_count ? x[raw_count] : 1 elements of raw_elem bytes; `objects`: they
    // are state objects whose shadows are copied too
    int raw_ptr = -1, raw_count = -1;
    u32 raw_elem = 0;
    bool objects = false;
    bool indexed = false; // setter whose first argument selects what it sets (render target, face)
    bool host = false;    // MUA3_NVN_NATIVE: the host encoder executes it; the driver never sees it
    bool program = false; // BindProgram: the program's shader data goes into `extra`
    bool tex_bind = false; // BindTexture: consecutive calls share one command (ForEachTextureBind)
    // texture copies: argument indices of their NVNtextureView* and NVNcopyRegion* pairs (-1 = none)
    int copy_view[2] = {-1, -1}, copy_region[2] = {-1, -1};
    int copy_tex[2] = {-1, -1}; // ... and of their NVNtexture* (snapshotted into `extra`)
};
constexpr int kGenericSlots = 320;
std::array<GenericSlot, kGenericSlots> g_generic;
std::atomic<int> g_generic_count{0};
struct Recording {
    std::mutex mutex;
    std::unordered_map<u64, std::vector<Command>> open;    // command buffer -> commands since BeginRecording
    std::unordered_map<u64, CommandList> handles;          // command handle -> finished list (shared with replays)
    // Least-recently-used order of `handles` (recorded by EndRecording, or run by a submit, nested lists included):
    // (handle, stamp) entries, stale once the handle was used again. A full map evicts its oldest entries one at a
    // time; clearing it whole freed thousands of lists at once on the game's render thread (~1 s freezes).
    std::deque<std::pair<u64, u64>> lru;
    std::unordered_map<u64, u64> stamp;
    u64 clock = 0;
    u64 submits = 0, cmds = 0, draws = 0, indirect = 0, dispatches = 0, unknown = 0;
    std::atomic<u64> recorded{0};
    u64 begins = 0, ends = 0, empty_ends = 0; // diagnostics
    u64 synthetic = 0; // keys for split command lists (replay flattening)
    // state objects (blend, colour, depth/stencil, polygon, multisample, channel mask, vertex attrib/stream,
    // texture views, sampler builders, programs): object -> setter calls since SetDefaults, in order (a repeated call
    // with the same first argument replaces the earlier one)
    std::unordered_map<u64, std::vector<Command>> shadow;
};
Recording& Rec() {
    static Recording r;
    return r;
}
// Lists evicted from the handle map are freed here, off the game's render thread: a list can hold tens of thousands
// of commands, each with its own small vectors. Normal priority on purpose: a low-priority thread preempted inside the
// heap lock stalls every thread that allocates (an idle-priority version froze the game for ~0.8 s).
void Reclaim(CommandList&& list) {
    struct Reclaimer {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<CommandList> lists;
        Reclaimer() {
            std::thread([this] {
                for (;;) {
                    CommandList one;
                    {
                        std::unique_lock lk(mutex);
                        cv.wait(lk, [&] { return !lists.empty(); });
                        one = std::move(lists.front());
                        lists.pop_front();
                    }
                    one.reset(); // last owner unless a replay still holds it
                }
            }).detach();
        }
    };
    static Reclaimer r;
    {
        std::lock_guard lk(r.mutex);
        r.lists.push_back(std::move(list));
    }
    r.cv.notify_one();
}
constexpr size_t kMaxHandles = 512; // a frame runs ~one new list plus the static ones it calls: "unrecorded handles" in the stream log stays 0
void Touch(Recording& rec, u64 h) {
    const u64 t = ++rec.clock;
    rec.stamp[h] = t;
    rec.lru.emplace_back(h, t);
    if (rec.lru.size() > 8 * rec.stamp.size() + 4096) { // mostly stale entries: rebuild in stamp order
        std::vector<std::pair<u64, u64>> live;
        live.reserve(rec.stamp.size());
        for (const auto& [k, v] : rec.stamp)
            live.emplace_back(v, k);
        std::sort(live.begin(), live.end());
        rec.lru.clear();
        for (const auto& [v, k] : live)
            rec.lru.emplace_back(k, v);
    }
}
void EvictOldHandles(Recording& rec) {
    while (rec.handles.size() > kMaxHandles && !rec.lru.empty()) {
        const auto [h, t] = rec.lru.front();
        rec.lru.pop_front();
        auto st = rec.stamp.find(h);
        if (st == rec.stamp.end() || st->second != t)
            continue; // used again later
        rec.stamp.erase(st);
        if (auto it = rec.handles.find(h); it != rec.handles.end()) {
            if (it->second)
                Reclaim(std::move(it->second));
            rec.handles.erase(it);
        }
    }
}
std::atomic<std::function<void(std::vector<ReplaySpan>&&)>*> g_sink{nullptr};
#ifdef _WIN32
extern "C" __declspec(dllimport) void* __stdcall GetCurrentThread();
#endif
#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentThreadId();
#endif
std::atomic<u64> g_submit_ns{0}, g_record_cycles{0}; // recorder cost diagnostics
inline u64 NowNs() {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
// Read once at startup: the recorder checks them on every command.
const int g_profile_at = [] {
    const char* e = std::getenv("MUA3_PROFILE_NVN");
    return e ? std::atoi(e) : -1;
}();
// MUA3_PROFILE: also time the recorder (two timestamp reads per command, about 1% of the render worker).
const bool g_record_cost = std::getenv("MUA3_PROFILE") != nullptr;
inline int ProfileAt() { return g_profile_at; }
// MUA3_PROFILE_NVN=<seconds>: after that long, samples the thread that makes the most NVN calls (the first to make
// 20,000) for 10 s.
void MaybeProfileRecorder() {
    static const auto start = std::chrono::steady_clock::now();
    static std::atomic<bool> started{false};
    thread_local u32 calls = 0;
    if (started.load(std::memory_order_relaxed) || std::chrono::steady_clock::now() - start < std::chrono::seconds(ProfileAt()))
        return;
    if (++calls == 20000 && !started.exchange(true))
        common::StartSamplingProfiler(GetCurrentThread(), "NVN recorder 0", 10, 0);
}
// ---- decode thread (MUA3_NVN_DECODE, below): the game's render thread hands NVN commands, recording boundaries,
// submits, fences and presents to a ring; the decode thread records them into the same lists and feeds the renderer.
int DecodeMode();       // 0 direct (or decode failed), 1 ring, 2 verify (direct, plus the ring path compared)
bool DecodeVerifying(); // (mode 2)
bool DecodeCommand(State& s, int fn, int mode); // a Generic call: true = recorded through the ring
void DecodeBegin(u64 cb);
void DecodeEnd(u64 cb, u64 handle);
void DecodeNest(u64 cb, u64 count, const u64* handles, size_t n);
void DecodeSubmit(const std::vector<u64>& handles);
void DecodeFence(u64 seq);
void DecodePresent(const gpu::PresentInfo& p);
void VerifyPush(const std::vector<ReplaySpan>& flat);
void FenceDone(u64 seq);
void BeginRecord(Recording& rec, u64 cb);
void EndRecord(Recording& rec, u64 cb, u64 handle);
void NestRecord(Recording& rec, Command&& c);
std::vector<ReplaySpan> SubmitHandles(Recording& rec, State* s, const std::vector<u64>& handles, bool live);
template <int I>
void Generic(State& s) {
    if (ProfileAt() >= 0)
        MaybeProfileRecorder();
    if (const int dm = DecodeMode(); dm && DecodeCommand(s, I, dm))
        return Return(s, 0);
    const u64 cycles0 = g_record_cost ? __rdtsc() : 0;
    const GenericSlot& g = g_generic[I];
    // Commands append to the calling thread's current command buffer without the lock (each command buffer is
    // recorded by one thread; map nodes are stable, so the cached list stays valid), built in place.
    thread_local u64 tls_cb = 0;
    thread_local std::vector<Command>* tls_list = nullptr;
    const bool fast = g.kind == Kind::Command && !g.objects;
    if (fast && (tls_cb != s.x[0] || !tls_list)) {
        auto& rec = Rec();
        std::lock_guard lk(rec.mutex);
        tls_list = &rec.open[s.x[0]];
        tls_cb = s.x[0];
    }
    // BindTexture right after a BindTexture of the same command buffer: one more bind in that command (most of a
    // frame's ~3,000 binds come in runs; a 190-byte command each was the recorder's biggest memory traffic)
    if (g.tex_bind && !tls_list->empty() && (s.x[1] | s.x[2]) >> 32 == 0) {
        Command& b = tls_list->back();
        if (b.fn == I) {
            const u32 k = b.v[3];
            const u64 w0 = s.x[1] << 32 | s.x[2];
            if (k < 3) {
                b.x[2 + 2 * k] = w0;
                b.x[3 + 2 * k] = s.x[3];
            } else {
                b.raw.push_back(w0);
                b.raw.push_back(s.x[3]);
            }
            b.v[3] = k + 1;
            thread_local u64 tls_bt[3] = {}; // binds kept in x, in raw's inline words, in raw's heap
            tls_bt[k < 3 ? 0 : k < 5 ? 1 : 2]++;
            if (((tls_bt[0] + tls_bt[1] + tls_bt[2]) & 1023) == 0) {
                for (int j = 0; j < 3; j++)
                    g_bt_batched[j].fetch_add(tls_bt[j], std::memory_order_relaxed);
                tls_bt[0] = tls_bt[1] = tls_bt[2] = 0;
            }
            if (g.host)
                return Return(s, 0);
            return g.driver(s);
        }
    }
    Command local;
    if (fast && tls_list->size() == tls_list->capacity())
        g_list_grows.fetch_add(1, std::memory_order_relaxed);
    Command& c = fast ? tls_list->emplace_back() : local;
    c.fn = I;
    c.name = g.name;
    for (int k = 0; k < 8; k++)
        c.x[k] = s.x[k];
    for (int k = 0; k < 4; k++)
        c.v[k] = u32(s.v[k].lo);
    if (g.tex_bind) { // the first bind of a run (no float arguments: v[3] counts the binds)
        c.v[3] = 1;
        thread_local u64 tls_heads = 0;
        if ((++tls_heads & 1023) == 0)
            g_bt_heads.fetch_add(1024, std::memory_order_relaxed);
    }
    if (g.rts) { // SetRenderTargets(cb, n, NVNtexture** colors, views, depth, depthView): the arrays are temporaries
        for (u64 i = 0; i < u32(s.x[1]) && i < 8; i++)
            c.extra.push_back(recomp::Rd<u64>(s, s.x[2] + i * 8));
        if (g_sink.load()) { // ... followed by the colors' and the depth's descriptions now (SnapTexture)
            const size_t n = c.extra.size();
            u64 tex[9], w[kTextureSnapshotWords];
            for (size_t i = 0; i < n; i++)
                tex[i] = c.extra[i];
            tex[n] = s.x[4];
            c.extra.reserve(n + (n + 1) * kTextureSnapshotWords);
            for (size_t i = 0; i <= n; i++) {
                SnapTexture(s, tex[i], w);
                for (u64 v : w)
                    c.extra.push_back(v);
            }
        }
    }
    if (g_sink.load())
        for (int k = 0; k < 2; k++)
            if (g.copy_tex[k] >= 0) {
                u64 w[kTextureSnapshotWords];
                SnapTexture(s, s.x[g.copy_tex[k]], w);
                for (u64 v : w)
                    c.extra.push_back(v);
            }
    if (g.shaders) { // nvnProgramSetShaders(program, count, const NVNshaderData*): {code address, control pointer}
        for (u64 i = 0; i < u32(s.x[1]) && i < 8; i++) {
            c.extra.push_back(recomp::Rd<u64>(s, s.x[2] + i * 16));
            c.extra.push_back(recomp::Rd<u64>(s, s.x[2] + i * 16 + 8));
        }
        gpu::shader::AnticipatePrograms(c.extra); // the shader cache compiles new ones before their first draw
    }
    const bool replay = g_sink.load() != nullptr;
    if (g.program && replay && s.x[1]) {
        auto& rec = Rec();
        std::lock_guard lk(rec.mutex);
        if (auto it = rec.shadow.find(s.x[1]); it != rec.shadow.end())
            for (const Command& sc : it->second)
                if (g_generic[sc.fn].shaders && sc.extra.size() >= 2)
                    c.extra.assign(sc.extra.begin(), sc.extra.begin() + 2);
    }
    // copies: regions (6 ints each) into raw, views into objects (below)
    if (replay)
        for (int k = 0; k < 2; k++)
            if (g.copy_region[k] >= 0) {
                const u64 r = s.x[g.copy_region[k]];
                for (u32 o = 0; o < 24; o += 8)
                    c.raw.push_back(r ? recomp::Rd<u64>(s, r + o) : 0);
            }
    // ... followed by the views' raw bytes (5 words each; the game fills them without setters)
    if (replay)
        for (int k = 0; k < 2; k++)
            if (g.copy_view[k] >= 0) {
                const u64 v = s.x[g.copy_view[k]];
                for (u32 o = 0; o < 40; o += 8)
                    c.raw.push_back(v ? recomp::Rd<u64>(s, v + o) : 0);
            }
    u32 raw_n = 0;
    if (replay && g.raw_ptr >= 0 && s.x[g.raw_ptr]) {
        raw_n = g.raw_count >= 0 ? std::min<u32>(u32(s.x[g.raw_count]), 32) : 1;
        c.raw.reserve(c.raw.size() + (raw_n * g.raw_elem + 7) / 8);
        for (u32 o = 0; o < raw_n * g.raw_elem; o += 8)
            c.raw.push_back(recomp::Rd<u64>(s, s.x[g.raw_ptr] + o));
    }
    // per-thread counters, flushed now and then (shared atomics per command bounce between the recording threads)
    thread_local u64 tls_recorded = 0, tls_cycles = 0;
    if (fast) {
        ++tls_recorded;
    } else {
        auto& rec = Rec();
        std::lock_guard lk(rec.mutex);
        if (g.kind == Kind::Command) {
            if (replay && g.copy_view[0] >= 0)
                for (int k = 0; k < 2 && g.copy_view[k] >= 0; k++) {
                    auto& calls = c.objects.emplace_back();
                    if (auto it = rec.shadow.find(s.x[g.copy_view[k]]); s.x[g.copy_view[k]] && it != rec.shadow.end())
                        for (const Command& sc : it->second) {
                            StateCall& kc = calls.emplace_back();
                            kc.name = g_generic[sc.fn].name;
                            std::memcpy(kc.x, sc.x, sizeof(kc.x));
                            std::memcpy(kc.v, sc.v, sizeof(kc.v));
                        }
                }
            if (g.objects) {
                c.objects.reserve(raw_n);
                for (u32 i = 0; i < raw_n; i++) {
                    auto& calls = c.objects.emplace_back();
                    if (auto it = rec.shadow.find(s.x[g.raw_ptr] + u64(i) * g.raw_elem); it != rec.shadow.end()) {
                        calls.reserve(it->second.size());
                        for (const Command& sc : it->second) {
                            StateCall& k = calls.emplace_back();
                            k.name = g_generic[sc.fn].name;
                            std::memcpy(k.x, sc.x, sizeof(k.x));
                            std::memcpy(k.v, sc.v, sizeof(k.v));
                            k.handles.assign(sc.extra.begin(), sc.extra.end());
                        }
                    }
                }
            }
            rec.open[s.x[0]].push_back(std::move(c));
            ++tls_recorded;
        } else {
            auto& obj = rec.shadow[s.x[0]];
            if (g.defaults)
                obj.clear();
            if (obj.capacity() < 8)
                obj.reserve(8);
            auto same = std::find_if(obj.begin(), obj.end(),
                                     [&](const Command& o) { return o.fn == I && (!g.indexed || o.x[1] == c.x[1]); });
            if (same != obj.end())
                obj.erase(same);
            else if (obj.size() >= 64)
                obj.erase(obj.begin());
            obj.push_back(std::move(c));
        }
    }
    if (g_record_cost)
        tls_cycles += __rdtsc() - cycles0;
    if ((tls_recorded & 4095) == 0 && tls_recorded) {
        Rec().recorded.fetch_add(tls_recorded, std::memory_order_relaxed);
        g_record_cycles.fetch_add(tls_cycles, std::memory_order_relaxed);
        tls_recorded = tls_cycles = 0;
    }
    if (g.host)
        return Return(s, 0);
    g.driver(s);
}
template <size_t... I>
constexpr std::array<recomp::Fn, sizeof...(I)> MakeGeneric(std::index_sequence<I...>) {
    return {Generic<int(I)>...};
}
const std::array<recomp::Fn, kGenericSlots> kGenericFns = MakeGeneric(std::make_index_sequence<kGenericSlots>{});

// Which unhandled NVN names get a generic recording wrapper.
bool GenericKind(std::string_view n, Kind& kind) {
    auto starts = [&](std::string_view p) { return n.substr(0, p.size()) == p; };
    if (n.find("Get") != std::string_view::npos)
        return false;
    if (starts("nvnCommandBuffer")) {
        for (std::string_view x : {"Initialize", "Finalize", "BeginRecording", "EndRecording", "CallCommands",
                                   "CopyCommands", "AddCommandMemory", "AddControlMemory", "SetMemoryCallback",
                                   "SetDebugLabel"})
            if (n.find(x) != std::string_view::npos)
                return false;
        kind = Kind::Command;
        return true;
    }
    // (state objects are decoded from their raw words at bind: only programs need their setter recorded)
    for (std::string_view p : {"nvnProgramSetShaders"})
        if (starts(p) && n.find("Set") != std::string_view::npos) {
            kind = Kind::Setter;
            return true;
        }
    return false;
}
// void nvnCommandBufferCall/CopyCommands(NVNcommandBuffer*, int numCommands, const NVNcommandHandle* handles):
// a command buffer running (or copying in) other recorded command buffers.
template <Wrapped W>
void NestCommands(State& s) {
    const u64 cb = s.x[0], count = u32(s.x[1]), array = s.x[2];
    Command c;
    c.x[0] = cb, c.x[1] = count;
    for (u64 i = 0; i < count && i < 4096; i++)
        c.extra.push_back(recomp::Rd<u64>(s, array + i * 8));
    u64 obj, r;
    if (!Through(s, W, obj, r))
        return;
    const int dm = DecodeMode();
    if (dm)
        DecodeNest(cb, count, c.extra.data(), c.extra.size());
    if (dm == 1)
        return;
    NestRecord(Rec(), std::move(c));
}
void NestRecord(Recording& rec, Command&& c) {
    std::lock_guard lk(rec.mutex);
    const u64 cb = c.x[0];
    rec.open[cb].push_back(std::move(c));
    rec.recorded++;
}
void CommandBufferBeginRecording(State& s) {
    u64 cb, r;
    if (!Through(s, kCommandBufferBeginRecording, cb, r))
        return;
    const int dm = DecodeMode();
    if (dm)
        DecodeBegin(cb);
    if (dm != 1)
        BeginRecord(Rec(), cb);
}
void BeginRecord(Recording& rec, u64 cb) {
    std::lock_guard lk(rec.mutex);
    auto& open = rec.open[cb];
    open.clear();
    if (open.capacity() < 1024)
        open.reserve(1024);
    rec.begins++;
}
void CommandBufferEndRecording(State& s) {
    u64 cb, handle;
    if (!Through(s, kCommandBufferEndRecording, cb, handle))
        return;
    const int dm = DecodeMode();
    if (dm)
        DecodeEnd(cb, handle);
    if (dm != 1)
        EndRecord(Rec(), cb, handle);
}
void EndRecord(Recording& rec, u64 cb, u64 handle) {
    std::lock_guard lk(rec.mutex);
    rec.ends++;
    rec.empty_ends += rec.open[cb].empty();
    // Handles identify command memory, which the game reuses: an empty recording must not hide a real one that
    // is still waiting to be submitted.
    // The commands move into an exactly sized list; the command buffer keeps its recording buffer (and its capacity)
    // for the next recording.
    auto& slot = rec.handles[handle];
    auto& open = rec.open[cb];
    if (!open.empty() || !slot) {
        // The list this handle had (last frame's, thousands of commands) is destroyed on the reclaim thread: here, on
        // the game's render thread, that was the frame's critical path.
        if (slot)
            Reclaim(std::move(slot));
        if (open.capacity() <= open.size() * 2 + 256) {
            // The recording buffer is not much larger than its contents: it becomes the list (moving ~5,000
            // commands of ~280 bytes each cost the game's render thread ~6%), and the command buffer records into
            // recycled storage next time.
            // (with headroom: a recording that outgrows its buffer reallocates megabytes on this thread)
            const size_t next = std::max<size_t>(open.size() + open.size() / 4 + 256, 1024);
            slot = Publish(std::move(open));
            open = ExactList(next);
        } else {
            std::vector<Command> list = ExactList(open.size());
            std::move(open.begin(), open.end(), std::back_inserter(list));
            slot = Publish(std::move(list));
        }
    }
    open.clear();
    Touch(rec, handle);
    EvictOldHandles(rec); // (never the handle just recorded: it is the newest)
}

// ---- draw resolution (front half of the native replay): walks one submitted frame in order, tracking bound state,
// and resolves each draw's resources with the learned driver conventions (docs/native_renderer_plan.md).
// Where the driver maps a pool's textures (learned against its descriptors): a COMPRESSIBLE pool (flag 0x80) is mapped
// again after its buffer mapping for plain textures (+ size) and once more for compressible ones (+ 2 * size, render
// targets); other pools use their buffer mapping.
u64 TextureVa(const PoolDesc& p, const TextureDesc& d) {
    if (d.va)
        return d.va;
    if (!(p.flags & 0x80))
        return p.gpu + d.offset;
    return p.gpu + d.offset + p.size * ((d.flags & 8) ? 2 : 1);
}
const std::unordered_map<u32, u32> kRtFormat = {{0x25, 0xD5}, {0x38, 0xD6}, {0x3D, 0xD1}, {0x3F, 0xE0},
                                                {0x0A, 0xE5}, {0x29, 0xCA}, {0x34, 0x0A}};
struct BoundStage {
    u64 ubo[16]{};      // NVN uniform buffer i (hardware cbuf i + 3)
    u64 tex[32]{};      // NVN texture handles (hardware cbuf 2, 0x20 + i * 8)
};
struct DrawState {
    BoundStage stage[6];
    u64 program[6]{}; // separable programs: BindProgram(cb, program, stage bits) binds one stage each
    u64 rt[8]{}, depth = 0;
    u32 rt_fmt[8]{}, depth_fmt = 0, num_rt = 0;
};
// NVNtexture* -> (texture GPU address, NVN format), from the object model
bool TextureVa(Objects& o, u64 tex, u64& va, u32& fmt) {
    auto t = o.textures.find(tex);
    if (t == o.textures.end())
        return false;
    auto p = o.pools.find(t->second.pool);
    if (p == o.pools.end())
        return false;
    va = TextureVa(p->second, t->second);
    fmt = t->second.format;
    return true;
}
void ResolveFrame(Recording& rec, std::ofstream& f, State& s, const std::vector<u64>& roots) {
    auto& o = Obj();
    std::lock_guard olk(o.mutex);
    DrawState st;
    size_t draws = 0, unresolved_rt = 0;
    std::vector<std::pair<u64, int>> walk;
    for (auto it = roots.rbegin(); it != roots.rend(); ++it)
        walk.emplace_back(*it, 0);
    while (!walk.empty()) {
        const auto [h, depth] = walk.back();
        walk.pop_back();
        auto it = rec.handles.find(h);
        if (it == rec.handles.end() || !it->second)
            continue;
        for (const Command& c : *it->second) {
            if (c.fn < 0) {
                for (auto n = c.extra.rbegin(); n != c.extra.rend(); ++n)
                    if (depth < 8)
                        walk.emplace_back(*n, depth + 1);
                continue;
            }
            const std::string& n = g_generic[c.fn].name;
            const u32 stage = u32(c.x[1]), idx = u32(c.x[2]);
            if (n == "nvnCommandBufferBindUniformBuffer" && stage < 6 && idx < 16)
                st.stage[stage].ubo[idx] = c.x[3];
            else if (n == "nvnCommandBufferBindTexture")
                ForEachTextureBind(c, [&](u64 bs64, u64 bi64, u64 handle) {
                    const u32 bs = u32(bs64), bi = u32(bi64);
                    if (bs < 6 && bi < 32)
                        st.stage[bs].tex[bi] = handle;
                });
            else if (n == "nvnCommandBufferBindProgram") {
                for (u32 b = 0; b < 6; b++)
                    if (c.x[2] & (1u << b))
                        st.program[b] = c.x[1];
            }
            else if (n == "nvnCommandBufferSetRenderTargets") {
                st.num_rt = u32(c.x[1]);
                for (u32 i = 0; i < st.num_rt && i < 8; i++) {
                    const u64 tex = i < c.extra.size() ? c.extra[i] : 0;
                    if (!TextureVa(o, tex, st.rt[i], st.rt_fmt[i]))
                        st.rt[i] = 0, unresolved_rt++;
                }
                if (!c.x[4] || !TextureVa(o, c.x[4], st.depth, st.depth_fmt))
                    st.depth = 0;
            } else if (g_generic[c.fn].draw) {
                draws++;
                std::string line = fmt::format("draw {} {}", draws, n.substr(16));
                for (u32 b = 0; b < 5; b++) {
                    if (!st.program[b])
                        continue;
                    if (auto sh = rec.shadow.find(st.program[b]); sh != rec.shadow.end())
                        for (const Command& cmd : sh->second)
                            if (g_generic[cmd.fn].shaders && !cmd.extra.empty()) {
                                u32 w[64]{}; // where the Maxwell SPH (type 1/2, version 3) starts in the blob
                                gpu::G().ReadGpu(cmd.extra[0], w, sizeof(w));
                                int sph = -1;
                                for (int k = 0; k < 64 && sph < 0; k++)
                                    if (((w[k] & 0x1F) == 1 || (w[k] & 0x1F) == 2) && ((w[k] >> 5) & 0x1F) == 3)
                                        sph = k * 4;
                                line += fmt::format(" {} {:#x}[sph+{:#x}]", "VFGCE"[b], cmd.extra[0], sph);
                            }
                }
                for (u32 i = 0; i < st.num_rt && i < 8; i++) {
                    auto hw = kRtFormat.find(st.rt_fmt[i]);
                    line += fmt::format(" rt{} {:#x}/{:#x}", i, st.rt[i], hw != kRtFormat.end() ? hw->second : 0xFFFFu);
                }
                if (st.depth)
                    line += fmt::format(" depth {:#x}", st.depth);
                for (u32 sg : {0u, 1u})
                    for (u32 i = 0; i < 16; i++)
                        if (st.stage[sg].ubo[i])
                            line += fmt::format(" s{}c{}={:#x}", sg == 1 ? 4 : 0, i + 3, st.stage[sg].ubo[i]);
                for (u32 i = 0; i < 32; i++)
                    if (st.stage[1].tex[i])
                        line += fmt::format(" t{}=tic{:#x}/tsc{:#x}", i, st.stage[1].tex[i] & 0xFFFFF,
                                            (st.stage[1].tex[i] >> 20) & 0xFFF);
                f << line << "\n";
            }
        }
    }
    f << fmt::format("# {} draws resolved, {} render targets not in the texture model\n", draws, unresolved_rt);
}
// void nvnQueueSubmitCommands(NVNqueue*, int numCommands, const NVNcommandHandle* handles)
// A submit's command lists to the renderer: `rec` is the recorder they were recorded in (the decode thread's own one in
// MUA3_NVN_DECODE=verify), `s` the game's State when on its thread (frame dump only). `live`: hand them to the sink
// and keep the statistics; otherwise only the flattened spans are returned (verify).
std::vector<ReplaySpan> SubmitHandles(Recording& rec_, State* s, const std::vector<u64>& handles, bool live) {
    const u64 submit_t0 = NowNs();
    std::vector<ReplaySpan> flat;
    auto* sink = g_sink.load();
    {
    auto& rec = rec_;
    std::lock_guard lk(rec.mutex);
    // MUA3_NVN_DUMP=<seconds>: write the first large submit after that time's command stream (and the state objects it binds) to nvn_frame.txt
    static const u64 dump_at = [] {
        const char* e = std::getenv("MUA3_NVN_DUMP");
        return e ? std::strtoull(e, nullptr, 10) : 0;
    }();
    static const auto t0 = std::chrono::steady_clock::now();
    static bool dumped = false;
    size_t top = 0;
    for (u64 h : handles)
        if (auto it = rec.handles.find(h); it != rec.handles.end() && it->second)
            top += it->second->size();
    if (s && dump_at && !dumped && top >= 100 &&
        std::chrono::steady_clock::now() - t0 > std::chrono::seconds(dump_at)) {
        dumped = true;
        std::ofstream f("nvn_frame.txt");
        std::set<u64> objects;
        std::vector<std::pair<u64, int>> walk;
        for (u64 h : handles)
            walk.emplace_back(h, 0);
        while (!walk.empty()) {
            const auto [h, depth] = walk.back();
            walk.pop_back();
            auto it = rec.handles.find(h);
            f << fmt::format("handle {:#x} ({} commands)\n", h, it == rec.handles.end() || !it->second ? 0 : it->second->size());
            if (it == rec.handles.end() || !it->second)
                continue;
            for (const Command& c : *it->second) {
                const std::string name = c.fn >= 0 ? g_generic[c.fn].name : "CallCommands";
                f << fmt::format("  {} {:x} {:x} {:x} {:x} {:x} {:x} {:x} | {} {} {} {}\n", name, c.x[1], c.x[2], c.x[3],
                                 c.x[4], c.x[5], c.x[6], c.x[7], std::bit_cast<float>(c.v[0]),
                                 std::bit_cast<float>(c.v[1]), std::bit_cast<float>(c.v[2]),
                                 std::bit_cast<float>(c.v[3]));
                if (name.find("State") != std::string::npos || name.find("BindProgram") != std::string::npos)
                    objects.insert(c.x[1]);
                if (name.find("BindVertexAttribState") != std::string::npos ||
                    name.find("BindVertexStreamState") != std::string::npos)
                    for (u64 k = 0; k < c.x[1] && k < 32; k++) // arrays of state objects: probe 4/8/16-byte strides
                        for (u64 stride : {4ull, 8ull, 16ull})
                            if (rec.shadow.count(c.x[2] + k * stride))
                                objects.insert(c.x[2] + k * stride);
                if (depth < 8)
                    for (u64 nested : c.extra)
                        walk.emplace_back(nested, depth + 1);
            }
        }
        for (u64 obj : objects) {
            auto it = rec.shadow.find(obj);
            if (it == rec.shadow.end())
                continue;
            f << fmt::format("object {:#x}\n", obj);
            for (const Command& c : it->second) {
                f << fmt::format("  {} {:x} {:x} {:x} {:x} {:x} | {} {}", g_generic[c.fn].name, c.x[1], c.x[2], c.x[3],
                                 c.x[4], c.x[5], std::bit_cast<float>(c.v[0]), std::bit_cast<float>(c.v[1]));
                for (u64 h : c.extra)
                    f << fmt::format(" {:x}", h);
                f << "\n";
            }
        }
        // texture model with GPU addresses, for learning NVN -> hardware formats (MUA3_NVN_LEARN)
        {
            auto& o = Obj();
            std::lock_guard olk(o.mutex);
            std::ofstream m("nvn_textures.txt");
            for (const auto& [tex, d] : o.textures) {
                auto p = o.pools.find(d.pool);
                if (p != o.pools.end())
                    m << fmt::format("{:#x} {} {} {} levels {} format {:#x} target {}\n", p->second.gpu + d.offset, d.width,
                                     d.height, d.depth, d.levels, d.format, d.target);
            }
        }
        g_learn_until_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count() +
                           60;
        {
            std::ofstream r("nvn_draws.txt");
            ResolveFrame(rec, r, *s, handles);
        }
        LOG_INFO("NVN", "wrote nvn_frame.txt");
    }
    // native replay: hand this frame's commands, in execution order, to the renderer (ranges of the recorded lists;
    // nested Call/CopyCommands run at their call site)
    // The same pass keeps the handles' LRU order and the stream statistics (the walk below, for the no-replay case):
    // one pass over the frame's commands instead of two.
    if (sink && *sink) {
        struct Pending {
            CommandList list;
            size_t begin;
            int depth;
            u64 handle;
        };
        std::vector<Pending> order;
        for (auto h = handles.rbegin(); h != handles.rend(); ++h)
            if (auto it = rec.handles.find(*h); it != rec.handles.end() && it->second)
                order.push_back({it->second, 0, 0, *h});
            else
                rec.unknown++;
        while (!order.empty()) {
            Pending p = std::move(order.back());
            order.pop_back();
            if (p.begin == 0)
                Touch(rec, p.handle);
            const auto& list = *p.list;
            size_t k = p.begin;
            u64 draws = 0, indirect = 0, dispatches = 0;
            for (; k < list.size() && list[k].fn >= 0; k++) {
                const GenericSlot& g = g_generic[list[k].fn];
                draws += g.draw;
                indirect += g.indirect;
                dispatches += g.dispatch;
            }
            rec.cmds += k - p.begin;
            rec.draws += draws;
            rec.indirect += indirect;
            rec.dispatches += dispatches;
            if (k > p.begin)
                flat.push_back({p.list, p.begin, k});
            if (k < list.size()) { // nested: the rest of this list after them
                rec.cmds++;
                if (k + 1 < list.size())
                    order.push_back({p.list, k + 1, p.depth});
                const auto& nested = list[k].extra;
                if (p.depth < 8)
                    for (auto n = nested.rbegin(); n != nested.rend(); ++n)
                        if (auto it = rec.handles.find(*n); it != rec.handles.end() && it->second)
                            order.push_back({it->second, 0, p.depth + 1, *n});
                        else
                            rec.unknown++;
            }
        }
    }
    // walk the submitted command buffers, following nested Call/CopyCommands (no replay: the pass above did it)
    std::vector<std::pair<u64, int>> work;
    if (!(sink && *sink))
        for (u64 h : handles)
            work.emplace_back(h, 0);
    while (!work.empty()) {
        const auto [h, depth] = work.back();
        work.pop_back();
        auto it = rec.handles.find(h);
        if (it == rec.handles.end() || !it->second) {
            rec.unknown++;
            continue;
        }
        Touch(rec, h);
        for (const Command& c : *it->second) {
            rec.cmds++;
            if (c.fn >= 0) {
                const GenericSlot& g = g_generic[c.fn];
                rec.draws += g.draw;
                rec.indirect += g.indirect;
                rec.dispatches += g.dispatch;
            }
            if (depth < 8 && c.fn < 0)
                for (u64 nested : c.extra)
                    work.emplace_back(nested, depth + 1);
        }
    }
    if (live && ++rec.submits % 600 == 0) {
        LOG_INFO("NVN", "recorded stream, per submit: {:.0f} commands, {:.0f} draws ({:.0f} indirect), {:.1f} "
                        "dispatches; {} unrecorded handles (recorded {}, begins {}, ends {}, empty {}); submit {:.2f} ms, "
                        "recording {:.0f} Mcycles",
                 double(rec.cmds) / 600, double(rec.draws) / 600, double(rec.indirect) / 600,
                 double(rec.dispatches) / 600, rec.unknown, rec.recorded.load(), rec.begins, rec.ends, rec.empty_ends,
                 g_submit_ns.exchange(0) / 600e6, g_record_cycles.exchange(0) / 600e6);
        rec.cmds = rec.draws = rec.indirect = rec.dispatches = rec.unknown = 0;
        const u64 heads = g_bt_heads.exchange(0), in_x = g_bt_batched[0].exchange(0),
                  in_raw = g_bt_batched[1].exchange(0), on_heap = g_bt_batched[2].exchange(0);
        LOG_INFO("NVN", "texture binds per submit: {:.0f} in {:.0f} commands (extra binds in x {:.0f}, in raw {:.0f}, "
                        "on the heap {:.0f})",
                 double(heads + in_x + in_raw + on_heap) / 600, double(heads) / 600, double(in_x) / 600,
                 double(in_raw) / 600, double(on_heap) / 600);
    }
    }
    if (!live)
        return flat;
    if (DecodeVerifying())
        VerifyPush(flat);
    if (sink && *sink)
        (*sink)(std::move(flat));
    g_submit_ns.fetch_add(NowNs() - submit_t0, std::memory_order_relaxed);
    TimelineEvent("submit", flat.size());
    return {};
}
// void nvnQueueSubmitCommands(NVNqueue*, int numCommands, const NVNcommandHandle* handles)
void QueueSubmitCommands(State& s) {
    const u64 count = u32(s.x[1]), array = s.x[2];
    std::vector<u64> handles;
    for (u64 i = 0; i < count && i < 256; i++)
        handles.push_back(recomp::Rd<u64>(s, array + i * 8));
    const int dm = DecodeMode();
    // verify: both paths in one order, or two threads submitting at once queue in opposite orders and look different
    static std::mutex verify_order;
    std::unique_lock<std::mutex> order(verify_order, std::defer_lock);
    if (dm == 2)
        order.lock();
    if (dm != 1)
        SubmitHandles(Rec(), &s, handles, true);
    if (dm)
        DecodeSubmit(handles);
    Return(s, 0); // the host renders it; the driver's queue never runs
}

// ---- queue, sync and window on the host (MUA3_NVN_NATIVE). Fences complete in submission order on the GPU thread
// (host jobs run in order), so a fence is just a sequence number; window textures rotate on the host and present
// straight to the renderer.
struct HostQueue {
    std::mutex mutex;
    std::condition_variable cv;
    u64 submitted = 0, completed = 0;
    std::chrono::steady_clock::time_point completed_at{}; // when `completed` last moved (#16's timeout log)
    std::unordered_map<u64, u64> syncs;                   // NVNsync -> fence sequence
    std::unordered_map<u64, std::vector<u64>> builders;   // NVNwindowBuilder -> textures
    struct Window {
        std::vector<u64> textures;
        std::vector<u64> released; // per texture: fence sequence of its last present (0 = never presented)
        u32 next = 0;
    };
    std::unordered_map<u64, Window> windows;
    u64 presents = 0;
    std::chrono::steady_clock::time_point fps_t0 = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_present{};
    std::vector<float> frame_ms; // since the last report
};
HostQueue& HQ() {
    static HostQueue q;
    return q;
}
// Signals `sync` once everything submitted so far has run; returns its sequence number.
u64 HostFence(u64 sync) {
    auto& q = HQ();
    u64 seq;
    {
        std::lock_guard lk(q.mutex);
        seq = ++q.submitted;
        if (sync)
            q.syncs[sync] = seq;
    }
    if (DecodeMode() == 1) // after the submits before it: the decode thread issues it in order
        return DecodeFence(seq), seq;
    FenceDone(seq);
    return seq;
}
// The GPU-thread job that completes fence `seq` (queued after the submits before it).
void FenceDone(u64 seq) {
    gpu::G().SubmitHost([seq] {
        auto& hq = HQ();
        TimelineEvent("fence-done", seq);
        {
            std::lock_guard lk(hq.mutex);
            hq.completed = std::max(hq.completed, seq);
            hq.completed_at = std::chrono::steady_clock::now();
        }
        hq.cv.notify_all();
    });
}
// void nvnQueueFenceSync(NVNqueue*, NVNsync*, NVNsyncCondition, int flags)
void QueueFenceSync(State& s) {
    HostFence(s.x[1]);
    Return(s, 0);
}
// A sync wait that timed out (#16: ~2 s frames with the GPU idle): who waited, for which fence, how far the GPU thread
// got and how long ago it last completed one (long ago = the fence job was never queued, or the GPU thread is stuck).
void LogSyncTimeout(u64 caller, u64 sync, u64 seq, u64 completed, u64 submitted, u64 timeout,
                    std::chrono::steady_clock::time_point completed_at) {
    static std::mutex m;
    static std::unordered_map<u64, std::pair<std::chrono::steady_clock::time_point, u64>> last; // caller -> (line, since)
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lk(m);
    auto& [t, since] = last[caller];
    since++;
    if (t != std::chrono::steady_clock::time_point{} && now - t < std::chrono::seconds(10))
        return;
    const double ago = completed_at == std::chrono::steady_clock::time_point{}
                           ? -1.0
                           : std::chrono::duration<double, std::milli>(now - completed_at).count();
    LOG_WARN("NVN", "sync wait timed out ({} from this caller since the last line): caller {:#x} sync {:#x} fence {} "
                    "completed {} submitted {}, timeout {:.1f} ms, last fence completed {:.1f} ms ago",
             since, caller, sync, seq, completed, submitted, timeout / 1e6, ago);
    t = now, since = 0;
}
// NVNsyncWaitResult nvnSyncWait(const NVNsync*, uint64_t timeoutNs): 0 already signaled, 1 satisfied, 2 timeout
void SyncWait(State& s) {
    auto& q = HQ();
    std::unique_lock lk(q.mutex);
    auto it = q.syncs.find(s.x[0]);
    if (it == q.syncs.end() || q.completed >= it->second)
        return lk.unlock(), Return(s, 0);
    const u64 seq = it->second, timeout = s.x[1];
    auto done = [&] { return q.completed >= seq; };
    TimelineEvent(timeout ? "syncwait-block" : "syncwait-poll", seq);
    bool ok;
    if (timeout >= (1ull << 62))
        q.cv.wait(lk, done), ok = true;
    else
        ok = q.cv.wait_for(lk, std::chrono::nanoseconds(timeout), done);
    // (#16) a timed-out wait of 50 ms or more (short polls are normal): the fence never completed within the game's
    // own timeout. At most one line per caller every 10 s.
    if (!ok && timeout >= 50'000'000)
        LogSyncTimeout(s.x[30], s.x[0], seq, q.completed, q.submitted, timeout, q.completed_at);
    lk.unlock();
    if (timeout)
        TimelineEvent(ok ? "syncwait-done" : "syncwait-timeout", seq);
    Return(s, ok ? 1 : 2);
}
// void nvnQueueWaitSync(NVNqueue*, const NVNsync*): one queue runs in order, nothing to wait for
void QueueWaitSync(State& s) {
    Return(s, 1);
}
void QueueFlush(State& s) {
    Return(s, 0);
}
void QueueFinish(State& s) {
    HostFence(0);
    auto& q = HQ();
    std::unique_lock lk(q.mutex);
    const u64 seq = q.submitted;
    q.cv.wait(lk, [&] { return q.completed >= seq; });
    lk.unlock();
    Return(s, 0);
}
// void nvnWindowBuilderSetTextures(NVNwindowBuilder*, int numTextures, NVNtexture* const* textures)
void WindowBuilderSetTextures(State& s) {
    std::vector<u64> textures;
    for (u64 i = 0; i < u32(s.x[1]) && i < 8; i++)
        textures.push_back(recomp::Rd<u64>(s, s.x[2] + i * 8));
    {
        auto& q = HQ();
        std::lock_guard lk(q.mutex);
        q.builders[s.x[0]] = std::move(textures);
    }
    u64 o, r;
    Through(s, kWindowBuilderSetTextures, o, r);
}
// NVNboolean nvnWindowInitialize(NVNwindow*, const NVNwindowBuilder*)
void WindowInitialize(State& s) {
    const u64 window = s.x[0], builder = s.x[1];
    { // (before the driver: initialization talks to vi and may finish outside recompiled code)
        auto& q = HQ();
        std::lock_guard lk(q.mutex);
        q.windows[window].textures = q.builders[builder];
        LOG_INFO("NVN", "window {:#x}: {} textures", window, q.windows[window].textures.size());
    }
    u64 o, r;
    Through(s, kWindowInitialize, o, r);
}
// NVNwindowAcquireTextureResult nvnWindowAcquireTexture(NVNwindow*, NVNsync* available, int* textureIndex)
void WindowAcquireTexture(State& s) {
    const u64 window = s.x[0], sync = s.x[1], index_ptr = s.x[2];
    u32 index = 0;
    {
        // the texture is free once its own last present has run (frames ago with 3 textures), not once everything
        // queued so far has: that would make the game wait for the GPU every frame
        auto& q = HQ();
        std::lock_guard lk(q.mutex);
        auto& w = q.windows[window];
        if (!w.textures.empty()) {
            index = w.next++ % u32(w.textures.size());
            w.released.resize(w.textures.size());
        }
        if (sync)
            q.syncs[sync] = w.released.empty() ? 0 : w.released[index];
    }
    recomp::Wr<u32>(s, index_ptr, index);
    TimelineEvent("acquire", index);
    Return(s, 0);
}
#ifndef _WIN32
// MUA3_LATE_LOG=1 (tests): for a frame over 22 ms, which threads used the most CPU in it and what the same threads used
// in the frame before, which tells work that ran long (and whose) from a wait that ended late. Called by the
// presenting thread once a frame; reads every thread's CPU clock (about 40 short system calls a frame).
// Nanoseconds a thread has waited for a core while ready to run (the kernel's count).
static double RunDelayMs(int tid) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/schedstat", tid);
    unsigned long long run = 0, wait = 0;
    if (FILE* f = std::fopen(path, "r")) {
        if (std::fscanf(f, "%llu %llu", &run, &wait) != 2)
            wait = 0;
        std::fclose(f);
    }
    return double(wait) / 1e6;
}
static void LateFrameLog(double wall) {
    static const bool on = std::getenv("MUA3_LATE_LOG") != nullptr;
    if (!on)
        return;
    struct T {
        std::string name;
        double last = 0, cur = 0, prev = 0; // CPU ms: clock at the last present, used in this frame, in the one before
        int tid = 0;
        unsigned n_last[2]{}, n_cur[2]{}, n_prev[2]{}; // memory faults and system calls, the same way
        bool watch = false;                            // the game's main thread and the GPU thread: waits for a core too
        double w_last = 0, w_cur = 0, w_prev = 0;
    };
    static std::map<int, T> threads;
    static int frame = 0, shown = 0;
    static double wall_prev = 0;
    if (frame++ % 120 == 0) { // the thread list, every two seconds
        if (DIR* dir = opendir("/proc/self/task")) {
            while (dirent* e = readdir(dir)) {
                const int tid = std::atoi(e->d_name);
                if (tid <= 0 || threads.count(tid))
                    continue;
                char path[64], name[32]{};
                std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
                if (FILE* f = std::fopen(path, "r")) {
                    if (std::fgets(name, sizeof(name), f))
                        name[std::strcspn(name, "\n")] = 0;
                    std::fclose(f);
                }
                threads[tid].name = name;
                threads[tid].tid = tid;
                threads[tid].watch = !std::strcmp(name, "g:main") || !std::strcmp(name, "GPU");
            }
            closedir(dir);
        }
    }
    std::vector<std::pair<double, const T*>> top;
    double all = 0;
    for (auto it = threads.begin(); it != threads.end();) {
        timespec ts;
        const clockid_t clk = clockid_t((~unsigned(it->first) << 3) | 6); // this thread's CPU clock
        if (clock_gettime(clk, &ts) != 0) {
            it = threads.erase(it); // gone
            continue;
        }
        T& t = it->second;
        const double now = double(ts.tv_sec) * 1e3 + double(ts.tv_nsec) / 1e6;
        t.prev = t.cur;
        t.cur = t.last ? now - t.last : 0;
        t.last = now;
        all += t.cur;
        for (int k = 0; k < 2; k++) {
            const unsigned n = ::cpu::direct::ThreadCount(k, t.tid);
            t.n_prev[k] = t.n_cur[k];
            t.n_cur[k] = n - t.n_last[k];
            t.n_last[k] = n;
        }
        if (t.watch) {
            const double w = RunDelayMs(t.tid);
            t.w_prev = t.w_cur;
            t.w_cur = t.w_last ? w - t.w_last : 0;
            t.w_last = w;
        }
        top.emplace_back(t.cur, &t);
        ++it;
    }
    static unsigned c_last[256], c_cur[256], c_prev[256];
    static unsigned long long n_last[256];
    static double n_cur[256], n_prev[256]; // ms inside each call number, all threads together
    static const bool timed = (::cpu::direct::TimeCalls(true), true);
    (void)timed;
    for (unsigned i = 0; i < 256; i++) {
        const unsigned long long n = ::cpu::direct::CallNs(i);
        n_prev[i] = n_cur[i];
        n_cur[i] = double(n - n_last[i]) / 1e6;
        n_last[i] = n;
    }
    for (unsigned i = 0; i < 256; i++) {
        const unsigned n = ::cpu::direct::CallCount(i);
        c_prev[i] = c_cur[i];
        c_cur[i] = n - c_last[i];
        c_last[i] = n;
    }
    if (wall > 22 && wall < 100 && shown < 600) {
        shown++;
        std::sort(top.begin(), top.end(), [](auto& x, auto& y) { return x.first > y.first; });
        std::string s;
        for (size_t i = 0; i < top.size() && i < 5; i++)
        {
            const T& t = *top[i].second;
            s += fmt::format(" {} {:.1f} ({:.1f})", t.name, top[i].first, t.prev);
            if (t.n_cur[0] + t.n_prev[0] + t.n_cur[1] + t.n_prev[1])
                s += fmt::format(" [faults {} ({}), calls {} ({})]", t.n_cur[0], t.n_prev[0], t.n_cur[1], t.n_prev[1]);
            if (t.watch)
                s += fmt::format(" [waited for a core {:.1f} ({:.1f})]", t.w_cur, t.w_prev);
        }
        s += "; system calls by number:";
        for (unsigned i = 0; i < 256; i++)
            if (c_cur[i] >= 20 || c_cur[i] >= c_prev[i] + 10)
                s += fmt::format(" {:#x}: {} ({}) {:.1f} ms ({:.1f})", i, c_cur[i], c_prev[i], n_cur[i], n_prev[i]);
        LOG_INFO("NVN", "late frame: {:.1f} ms after one of {:.1f}; CPU ms of all threads {:.1f}; most (and in the frame before):{}", wall, wall_prev, all, s);
    }
    wall_prev = wall;
}
#endif

// void nvnQueuePresentTexture(NVNqueue*, NVNwindow*, int textureIndex)
void QueuePresentTexture(State& s) {
    const u64 window = s.x[1];
    const u32 index = u32(s.x[2]);
    u64 tex = 0;
    auto& q = HQ();
    {
        std::lock_guard lk(q.mutex);
        auto& w = q.windows[window];
        if (index < w.textures.size())
            tex = w.textures[index];
    }
    TextureInfo t;
    if (tex && QueryTexture(tex, t)) {
        auto& g = gpu::G();
        const gpu::PresentInfo p{g.As().Translate(t.gpu), t.width, t.height, t.width * 4, 1};
        if (DecodeMode() == 1) // after this frame's submit: the decode thread hands it on in order
            DecodePresent(p);
        else
            g.QueuePresent(p);
    }
    hle::LimitFrameRate(); // mua3.ini fps_limit below the game's own rate (a compare otherwise)
    TimelineEvent("present", index);
    const u64 released = HostFence(0); // after the present
    std::lock_guard lk(q.mutex);
    if (auto& w = q.windows[window]; index < w.released.size())
        w.released[index] = released;
    q.presents++;
    const auto now = std::chrono::steady_clock::now();
    if (q.last_present != std::chrono::steady_clock::time_point{})
        q.frame_ms.push_back(std::chrono::duration<float, std::milli>(now - q.last_present).count());

#ifndef _WIN32
    if (!q.frame_ms.empty())
        LateFrameLog(double(q.frame_ms.back()));
#endif
    q.last_present = now;
    if (now - q.fps_t0 > std::chrono::seconds(5)) {
        const double secs = std::chrono::duration<double>(now - q.fps_t0).count();
        auto& g = gpu::G();
        float p50 = 0, p99 = 0, worst = 0, late = 0; // late: the share of frames that took over 20 ms
        if (!q.frame_ms.empty()) {
            std::sort(q.frame_ms.begin(), q.frame_ms.end());
            late = 100.f * float(q.frame_ms.end() - std::upper_bound(q.frame_ms.begin(), q.frame_ms.end(), 20.f)) / float(q.frame_ms.size());
            p50 = q.frame_ms[q.frame_ms.size() / 2];
            p99 = q.frame_ms[q.frame_ms.size() * 99 / 100];
            worst = q.frame_ms.back();
            q.frame_ms.clear();
        }
        std::string drv;
        {
            std::vector<std::pair<u64, int>> v;
            for (int w = 0; w < kWrappedCount; w++)
                if (const u64 ns = g_through_ns[w].exchange(0))
                    v.emplace_back(ns, w);
            std::sort(v.rbegin(), v.rend());
            for (size_t i = 0; i < v.size() && i < 4; i++)
                drv += fmt::format(" {} {:.2f}ms/s x{}", g_driver_name[v[i].second].substr(3), v[i].first / (secs * 1e6),
                                   g_through_calls[v[i].second].exchange(0) / u64(secs));
            for (auto& [ns, w] : v)
                g_through_calls[w].store(0);
        }
        LOG_INFO("NVN", "Presenting: {:.1f} fps (native) gpu busy {:.0f}% (draw {:.0f}%) | frame ms p50 {:.2f} p99 {:.2f} max {:.2f} late {:.1f}% | reg {}/{} cached, {} list grows, {} new lists ({} large) | driver:{}",
                 q.presents / secs, g.busy_ns.exchange(0) / (secs * 1e7), g.draw_ns.exchange(0) / (secs * 1e7),
                 p50, p99, worst, late, g_reg_hits.exchange(0), g_reg_calls.exchange(0), g_list_grows.exchange(0), g_list_new.exchange(0), g_list_new_big.exchange(0), drv);
        q.presents = 0;
        q.fps_t0 = now;
    }
    Return(s, 0);
}

struct Entry {
    std::string_view name;
    recomp::Fn fn;
    int wrapped = -1;    // index into g_driver for pass-through wrappers
    bool record = false; // part of the command recorder
};
#define NVN_ENTRY(NAME) {"nvn" #NAME, NAME, k##NAME}
const Entry kHostFunctions[] = {
    {"nvnDeviceGetTextureHandle", DeviceGetTextureHandle},
    NVN_ENTRY(MemoryPoolInitialize),
    NVN_ENTRY(MemoryPoolFinalize),
    NVN_ENTRY(BufferInitialize),
    NVN_ENTRY(BufferFinalize),
    NVN_ENTRY(TextureInitialize),
    NVN_ENTRY(TextureFinalize),
    NVN_ENTRY(TexturePoolRegisterTexture),
    NVN_ENTRY(SamplerPoolRegisterSampler),
    NVN_ENTRY(TexturePoolInitialize),
    NVN_ENTRY(SamplerPoolInitialize),
#define NVN_RECORD(NAME) {"nvn" #NAME, NAME, k##NAME, true}
    NVN_RECORD(CommandBufferBeginRecording),
    NVN_RECORD(CommandBufferEndRecording),
    NVN_RECORD(QueueSubmitCommands),
    {"nvnCommandBufferCallCommands", NestCommands<kCommandBufferCallCommands>, kCommandBufferCallCommands, true},
    {"nvnCommandBufferCopyCommands", NestCommands<kCommandBufferCopyCommands>, kCommandBufferCopyCommands, true},
    NVN_RECORD(QueueFenceSync),
    NVN_RECORD(SyncWait),
    NVN_RECORD(QueueWaitSync),
    NVN_RECORD(QueueFlush),
    NVN_RECORD(QueueFinish),
    NVN_RECORD(WindowBuilderSetTextures),
    NVN_RECORD(WindowInitialize),
    NVN_RECORD(WindowAcquireTexture),
    NVN_RECORD(QueuePresentTexture),
#undef NVN_RECORD
};
#undef NVN_ENTRY

// ---- decode thread (MUA3_NVN_DECODE=1: ring, =verify: direct plus the ring path compared, unset/0: direct)
// The game's render thread copies each host command's registers and the guest memory the recorder reads (temporaries
// on its stack) into a ring, along with recording boundaries, submits, fences and presents in call order, and goes
// on; the decode thread records them into the same lists and hands submits, fence completions and presents to the GPU
// thread in that order. Calls that return values, run the driver or set state objects stay on the game's thread
// after the ring has drained. Anything wrong on the decode side is logged once and the session goes back to direct.
#ifdef _WIN32
extern "C" __declspec(dllimport) long __stdcall SetThreadDescription(void*, const wchar_t*);
#endif
#ifdef _WIN32
extern "C" __declspec(dllimport) int __stdcall GetThreadPriority(void*);
#endif
#ifdef _WIN32
extern "C" __declspec(dllimport) int __stdcall SetThreadPriority(void*, int);
#endif
constexpr auto kDecodeTimeout = std::chrono::seconds(10); // (decode thread stuck: go back to direct, never hang)
#ifdef _WIN32
extern "C" __declspec(dllimport) int __stdcall GetProcessAffinityMask(void*, unsigned long long*, unsigned long long*);
#endif
#ifdef _WIN32
extern "C" __declspec(dllimport) void* __stdcall GetCurrentProcess();
#endif
// Logical CPUs the process may run on (its affinity mask at startup).
int ProcessCpus() {
    unsigned long long proc = 0, sys = 0;
    return GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) ? std::popcount(proc) : 0;
}
// Default: on with 12+ logical CPUs. The decode thread is one more busy thread (~75%): with all 16 CPUs of an 8-core
// Ryzen it gave +4-14% fps in the heavy Raft fight; on 4 cores with SMT (0xFF00) it gained nothing and cost the GPU
// thread 6-9%. MUA3_NVN_DECODE=0 / 1 / verify overrides.
int ReadDecodeConfig() {
    if (std::getenv("MUA3_NVN_DUMP")) // (the frame dump reads the game's memory at submit time)
        return 0;
    const char* e = std::getenv("MUA3_NVN_DECODE");
    if (!e || !*e)
        return ProcessCpus() >= 12 ? 1 : 0;
    if (std::string_view(e) == "0")
        return 0;
    return std::string_view(e) == "verify" ? 2 : 1;
}
const int g_decode_cfg = ReadDecodeConfig();
void LogDecodeChoice() { // (once, at the first NVN call: logging is up by then)
    static const bool once = [] {
        const char* e = std::getenv("MUA3_NVN_DECODE");
        LOG_INFO("NVN", "NVN decode thread: {} ({} CPUs{})", g_decode_cfg == 2 ? "verify" : g_decode_cfg ? "on" : "off",
                 ProcessCpus(), e && *e ? ", MUA3_NVN_DECODE set" : "");
        return true;
    }();
    (void)once;
}
std::atomic<bool> g_decode_failed{false};
enum DecodeOp : u64 { kDecCommand = 1, kDecBegin, kDecEnd, kDecNest, kDecSubmit, kDecFence, kDecPresent, kDecWrap, kDecBindRun };
struct DecodeRing {
    static constexpr u64 kWords = 1 << 20; // 8 MB: ~10 frames of calls
    std::unique_ptr<u64[]> buf{new u64[kWords]};
    static constexpr u64 kPublishWords = 1024; // (published in batches: one shared-line handover per batch, not per call)
    alignas(64) std::atomic<u64> head{0}; // words published (game's render thread)
    u64 written = 0;                      // words written, published or not (under g_push_lock)
    alignas(64) std::atomic<u64> tail{0}; // words processed (decode thread)
    alignas(64) std::atomic<bool> consumer_idle{false}, producer_waiting{false};
    std::atomic<u64> busy{0}, busy_since{0}, entries{0}; // (diagnostics: the entry being decoded, since when)
    std::mutex mutex;
    std::condition_variable wake_consumer, wake_producer;
};
void DecodeLoop(DecodeRing& r);
DecodeRing& Ring() {
    static DecodeRing* r = [] {
        auto* ring = new DecodeRing;
        // the game's render thread's own priority: busy shader compile threads at load must not starve its recorder
        const int priority = GetThreadPriority(GetCurrentThread());
        std::thread([ring, priority] {
            SetThreadDescription(GetCurrentThread(), L"NVN decode");
            SetThreadPriority(GetCurrentThread(), priority);
            DecodeLoop(*ring);
        }).detach();
        LOG_INFO("NVN", "decode thread: {}", g_decode_cfg == 2 ? "verify (direct, ring path compared)" : "on");
        return ring;
    }();
    return *r;
}
void DecodeFail(const char* why) {
    if (!g_decode_failed.exchange(true))
        LOG_ERROR("NVN", "decode thread: {}; recording on the game's thread from now on", why);
}
// Queues one entry: header word (op | fn << 8 | payload words << 32 | replay << 63), then `a` and `b`.
// (more than one guest thread makes NVN calls at boot: pushes are serialized, in call order)
struct PushLock {
    std::atomic_flag& f;
    explicit PushLock(std::atomic_flag& flag) : f(flag) {
        while (f.test_and_set(std::memory_order_acquire))
            _mm_pause();
    }
    ~PushLock() { f.clear(std::memory_order_release); }
};
std::atomic_flag g_push_lock = ATOMIC_FLAG_INIT;
// Makes everything written visible to the decode thread and wakes it if it sleeps (under g_push_lock).
void DecodePublish(DecodeRing& r) {
    if (r.head.load(std::memory_order_relaxed) == r.written)
        return;
    r.head.store(r.written, std::memory_order_seq_cst);
    if (r.consumer_idle.load(std::memory_order_seq_cst)) {
        std::lock_guard lk(r.mutex);
        r.wake_consumer.notify_one();
    }
}
void FlushBindRunLocked(DecodeRing& r); // (BindTexture run collected on the game's thread, below)
// Waits (game's thread) until the decode thread has processed everything queued. False after kDecodeTimeout.
bool DecodeDrain() {
    DecodeRing& r = Ring();
    u64 h;
    {
        PushLock pl(g_push_lock);
        FlushBindRunLocked(r);
        DecodePublish(r);
        h = r.written;
    }
    for (int k = 0; k < 4000; k++) {
        if (r.tail.load(std::memory_order_acquire) >= h)
            return true;
        _mm_pause();
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::unique_lock lk(r.mutex);
    while (r.tail.load(std::memory_order_acquire) < h) {
        r.producer_waiting.store(true);
        if (r.tail.load(std::memory_order_acquire) >= h)
            break;
        r.wake_producer.wait_for(lk, std::chrono::milliseconds(1));
        if (std::chrono::steady_clock::now() - t0 > kDecodeTimeout) {
            r.producer_waiting.store(false);
            const u64 busy = r.busy.load(), since = r.busy_since.load();
            LOG_ERROR("NVN", "decode thread: drain timed out: {} words behind; on entry op {} fn {} for {:.0f} ms ({} entries done)",
                      h - r.tail.load(), busy & 0xFF, (busy >> 8) & 0xFFFF,
                      since ? double(NowNs() - since) / 1e6 : 0.0, r.entries.load());
            return false;
        }
    }
    r.producer_waiting.store(false);
    return true;
}
int DecodeMode() {
    LogDecodeChoice();
    if (!g_decode_cfg)
        return 0;
    if (g_decode_failed.load(std::memory_order_relaxed)) {
        static std::atomic<bool> drained{false}; // (whatever was queued before the failure still goes first)
        if (!drained.exchange(true) && !DecodeDrain())
            LOG_ERROR("NVN", "decode thread: not draining; continuing without it");
        return 0;
    }
    return g_decode_cfg;
}
bool DecodeVerifying() {
    return DecodeMode() == 2;
}
// BindTexture calls in a row (same command buffer, stage and slot within 32 bits) collected on the game's thread and
// queued as one kDecBindRun entry: cb, the first bind's x[4..7] and float registers (what the direct recorder keeps
// of them), then (stage << 32 | slot, handle) per bind. Under g_push_lock; flushed before anything else is queued.
struct BindRun {
    u64 cb = 0;
    int fn = -1;
    bool replay = false;
    u32 n = 0;                 // binds
    u64 head[7]{};             // cb, x[4..7], v01, v23 of the first bind
    u64 pairs[2 * 256]{};
};
BindRun g_bind_run;
bool DecodeRunsOn() {
    static const bool on = [] {
        const char* e = std::getenv("MUA3_NVN_DECODE_RUNS");
        return !(e && *e == '0');
    }();
    return on;
}
void DecodePushLocked(DecodeRing& r, u64 op, u64 fn, bool replay, const u64* a, u32 na, const u64* b, u32 nb);
void FlushBindRunLocked(DecodeRing& r) {
    BindRun& br = g_bind_run;
    if (!br.n)
        return;
    const u32 n = br.n;
    br.n = 0;
    DecodePushLocked(r, kDecBindRun, u64(br.fn), br.replay, br.head, 7, br.pairs, 2 * n);
}
void DecodePush(u64 op, u64 fn, bool replay, const u64* a, u32 na, const u64* b = nullptr, u32 nb = 0) {
    DecodeRing& r = Ring();
    PushLock pl(g_push_lock);
    FlushBindRunLocked(r);
    DecodePushLocked(r, op, fn, replay, a, na, b, nb);
}
void DecodePushLocked(DecodeRing& r, u64 op, u64 fn, bool replay, const u64* a, u32 na, const u64* b, u32 nb) {
    const u64 len = 1 + u64(na) + nb, h = r.written, pos = h % DecodeRing::kWords;
    const bool wrap = pos + len > DecodeRing::kWords;
    const u64 need = len + (wrap ? DecodeRing::kWords - pos : 0);
    auto room = [&] { return DecodeRing::kWords - (h - r.tail.load(std::memory_order_acquire)) >= need; };
    if (!room()) { // full: only the game's thread waits, never the decode thread
        DecodePublish(r);
        for (int k = 0; k < 4000 && !room(); k++)
            _mm_pause();
        const auto t0 = std::chrono::steady_clock::now();
        std::unique_lock lk(r.mutex);
        while (!room()) {
            r.producer_waiting.store(true);
            if (room())
                break;
            r.wake_producer.wait_for(lk, std::chrono::milliseconds(1));
            if (std::chrono::steady_clock::now() - t0 > kDecodeTimeout) {
                r.producer_waiting.store(false);
                return DecodeFail("ring full for 10 s");
            }
        }
        r.producer_waiting.store(false);
    }
    u64 at = h;
    if (wrap) {
        r.buf[pos] = kDecWrap;
        at += DecodeRing::kWords - pos;
    }
    u64* w = &r.buf[at % DecodeRing::kWords];
    w[0] = op | fn << 8 | u64(na + nb) << 32 | u64(replay) << 63;
    std::memcpy(w + 1, a, na * 8);
    if (nb)
        std::memcpy(w + 1 + na, b, nb * 8);
    r.written = at + len;
    // submits, fences and presents go at once (the GPU thread waits for them); everything else in batches
    if ((op >= kDecSubmit && op <= kDecPresent) || r.written - r.head.load(std::memory_order_relaxed) >= DecodeRing::kPublishWords)
        DecodePublish(r);
}
// A Generic call on the game's thread. Host commands are copied to the ring with the guest memory the recorder would
// read, in the order it reads it; everything else runs directly once the ring has drained.
bool DecodeCommand(State& s, int fn, int mode) {
    const GenericSlot& g = g_generic[fn];
    if (g.kind != Kind::Command || !g.host || g.objects) {
        if (!DecodeDrain())
            DecodeFail("not draining");
        return false;
    }
    const bool replay = g_sink.load() != nullptr;
    if (g.tex_bind && (s.x[1] | s.x[2]) >> 32 == 0 && DecodeRunsOn()) {
        DecodeRing& r = Ring();
        PushLock pl(g_push_lock);
        BindRun& br = g_bind_run;
        if (br.n && (br.cb != s.x[0] || br.fn != fn || br.replay != replay || br.n == 256))
            FlushBindRunLocked(r);
        if (!br.n) {
            br.cb = s.x[0], br.fn = fn, br.replay = replay;
            br.head[0] = s.x[0];
            for (int k = 0; k < 4; k++)
                br.head[1 + k] = s.x[4 + k];
            br.head[5] = u64(u32(s.v[0].lo)) | u64(u32(s.v[1].lo)) << 32;
            br.head[6] = u64(u32(s.v[2].lo)) | u64(u32(s.v[3].lo)) << 32;
        }
        br.pairs[2 * br.n] = s.x[1] << 32 | s.x[2];
        br.pairs[2 * br.n + 1] = s.x[3];
        br.n++;
        return mode == 1;
    }
    u64 mem[256];
    u32 nm = 0;
    if (g.rts) {
        for (u64 i = 0; i < u32(s.x[1]) && i < 8; i++)
            mem[nm++] = recomp::Rd<u64>(s, s.x[2] + i * 8);
        if (replay) { // the textures as they are now (SnapTexture; the direct path's layout)
            const u32 n = nm;
            for (u32 i = 0; i < n; i++, nm += kTextureSnapshotWords)
                SnapTexture(s, mem[i], mem + nm);
            SnapTexture(s, s.x[4], mem + nm);
            nm += kTextureSnapshotWords;
        }
    }
    if (replay)
        for (int k = 0; k < 2; k++)
            if (g.copy_tex[k] >= 0) {
                SnapTexture(s, s.x[g.copy_tex[k]], mem + nm);
                nm += kTextureSnapshotWords;
            }
    if (g.shaders) {
        const u32 at = nm;
        for (u64 i = 0; i < u32(s.x[1]) && i < 8; i++) {
            mem[nm++] = recomp::Rd<u64>(s, s.x[2] + i * 16);
            mem[nm++] = recomp::Rd<u64>(s, s.x[2] + i * 16 + 8);
        }
        if (mode == 1)
            gpu::shader::AnticipatePrograms(std::span<const u64>(mem + at, nm - at));
    }
    if (replay)
        for (int k = 0; k < 2; k++)
            if (g.copy_region[k] >= 0) {
                const u64 r = s.x[g.copy_region[k]];
                for (u32 o = 0; o < 24; o += 8)
                    mem[nm++] = r ? recomp::Rd<u64>(s, r + o) : 0;
            }
    if (replay)
        for (int k = 0; k < 2; k++)
            if (g.copy_view[k] >= 0) {
                const u64 v = s.x[g.copy_view[k]];
                for (u32 o = 0; o < 40; o += 8)
                    mem[nm++] = v ? recomp::Rd<u64>(s, v + o) : 0;
            }
    if (replay && g.raw_ptr >= 0 && s.x[g.raw_ptr]) {
        const u32 raw_n = g.raw_count >= 0 ? std::min<u32>(u32(s.x[g.raw_count]), 32) : 1;
        for (u32 o = 0; o < raw_n * g.raw_elem && nm < 256; o += 8)
            mem[nm++] = recomp::Rd<u64>(s, s.x[g.raw_ptr] + o);
    }
    u64 regs[10];
    std::memcpy(regs, s.x, 64);
    regs[8] = u64(u32(s.v[0].lo)) | u64(u32(s.v[1].lo)) << 32;
    regs[9] = u64(u32(s.v[2].lo)) | u64(u32(s.v[3].lo)) << 32;
    DecodePush(kDecCommand, u64(fn), replay, regs, 10, mem, nm);
    return mode == 1;
}
void DecodeBegin(u64 cb) {
    DecodePush(kDecBegin, 0, false, &cb, 1);
}
void DecodeEnd(u64 cb, u64 handle) {
    const u64 a[2] = {cb, handle};
    DecodePush(kDecEnd, 0, false, a, 2);
}
void DecodeNest(u64 cb, u64 count, const u64* handles, size_t n) {
    const u64 a[2] = {cb, count};
    DecodePush(kDecNest, 0, false, a, 2, handles, u32(n));
}
void DecodeSubmit(const std::vector<u64>& handles) {
    DecodePush(kDecSubmit, 0, false, handles.data(), u32(handles.size()));
}
void DecodeFence(u64 seq) {
    DecodePush(kDecFence, 0, false, &seq, 1);
}
void DecodePresent(const gpu::PresentInfo& p) {
    const u64 a[3] = {p.cpu_addr, u64(p.width) | u64(p.height) << 32, u64(p.stride) | u64(p.format) << 32};
    DecodePush(kDecPresent, 0, false, a, 3);
}

// verify: the direct path's submits, compared with the decode thread's own recording of the same calls
Recording& VRec() {
    static Recording r;
    return r;
}
struct VerifyQueue {
    std::mutex mutex;
    std::deque<std::vector<ReplaySpan>> submits;
};
VerifyQueue& VQ() {
    static VerifyQueue q;
    return q;
}
void VerifyPush(const std::vector<ReplaySpan>& flat) {
    auto& q = VQ();
    std::lock_guard lk(q.mutex);
    if (q.submits.size() < 64)
        q.submits.push_back(flat);
}
std::string CompareCommands(const Command& a, const Command& b) {
    if (a.fn != b.fn || a.name != b.name)
        return fmt::format("command {} vs {}", a.name, b.name);
    for (int k = 0; k < 8; k++)
        if (a.x[k] != b.x[k])
            return fmt::format("x[{}] {:#x} vs {:#x}", k, a.x[k], b.x[k]);
    for (int k = 0; k < 4; k++)
        if (a.v[k] != b.v[k])
            return fmt::format("v[{}] {:#x} vs {:#x}", k, a.v[k], b.v[k]);
    auto words = [](const auto& w) {
        std::string t;
        for (u64 v : w)
            t += fmt::format(" {:#x}", v);
        return t;
    };
    if (!std::equal(a.extra.begin(), a.extra.end(), b.extra.begin(), b.extra.end()))
        return fmt::format("{} extra:{} vs{}", a.name, words(a.extra), words(b.extra));
    if (!std::equal(a.raw.begin(), a.raw.end(), b.raw.begin(), b.raw.end()))
        return fmt::format("{} raw:{} vs{}", a.name, words(a.raw), words(b.raw));
    if (a.objects.size() != b.objects.size())
        return fmt::format("objects ({} vs {})", a.objects.size(), b.objects.size());
    for (size_t i = 0; i < a.objects.size(); i++) {
        const auto &oa = a.objects[i], &ob = b.objects[i];
        if (oa.size() != ob.size())
            return fmt::format("object {} calls ({} vs {})", i, oa.size(), ob.size());
        for (size_t j = 0; j < oa.size(); j++)
            if (oa[j].name != ob[j].name || std::memcmp(oa[j].x, ob[j].x, sizeof(oa[j].x)) ||
                std::memcmp(oa[j].v, ob[j].v, sizeof(oa[j].v)) || oa[j].handles != ob[j].handles)
                return fmt::format("object {} call {}", i, j);
    }
    return {};
}
void VerifySubmit(const std::vector<ReplaySpan>& decoded) {
    static u64 submits = 0, identical = 0, mismatches = 0;
    static bool reported = false;
    std::vector<ReplaySpan> direct;
    {
        auto& q = VQ();
        std::lock_guard lk(q.mutex);
        if (q.submits.empty()) {
            if (!reported)
                LOG_ERROR("NVN", "decode verify: no direct submit to compare with"), reported = true;
            return;
        }
        direct = std::move(q.submits.front());
        q.submits.pop_front();
    }
    submits++;
    std::vector<const Command*> a, b;
    for (const auto& sp : direct)
        for (size_t i = sp.begin; i < sp.end; i++)
            a.push_back(&(*sp.list)[i]);
    for (const auto& sp : decoded)
        for (size_t i = sp.begin; i < sp.end; i++)
            b.push_back(&(*sp.list)[i]);
    std::string why;
    size_t at = 0;
    for (; at < a.size() && at < b.size() && why.empty(); at++)
        why = CompareCommands(*a[at], *b[at]);
    if (why.empty() && a.size() != b.size())
        why = fmt::format("{} vs {} commands", a.size(), b.size()), at = std::min(a.size(), b.size()) + 1;
    if (why.empty())
        identical++;
    else if (mismatches++ < 8)
        LOG_ERROR("NVN", "decode verify: submit {} differs at command {} of {}: {} (x {:#x} {:#x} {:#x})", submits, at - 1,
                  a.size(), why, at && at <= a.size() ? a[at - 1]->x[1] : 0, at && at <= a.size() ? a[at - 1]->x[2] : 0,
                  at && at <= a.size() ? a[at - 1]->x[3] : 0);
    if (submits % 600 == 0)
        LOG_INFO("NVN", "decode verify: {} of {} submits identical", identical, submits);
}

// The decode thread's side of a command: what Generic's fast path does on the game's thread, from the copied words.
struct DecodeCtx {
    u64 cb = 0;
    std::vector<Command>* list = nullptr;
    u64 recorded = 0, heads = 0, bt[3] = {};
};
void DecodeRecordCommand(Recording& rec, DecodeCtx& d, int I, bool replay, const u64* w, u32 n, bool live) {
    const GenericSlot& g = g_generic[I];
    const u64* x = w;
    const u64* mem = w + 10;
    u32 m = 0;
    if (d.cb != x[0] || !d.list) {
        std::lock_guard lk(rec.mutex);
        d.list = &rec.open[x[0]];
        d.cb = x[0];
    }
    auto& list = *d.list;
    if (g.tex_bind && !list.empty() && (x[1] | x[2]) >> 32 == 0) {
        Command& b = list.back();
        if (b.fn == I) {
            const u32 k = b.v[3];
            const u64 w0 = x[1] << 32 | x[2];
            if (k < 3) {
                b.x[2 + 2 * k] = w0;
                b.x[3 + 2 * k] = x[3];
            } else {
                b.raw.push_back(w0);
                b.raw.push_back(x[3]);
            }
            b.v[3] = k + 1;
            if (live && (++d.bt[k < 3 ? 0 : k < 5 ? 1 : 2], ((d.bt[0] + d.bt[1] + d.bt[2]) & 1023) == 0)) {
                for (int j = 0; j < 3; j++)
                    g_bt_batched[j].fetch_add(d.bt[j], std::memory_order_relaxed);
                d.bt[0] = d.bt[1] = d.bt[2] = 0;
            }
            return;
        }
    }
    if (live && list.size() == list.capacity())
        g_list_grows.fetch_add(1, std::memory_order_relaxed);
    Command& c = list.emplace_back();
    c.fn = I;
    c.name = g.name;
    std::memcpy(c.x, x, 64);
    c.v[0] = u32(x[8]), c.v[1] = u32(x[8] >> 32), c.v[2] = u32(x[9]), c.v[3] = u32(x[9] >> 32);
    if (g.tex_bind) {
        c.v[3] = 1;
        if (live && (++d.heads & 1023) == 0)
            g_bt_heads.fetch_add(1024, std::memory_order_relaxed);
    }
    if (g.rts) {
        u32 n = 0;
        for (u64 i = 0; i < u32(x[1]) && i < 8; i++, n++)
            c.extra.push_back(mem[m++]);
        if (replay)
            for (u32 i = 0; i < (n + 1) * kTextureSnapshotWords; i++)
                c.extra.push_back(mem[m++]);
    }
    if (replay)
        for (int k = 0; k < 2; k++)
            if (g.copy_tex[k] >= 0)
                for (u32 i = 0; i < kTextureSnapshotWords; i++)
                    c.extra.push_back(mem[m++]);
    if (g.shaders)
        for (u64 i = 0; i < u32(x[1]) && i < 8; i++) {
            c.extra.push_back(mem[m++]);
            c.extra.push_back(mem[m++]);
        }
    if (g.program && replay && x[1]) { // (state object shadows live in the game-thread recorder, set in call order)
        auto& sh = Rec();
        std::lock_guard lk(sh.mutex);
        if (auto it = sh.shadow.find(x[1]); it != sh.shadow.end())
            for (const Command& sc : it->second)
                if (g_generic[sc.fn].shaders && sc.extra.size() >= 2)
                    c.extra.assign(sc.extra.begin(), sc.extra.begin() + 2);
    }
    if (replay)
        for (int k = 0; k < 2; k++)
            if (g.copy_region[k] >= 0)
                for (u32 o = 0; o < 24; o += 8)
                    c.raw.push_back(mem[m++]);
    if (replay)
        for (int k = 0; k < 2; k++)
            if (g.copy_view[k] >= 0)
                for (u32 o = 0; o < 40; o += 8)
                    c.raw.push_back(mem[m++]);
    if (replay && g.raw_ptr >= 0 && x[g.raw_ptr]) {
        c.raw.reserve(c.raw.size() + (n - 10 - m));
        while (10 + m < n)
            c.raw.push_back(mem[m++]);
    }
    if (live && (++d.recorded & 4095) == 0)
        rec.recorded.fetch_add(4096, std::memory_order_relaxed);
}
void DecodeEntry(DecodeCtx& d, u64 h, const u64* p) {
    const u64 op = h & 0xFF, fn = (h >> 8) & 0xFFFF;
    const u32 n = u32(h >> 32) & 0x7FFFFFFF;
    const bool replay = (h >> 63) != 0, live = g_decode_cfg == 1;
    Recording& rec = live ? Rec() : VRec();
    switch (op) {
    case kDecCommand:
        return DecodeRecordCommand(rec, d, int(fn), replay, p, n, live);
    case kDecBindRun: { // one BindTexture command per bind, as the game made them (the recorder merges the run)
        u64 regs[10] = {p[0], 0, 0, 0, p[1], p[2], p[3], p[4], p[5], p[6]};
        for (u32 i = 7; i + 1 < n; i += 2) {
            regs[1] = p[i] >> 32, regs[2] = p[i] & 0xFFFFFFFFu, regs[3] = p[i + 1];
            DecodeRecordCommand(rec, d, int(fn), replay, regs, 10, live);
        }
        return;
    }
    case kDecBegin:
        return BeginRecord(rec, p[0]);
    case kDecEnd:
        return EndRecord(rec, p[0], p[1]);
    case kDecNest: {
        Command c;
        c.x[0] = p[0], c.x[1] = p[1];
        for (u32 i = 2; i < n; i++)
            c.extra.push_back(p[i]);
        return NestRecord(rec, std::move(c));
    }
    case kDecSubmit: {
        const std::vector<u64> handles(p, p + n);
        if (live)
            SubmitHandles(rec, nullptr, handles, true);
        else
            VerifySubmit(SubmitHandles(rec, nullptr, handles, false));
        return;
    }
    case kDecFence:
        if (live)
            FenceDone(p[0]);
        return;
    case kDecPresent:
        if (live)
            gpu::G().QueuePresent({p[0], u32(p[1]), u32(p[1] >> 32), u32(p[2]), u32(p[2] >> 32)});
        return;
    default:
        throw std::runtime_error(fmt::format("bad ring entry {:#x}", h));
    }
}
void DecodeLoop(DecodeRing& r) {
    DecodeCtx d;
    u64 t = 0;
    for (;;) {
        u64 h = r.head.load(std::memory_order_acquire);
        if (t == h) {
            // idle: spin a while by the clock (the next batch is usually well under 150 us away; waking a sleeping
            // decode thread cost the game's render thread ~2%), then sleep until woken
            const u64 spin_until = NowNs() + 150000;
            for (int k = 0; t == h; k++) {
                _mm_pause();
                h = r.head.load(std::memory_order_acquire);
                if ((k & 63) == 63 && NowNs() > spin_until)
                    break;
            }
            if (t == h) {
                std::unique_lock lk(r.mutex);
                r.consumer_idle.store(true, std::memory_order_seq_cst);
                r.wake_consumer.wait_for(lk, std::chrono::milliseconds(50),
                                         [&] { return r.head.load(std::memory_order_seq_cst) != t; });
                r.consumer_idle.store(false);
                continue;
            }
        }
        // a published batch; tail goes back to the game's thread at the end of it (and every few thousand words of a
        // long one, so a full ring frees up while it is decoded)
        r.busy_since.store(NowNs(), std::memory_order_relaxed);
        u64 stored = t, entries = 0;
        while (t != h) {
            const u64 pos = t % DecodeRing::kWords, hw = r.buf[pos];
            if ((hw & 0xFF) == kDecWrap) {
                t += DecodeRing::kWords - pos;
                continue;
            }
            const u32 n = u32(hw >> 32) & 0x7FFFFFFF;
            r.busy.store(hw, std::memory_order_relaxed);
            try {
                DecodeEntry(d, hw, &r.buf[pos + 1]);
            } catch (const std::exception& e) {
                DecodeFail(e.what());
            }
            entries++;
            t += 1 + n;
            if (t == h || t - stored >= 4096) {
                stored = t;
                r.tail.store(t, std::memory_order_seq_cst);
                if (r.producer_waiting.load(std::memory_order_seq_cst)) {
                    std::lock_guard lk(r.mutex);
                    r.wake_producer.notify_all();
                }
            }
        }
        if (stored != t) { // (the batch ended on a wrap marker)
            r.tail.store(t, std::memory_order_seq_cst);
            if (r.producer_waiting.load(std::memory_order_seq_cst)) {
                std::lock_guard lk(r.mutex);
                r.wake_producer.notify_all();
            }
        }
        r.busy_since.store(0, std::memory_order_relaxed);
        r.entries.fetch_add(entries, std::memory_order_relaxed);
    }
}

} // namespace

std::mutex g_resolved_mutex;
std::unordered_map<std::string, u64>& Resolved() { // every name seen, -> driver address
    static std::unordered_map<std::string, u64> m;
    return m;
}

void ResolveMissing(State& s, recomp::Fn lookup, u64 lookup_pc, u64 device,
                    const std::function<void(const char*, u64)>& found) {
    for (const auto& e : kHostFunctions) {
        const std::string name(e.name);
        {
            std::lock_guard lk(g_resolved_mutex);
            if (Resolved().count(name))
                continue;
        }
        // the name goes on the guest stack below sp (free space at a call boundary)
        const u64 str = (s.sp - 0x400) & ~u64(15);
        for (size_t i = 0; i <= name.size(); i++)
            recomp::Wr<recomp::u8>(s, str + i, i < name.size() ? recomp::u8(name[i]) : 0);
        State saved;
        std::memcpy(&saved, &s, sizeof(State));
        s.x[0] = device;
        s.x[1] = str;
        s.x[30] = kHostReturn;
        s.sp = str - 0x100;
        s.pc = lookup_pc;
        lookup(s);
        const u64 ptr = s.pc == kHostReturn ? s.x[0] : 0;
        const u64 icount = s.icount;
        std::memcpy(&s, &saved, sizeof(State));
        s.icount = icount;
        if (ptr)
            found(name.c_str(), ptr);
    }
}

std::atomic<long long> g_learn_until_ms{0};

void TimelineEvent(const char* what, u64 arg) {
    static const u64 at = [] {
        const char* e = std::getenv("MUA3_NVN_TIMELINE");
        return e ? std::strtoull(e, nullptr, 10) * 1000000000ull : 0;
    }();
    if (!at)
        return;
    struct Ev {
        u64 t;
        u32 tid;
        const char* what;
        u64 arg;
    };
    static std::mutex m;
    static std::vector<Ev> evs;
    static const u64 t0 = NowNs();
    static bool done = false;
    const u64 t = NowNs();
    if (done || t - t0 < at)
        return;
    std::lock_guard lk(m);
    if (done)
        return;
    evs.push_back({t, u32(GetCurrentThreadId()), what, arg});
    if (evs.size() >= 3000) {
        done = true;
        std::ofstream f("nvn_timeline.txt");
        for (const Ev& e : evs)
            f << fmt::format("{:.3f} {} {} {:#x}\n", (e.t - evs[0].t) / 1e6, e.tid, e.what, e.arg);
        LOG_INFO("NVN", "wrote nvn_timeline.txt");
    }
}

void SetReplaySink(std::function<void(std::vector<ReplaySpan>&&)> sink) {
    g_sink = new std::function<void(std::vector<ReplaySpan>&&)>(std::move(sink)); // lives for the process
}

bool QueryTexture(u64 texture, TextureInfo& out) {
    auto& o = Obj();
    std::lock_guard lk(o.mutex);
    auto t = o.textures.find(texture);
    if (t == o.textures.end())
        return false;
    auto p = o.pools.find(t->second.pool);
    if (p == o.pools.end())
        return false;
    const TextureDesc& d = t->second;
    out = {TextureVa(p->second, d), d.width, d.height, d.depth, d.levels, d.format, d.target};
    return true;
}

bool QueryState(u64 object, std::string_view setter, u64 x[8], u32 v[4]) {
    auto& rec = Rec();
    std::lock_guard lk(rec.mutex);
    auto it = rec.shadow.find(object);
    if (it == rec.shadow.end())
        return false;
    for (auto c = it->second.rbegin(); c != it->second.rend(); ++c)
        if (g_generic[c->fn].name == setter) {
            std::memcpy(x, c->x, sizeof(c->x));
            std::memcpy(v, c->v, sizeof(c->v));
            return true;
        }
    return false;
}

u64 QueryProgramCode(u64 program) {
    auto& rec = Rec();
    std::lock_guard lk(rec.mutex);
    auto it = rec.shadow.find(program);
    if (it == rec.shadow.end())
        return 0;
    for (const Command& c : it->second)
        if (g_generic[c.fn].shaders && !c.extra.empty())
            return c.extra[0];
    return 0;
}

u64 QueryTexturePool(u64 pool) {
    auto& o = Obj();
    std::lock_guard lk(o.mutex);
    auto it = o.texture_pools.find(pool);
    return it == o.texture_pools.end() ? 0 : it->second;
}

recomp::Fn Find(std::string_view name, recomp::Fn driver, u64 pc) {
    {
        std::lock_guard lk(g_resolved_mutex);
        Resolved().emplace(std::string(name), pc);
    }
    const Entry* entry = nullptr;
    for (const auto& e : kHostFunctions)
        if (e.name == name)
            entry = &e;
    if (driver && (!entry || driver != entry->fn)) {
        std::lock_guard lk(g_names_mutex);
        Driver().emplace(std::string(name), DriverEntry{driver, pc}); // the getters wrappers call
    }
    if (!entry && driver) {
        Kind kind;
        if (!GenericKind(name, kind))
            return nullptr;
        for (int i = 0; i < g_generic_count; i++) // resolved again: reuse its slot (never wrap a wrapper)
            if (g_generic[i].name == name)
                return driver == kGenericFns[i] || g_generic[i].driver == driver ? kGenericFns[i] : nullptr;
        const int i = g_generic_count++;
        if (i >= kGenericSlots)
            return nullptr;
        GenericSlot& g = g_generic[i];
        g.name = std::string(name);
        LOG_INFO("NVN", "recorder slot {} = {}", i, name); // (profiles show Generic<slot>)
        g.driver = driver;
        g.kind = kind;
        g.draw = name.find("CommandBufferDraw") != std::string_view::npos;
        g.indirect = g.draw && name.find("Indirect") != std::string_view::npos;
        g.dispatch = name.find("DispatchCompute") != std::string_view::npos;
        g.defaults = name.find("SetDefaults") != std::string_view::npos;
        g.shaders = name == "nvnProgramSetShaders";
        g.rts = name == "nvnCommandBufferSetRenderTargets";
        g.tex_bind = kind == Kind::Command && name == "nvnCommandBufferBindTexture";
        if (name == "nvnCommandBufferCopyBufferToTexture") // (cb, src, dst, dstView, dstRegion, flags)
            g.copy_view[0] = 3, g.copy_region[0] = 4, g.copy_tex[0] = 2;
        else if (name == "nvnCommandBufferCopyTextureToBuffer") // (cb, src, srcView, srcRegion, dst, flags)
            g.copy_view[0] = 2, g.copy_region[0] = 3, g.copy_tex[0] = 1;
        else if (name == "nvnCommandBufferCopyTextureToTexture") // (cb, src, srcView, srcRegion, dst, dstView, dstRegion, flags)
            g.copy_view[0] = 2, g.copy_region[0] = 3, g.copy_view[1] = 5, g.copy_region[1] = 6, g.copy_tex[0] = 1,
            g.copy_tex[1] = 4;
        if (kind == Kind::Command) {
            // exactly what the host encoder implements; the driver records the rest into its command memory, which
            // is never submitted (the queue, fences and present are host functions)
            static const std::set<std::string_view> host = {
                "BindProgram", "BindUniformBuffer", "BindStorageBuffer", "BindTexture", "BindImage", "BindVertexBuffer",
                "BindVertexAttribState", "BindVertexStreamState", "SetRenderTargets", "SetViewports", "SetDepthRanges",
                "SetScissors", "SetScissor", "BindBlendState", "BindColorState", "BindChannelMaskState",
                "BindDepthStencilState", "BindPolygonState", "BindMultisampleState", "Barrier", "SetDepthBounds",
                "SetPatchSize", "SetShaderScratchMemory", "SetRenderEnable", "SetRenderEnableConditional",
                "SetStencilRef", "SetStencilValueMask", "SetStencilMask", "SetPolygonOffsetClamp", "SetPrimitiveRestart",
                "SetTexturePool", "SetSamplerPool", "ClearColor", "ClearDepthStencil", "DrawArrays", "DrawElements",
                "DrawElementsBaseVertex", "DrawElementsIndirect", "DrawArraysIndirect", "DispatchCompute",
                "CopyBufferToBuffer", "CopyBufferToTexture", "CopyTextureToBuffer", "SetCopyRowStride",
                "SetCopyImageStride", "ReportCounter"};
            g.host = host.count(name.substr(16)) != 0;
        }
        for (std::string_view k : {"SetBlendEnable", "SetChannelMask", "SetStencilFunc", "SetStencilOp", "SetStencilMask",
                                   "SetStencilValueMask", "SetStencilRef"})
            g.indexed |= kind == Kind::Setter && name.find(k) != std::string_view::npos;
        auto raw = [&](int ptr, int count, u32 elem, bool objects) {
            g.raw_ptr = ptr, g.raw_count = count, g.raw_elem = elem, g.objects = objects;
        };
        if (name == "nvnCommandBufferSetViewports" || name == "nvnCommandBufferSetScissors")
            raw(3, 2, 16, false); // (cb, first, count, float/int[4] array)
        else if (name == "nvnCommandBufferSetDepthRanges")
            raw(3, 2, 8, false);
        else if (name == "nvnCommandBufferBindVertexAttribState")
            raw(2, 1, 4, false); // (cb, count, NVNvertexAttribState array): decoded from the raw words
        else if (name == "nvnCommandBufferBindVertexStreamState")
            raw(2, 1, 8, false);
        else if (name == "nvnCommandBufferClearColor")
            raw(2, -1, 16, false); // (cb, index, const float rgba[4], mask)
        else if (name == "nvnCommandBufferBindProgram")
            g.program = true;
        else if (name.substr(0, 20) == "nvnCommandBufferBind" && name.ends_with("State"))
            raw(1, -1, 32, false); // Bind{Blend,Color,ChannelMask,DepthStencil,Polygon,Multisample}State(cb, state)
        return kGenericFns[i];
    }
    if (!entry)
        return nullptr;
    if (entry->wrapped >= 0) {
        if (driver == entry->fn) // resolved again after the swap
            return entry->fn;
        if (!driver) // wrappers need the driver's code to run
            return nullptr;
        if (!g_driver[entry->wrapped]) {
            g_driver[entry->wrapped] = driver;
            g_driver_name[entry->wrapped] = entry->name;
        }
    }
    return entry->fn;
}

} // namespace hle::nvn
