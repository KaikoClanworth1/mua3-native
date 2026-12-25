// The Vulkan renderer's compute side: the game's compute dispatches, the guest memory they write kept resident on
// the GPU (with its copy-back to guest memory), indirect draw helpers and the culling pass the host does itself.
// The logic follows gpu/d3d11/renderer_d3d11.cpp (ComputeBuffer, Reupload, readbacks, Dispatch, EmulateCullingGs).
#include <algorithm>
#include <cstring>

#include "core/memory.h"
#include "gpu/vulkan/renderer_vk.h"

namespace gpu {

using namespace vk;

// ================================================================ resident buffers
bool VulkanRenderer::MakeGpuBuf(GpuBuf& b, u32 capacity) {
    static u64 next_uid = 1;
    b.uid = next_uid++;
    b.capacity = capacity;
    // also a vertex / index / indirect buffer: draws read compute results (skinning, particles) straight from here
    b.buf = MakeBuffer(capacity, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                     VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
                                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
    return b.buf.buffer != VK_NULL_HANDLE;
}

void VulkanRenderer::FreeGpuBuf(GpuBuf& b) {
    for (auto& [k, v] : b.views)
        if (v)
            Cur().retired_buffer_views.push_back(v);
    b.views.clear();
    Retire(b.buf);
}

void VulkanRenderer::Reupload(GpuBuf& b, bool all, u32 from) {
    auto& g = G();
    std::vector<std::pair<u32, u32>> runs;
    if (all) {
        b.snapshot.resize(b.size, 0);
        if (!from)
            b.cpu_ranges.clear();
        for (u64 off = from; off < b.size;) {
            u64 run = 0;
            const u64 cpu = g.As().TranslateRun(b.addr + off, run);
            if (!cpu || !run)
                break;
            const u64 n = std::min<u64>(run, b.size - off);
            b.cpu_ranges.push_back({u32(off), cpu, n});
            off += n;
        }
        runs.push_back({from, b.size - from});
        if (!from)
            b.cpu_pages.clear();
        b.page_serial.resize((b.size + 0xFFF) >> 12, 0);
    } else {
        runs = std::move(b.cpu_pages);
        b.cpu_pages.clear();
        CollectCpuWrites(b.cpu_ranges, runs);
        if (runs.empty())
            return;
        std::sort(runs.begin(), runs.end());
        size_t n = 0;
        for (auto& r : runs) {
            if (n && runs[n - 1].first + runs[n - 1].second >= r.first)
                runs[n - 1].second = std::max(runs[n - 1].second, r.first + r.second - runs[n - 1].first);
            else
                runs[n++] = r;
        }
        runs.resize(n);
    }
    // Copy-backs issued before this upload must not write their (older) GPU data over these pages.
    b.serial++;
    compute_epoch_++;
    for (auto [off, n] : runs) {
        if (off >= b.size)
            continue;
        n = std::min(n, b.size - off);
        g.ReadGpuPartial(b.addr + off, b.snapshot.data() + off, n);
        prof_.upload_bytes += n;
        UploadTo(b.buf, off, n, b.snapshot.data() + off);
        for (u32 p = off >> 12; n && p <= (off + n - 1) >> 12 && p < b.page_serial.size(); p++)
            b.page_serial[p] = b.serial;
    }
    for (auto& r : b.cpu_ranges)
        g.Mem().TrackWrites(r.cpu, r.size, 1);
    b.stale = false;
}

void VulkanRenderer::FlushGpuBuf(GpuBuf& b, const char* why) {
    if (b.gpu_dirty)
        QueueReadback(b);
    if (b.in_flight) { // blocks until the GPU has run everything recorded before the copy
        const auto t0 = std::chrono::steady_clock::now();
        PollReadbacks(true, &b);
        readback_waits_++;
        WaitCost& w = result_waits_[why];
        w.count++;
        w.ns += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    }
}

VulkanRenderer::GpuBuf* VulkanRenderer::ComputeBuffer(u64 addr, u32 size) {
    BeginFrame();
    GpuBuf* e = nullptr;
    for (auto& b : gbufs_)
        if (b->addr == addr && !b->retired)
            e = b.get();
    // A window inside a larger resident buffer is served by that buffer (the caller binds it with the buffer's own
    // base and size, and the kernel's address lookup lands in the right place).
    if (!e || size > e->size) {
        GpuBuf* best = nullptr;
        for (auto& b : gbufs_)
            if (!b->retired && b->addr <= addr && addr + size <= b->addr + b->size && (!best || b->size > best->size))
                best = b.get();
        if (best) {
            e = best;
            addr = e->addr;
            size = e->size;
        }
    }
    // Windows that partly overlap resident buffers (a particle pool: many windows over one region, each dispatch a
    // different one): one buffer over the union of them all, filled on the GPU from the old buffers' results, so
    // nothing waits.
    if (!(e && e->addr <= addr && addr + size <= e->addr + e->size)) {
        u64 lo = addr, hi = addr + u64(size);
        std::vector<GpuBuf*> parts;
        for (bool grew = true; grew;) { // (the union can reach further buffers)
            grew = false;
            for (auto& b : gbufs_) {
                if (b->retired || b->addr >= hi || lo >= b->addr + b->size || std::find(parts.begin(), parts.end(), b.get()) != parts.end())
                    continue;
                parts.push_back(b.get());
                if (b->addr < lo || b->addr + b->size > hi) {
                    lo = std::min(lo, b->addr);
                    hi = std::max(hi, b->addr + b->size);
                    grew = true;
                }
            }
        }
        // (one buffer at the same address that is just smaller: the grow path below keeps it)
        const bool same_start = parts.size() == 1 && parts[0]->addr == addr;
        if (!parts.empty() && !same_start && hi - lo <= (64u << 20)) {
            auto nb = std::make_unique<GpuBuf>();
            nb->addr = lo;
            nb->size = u32(hi - lo);
            if (MakeGpuBuf(*nb, u32(common::AlignUp(nb->size, 1u << 16)))) {
                // Pages the CPU wrote into a part whose results are newer than guest memory: guest memory wins there
                // again after the parts' results are copied in (as Reupload does for a single buffer).
                std::vector<std::pair<u32, u32>> cpu_runs;
                for (GpuBuf* b : parts)
                    if (b->gpu_dirty || b->in_flight) {
                        std::vector<std::pair<u32, u32>> r = std::move(b->cpu_pages);
                        b->cpu_pages.clear();
                        CollectCpuWrites(b->cpu_ranges, r);
                        for (auto [o, n] : r)
                            cpu_runs.push_back({u32(b->addr - lo) + o, n});
                    }
                Reupload(*nb, true); // guest memory over the whole union (and its write tracking)
                VkCommandBuffer cmd = Cur().draw;
                for (GpuBuf* b : parts) {
                    if (b->gpu_dirty || b->in_flight) { // results not in guest memory yet: they come from the GPU
                        EndPass("buffers merged");
                        const VkBufferCopy region{0, b->addr - lo, b->size};
                        vkCmdCopyBuffer(cmd, b->buf.buffer, nb->buf.buffer, 1, &region);
                        BufferBarrier(cmd);
                        nb->dirty_lo = std::min(nb->dirty_lo, u32(b->addr - lo));
                        nb->dirty_hi = std::max(nb->dirty_hi, u32(b->addr - lo) + b->size);
                        nb->gpu_dirty = true; // (the merged buffer copies them back; copy-backs in flight still land)
                    }
                    nb->gpu_written = nb->gpu_written || b->gpu_written;
                    b->gpu_dirty = false;
                    b->retired = true;
                }
                for (auto [o, n] : cpu_runs) {
                    n = std::min(n, nb->size - std::min(o, nb->size));
                    if (n)
                        UploadTo(nb->buf, o, n, nb->snapshot.data() + o);
                }
                if (nb->gpu_dirty)
                    gpu_dirty_any_ = true;
                nb->last_use = frame_counter_;
                static u64 merges = 0;
                if (++merges <= 8 || (merges & (merges - 1)) == 0)
                    LOG_INFO("Vulkan", "compute windows merged ({} so far): {} buffers -> {:#x}+{:#x}", merges, parts.size(), lo, hi - lo);
                GpuBuf* m = nb.get();
                gbuf_lo_ = std::min(gbuf_lo_, m->addr), gbuf_hi_ = std::max(gbuf_hi_, m->addr + m->size);
                gbufs_.push_back(std::move(nb));
                return m;
            }
        }
    }
    // Another resident buffer overlapping this one: land its results and re-upload both from guest memory. One that
    // lies entirely inside this range is retired: from now on its windows are served by this buffer.
    for (auto& b : gbufs_) {
        if (b->retired || b.get() == e || b->addr >= addr + size || addr >= b->addr + b->size)
            continue;
        if (addr <= b->addr && b->addr + b->size <= addr + size)
            b->retired = true;
        if (Once("gbufoverlap"))
            LOG_WARN("Vulkan", "compute buffers overlap: {:#x}+{:#x} and {:#x}+{:#x}", addr, size, b->addr, b->size);
        FlushGpuBuf(*b, "compute buffers that overlap");
        b->stale = true;
        if (e)
            e->stale = true;
    }
    if (e && size > e->capacity) { // grow on the GPU: the old contents move by a copy, nothing waits
        GpuBuf grown;
        if (MakeGpuBuf(grown, u32(common::AlignUp(size, 1u << 16)))) {
            EndPass("buffer grown");
            VkCommandBuffer cmd = Cur().draw;
            const VkBufferCopy region{0, 0, e->size};
            vkCmdCopyBuffer(cmd, e->buf.buffer, grown.buf.buffer, 1, &region);
            BufferBarrier(cmd);
            FreeGpuBuf(*e);
            e->buf = grown.buf;
            e->capacity = grown.capacity;
        }
    }
    if (!e) {
        auto nb = std::make_unique<GpuBuf>();
        nb->addr = addr;
        if (!MakeGpuBuf(*nb, u32(common::AlignUp(size, 1u << 16))))
            return nullptr;
        nb->stale = true;
        e = nb.get();
        gbufs_.push_back(std::move(nb));
    }
    e->last_use = frame_counter_;
    if (size > e->size) {
        // Bound larger than before: only the new tail comes from guest memory (the rest holds the kernels' results;
        // re-uploading it all would first have to wait for them to copy back).
        const u32 old = e->size;
        e->size = size;
        gbuf_lo_ = std::min(gbuf_lo_, e->addr), gbuf_hi_ = std::max(gbuf_hi_, e->addr + e->size);
        if (!e->stale)
            Reupload(*e, true, old);
    }
    if (e->stale) { // full re-upload: the GPU's results have to reach guest memory first
        FlushGpuBuf(*e, "a compute buffer uploaded whole again");
        Reupload(*e, true);
        return e;
    }
    // CPU writes: upload just those pages (results for other pages stay on the GPU; see ApplyReadback).
    bool cpu_wrote = !e->cpu_pages.empty();
    for (auto& r : e->cpu_ranges)
        cpu_wrote = cpu_wrote || G().Mem().ConsumeDirty(r.cpu, r.size, 1);
    if (cpu_wrote)
        Reupload(*e, false);
    return e;
}

VulkanRenderer::GpuBuf* VulkanRenderer::ResidentBuffer(u64 addr, u64 size) {
    for (auto& bp : gbufs_) {
        GpuBuf& b = *bp;
        if (b.retired || !b.gpu_written || addr < b.addr || addr + size > b.addr + b.size)
            continue;
        if (ComputeBuffer(b.addr, b.size) != &b) // picks up CPU writes; never reallocates (size fits)
            return nullptr;
        return &b;
    }
    return nullptr;
}

// Texel buffer over memory a compute kernel wrote: a typed view of the resident copy (null if there is none).
VkBufferView VulkanRenderer::ComputeBufferView(u64 gpu_va, u64 size, VkFormat format, u32 bpb) {
    if (!bpb || !size || format == VK_FORMAT_UNDEFINED || gbufs_.empty())
        return VK_NULL_HANDLE;
    auto view = [&](GpuBuf& b) -> VkBufferView {
        const u64 off = gpu_va - b.addr;
        // (debug: MUA3_VK_TEXEL_ALIGN=<bytes> stands in for a driver with a coarser rule, e.g. 64)
        static const u64 forced = [] {
            const char* e = std::getenv("MUA3_VK_TEXEL_ALIGN");
            return e ? u64(std::max(std::atoi(e), 1)) : 1ull;
        }();
        if (off % bpb || off % std::max<u64>(limits_.minTexelBufferOffsetAlignment, forced))
            return VK_NULL_HANDLE;
        const u64 key = off ^ (size << 27) ^ (u64(format) << 54);
        auto& v = b.views[key];
        if (!v) {
            if (!FormatHas(format, 0, VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT))
                return VK_NULL_HANDLE;
            VkBufferViewCreateInfo bvi{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
            bvi.buffer = b.buf.buffer;
            bvi.format = format;
            bvi.offset = off;
            bvi.range = std::min<u64>(size, u64(limits_.maxTexelBufferElements) * bpb);
            if (vkCreateBufferView(dev_, &bvi, nullptr, &v) != VK_SUCCESS)
                v = VK_NULL_HANDLE;
        }
        return v;
    };
    bool overlaps = false;
    for (auto& bp : gbufs_) {
        GpuBuf& b = *bp;
        if (b.retired || !b.gpu_written || gpu_va >= b.addr + b.size || b.addr >= gpu_va + size)
            continue;
        overlaps = true;
        if (gpu_va < b.addr || gpu_va + size > b.addr + b.size)
            continue;
        if (ComputeBuffer(b.addr, b.size) != &b)
            return VK_NULL_HANDLE;
        if (const VkBufferView v = view(b))
            return v;
        return CopiedTableView(b, gpu_va, size, format, bpb);
    }
    // A texel buffer that straddles compute buffers (particle pools): one resident buffer over the range, merged on
    // the GPU, instead of landing the compute results on the CPU for an upload (a blocking wait).
    if (overlaps && size <= (64u << 20))
        if (GpuBuf* m = ComputeBuffer(gpu_va, u32(size)); m && m->addr <= gpu_va && gpu_va + size <= m->addr + m->size) {
            m->gpu_written = true; // (its contents are now what the texture reads)
            if (const VkBufferView v = view(*m))
                return v;
            return CopiedTableView(*m, gpu_va, size, format, bpb);
        }
    return VK_NULL_HANDLE;
}

// A table inside a kernel's resident buffer at an offset the driver takes no view at (a phone's alignment rule for
// texel buffers): a buffer of its own, filled by a copy on the GPU whenever the resident buffer changed. Reading
// it from guest memory instead would first wait for the GPU to finish everything recorded so far.
VkBufferView VulkanRenderer::CopiedTableView(GpuBuf& b, u64 gpu_va, u64 size, VkFormat format, u32 bpb) {
    size = std::min<u64>(size, u64(limits_.maxTexelBufferElements) * bpb);
    if (!size || bpb == 12 || !FormatHas(format, 0, VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT))
        return VK_NULL_HANDLE;
    CopiedTable& t = copied_tables_[(gpu_va * 0x9E3779B97F4A7C15ull) ^ (size << 20) ^ u64(format)];
    if (!t.view || t.size != size) {
        BeginFrame();
        if (t.view)
            Cur().retired_buffer_views.push_back(t.view), t.view = VK_NULL_HANDLE;
        if (t.buf.buffer)
            Retire(t.buf);
        t.buf = MakeBuffer(common::AlignUp(size, 16), VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
        VkBufferViewCreateInfo bvi{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
        bvi.buffer = t.buf.buffer;
        bvi.format = format;
        bvi.range = size;
        if (!t.buf.buffer || vkCreateBufferView(dev_, &bvi, nullptr, &t.view) != VK_SUCCESS) {
            t.view = VK_NULL_HANDLE;
            return VK_NULL_HANDLE;
        }
        t.size = size;
        t.source_uid = 0;
        if (Once(fmt::format("copiedtable{:x}", gpu_va)))
            LOG_INFO("Vulkan", "table {:#x} ({} bytes) inside a kernel's buffer at {:#x}: served by a copy on the GPU (no view at offset {:#x})", gpu_va, size,
                     b.addr, gpu_va - b.addr);
    }
    if (t.source_uid != b.uid || t.source_stamp != b.Stamp() || t.source_offset != gpu_va - b.addr) {
        EndPass("table copied from a kernel's buffer");
        VkCommandBuffer cmd = Cur().draw;
        const VkBufferCopy region{gpu_va - b.addr, 0, size};
        GpuMark(7, "between passes: tables copied from kernels' buffers");
        vkCmdCopyBuffer(cmd, b.buf.buffer, t.buf.buffer, 1, &region);
        BufferBarrier(cmd);
        GpuMark(1);
        t.source_uid = b.uid, t.source_stamp = b.Stamp(), t.source_offset = gpu_va - b.addr;
        table_copies_++;
    }
    t.last_use = frame_counter_;
    return t.view;
}

// ================================================================ copy-backs to guest memory
void VulkanRenderer::QueueReadback(GpuBuf& b) {
    BeginFrame();
    // Only the bytes the kernels' windows cover (a pool of many windows is one buffer; a frame writes a few of them).
    u32 lo = b.dirty_lo & ~0xFFFu, hi = u32(std::min<u64>(b.size, common::AlignUp(u64(b.dirty_hi), 0x1000)));
    if (lo >= hi)
        lo = 0, hi = b.size;
    b.dirty_lo = ~0u, b.dirty_hi = 0;
    // Debug: MUA3_VK_VERIFY_COPYBACK=1 copies the whole buffer and reports changes outside those bytes.
    static const bool verify = std::getenv("MUA3_VK_VERIFY_COPYBACK") != nullptr;
    Readback rb{&b, {}, b.size, b.serial, lo, hi, batch_};
    if (verify)
        lo = 0, hi = b.size;
    for (size_t k = 0; k < staging_pool_.size(); k++)
        if (staging_pool_[k].size >= b.size) {
            rb.staging = staging_pool_[k];
            staging_pool_.erase(staging_pool_.begin() + k);
            break;
        }
    if (!rb.staging.buffer)
        rb.staging = MakeBuffer(b.capacity, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true);
    EndPass("copy-back queued");
    copybacks_queued_++;
    copyback_bytes_ += hi - lo;
    const VkBufferCopy region{lo, lo, hi - lo};
    GpuMark(4, "between passes: copies of kernel results for the copy-back");
    vkCmdCopyBuffer(Cur().draw, b.buf.buffer, rb.staging.buffer, 1, &region);
    GpuMark(1);
    b.in_flight++;
    b.gpu_dirty = false;
    readbacks_.push_back(rb);
}

void VulkanRenderer::ApplyReadback(GpuBuf& b, const u8* now, u32 size, u32 serial, u32 from, u32 to) {
    const ProfScope prof(prof_.apply);
    auto& g = G();
    size = std::min<u32>(std::min(size, to), u32(b.snapshot.size()));
    prof_.readback_bytes += size > from ? size - from : 0;
    // CPU writes made meanwhile survive (only words the kernels changed are written); those pages re-upload later.
    CollectCpuWrites(b.cpu_ranges, b.cpu_pages);
    u8* old = b.snapshot.data();
    u32 lo = ~0u, hi = 0;
    u32 run = ~0u;
    auto flush = [&](u32 end) {
        g.WriteGpu(b.addr + run, now + run, end - run);
        std::memcpy(old + run, now + run, end - run);
        copyback_bytes_written_ += end - run;
        lo = std::min(lo, run);
        hi = std::max(hi, end);
        run = ~0u;
    };
    for (u32 page = from >> 12; page * 0x1000u < size; page++) {
        const u32 pbeg = page * 0x1000u, pend = std::min(size, pbeg + 0x1000u);
        if (page < b.page_serial.size() && b.page_serial[page] > serial)
            continue; // re-uploaded from guest memory after this copy was taken: guest data is newer
        copyback_pages_++;
        b.stat_pages++;
        if (std::memcmp(now + pbeg, old + pbeg, pend - pbeg) == 0)
            continue;
        copyback_pages_changed_++;
        b.stat_changed++;
        u32 off = pbeg;
        for (; off + 4 <= pend; off += 4) { // runs of changed 32-bit words are written back
            if (run == ~0u && off + 16 <= pend && (off & 15) == 0) { // (sixteen unchanged bytes at a time)
                u64 a[2], c[2];
                std::memcpy(a, now + off, 16);
                std::memcpy(c, old + off, 16);
                if (a[0] == c[0] && a[1] == c[1]) {
                    off += 12;
                    continue;
                }
            }
            u32 x, y;
            std::memcpy(&x, now + off, 4);
            std::memcpy(&y, old + off, 4);
            if (x != y) {
                if (run == ~0u)
                    run = off;
            } else if (run != ~0u) {
                flush(off);
            }
        }
        if (run != ~0u) // (runs end at page boundaries)
            flush(off);
    }
    static const bool verify = std::getenv("MUA3_VK_VERIFY_COPYBACK") != nullptr;
    if (verify) { // (the whole buffer was copied: nothing outside the kernels' windows should have changed)
        static u64 outside = 0, checked = 0;
        const u32 all = std::min<u32>(b.size, u32(b.snapshot.size()));
        for (u32 page = 0; page * 0x1000u < all; page++) {
            const u32 pbeg = page * 0x1000u, pend = std::min(all, pbeg + 0x1000u);
            if ((pbeg >= from && pend <= size) || (page < b.page_serial.size() && b.page_serial[page] > serial))
                continue;
            checked++;
            if (std::memcmp(now + pbeg, old + pbeg, pend - pbeg) != 0) {
                if (++outside <= 20 || (outside & (outside - 1)) == 0)
                    LOG_ERROR("Vulkan", "copy-back check: buffer {:#x}+{:#x} changed at {:#x}, outside the copied bytes {:#x}..{:#x} ({} so far)", b.addr,
                              b.size, pbeg, from, to, outside);
                g.WriteGpu(b.addr + pbeg, now + pbeg, pend - pbeg);
                std::memcpy(old + pbeg, now + pbeg, pend - pbeg);
                lo = std::min(lo, pbeg), hi = std::max(hi, pend);
            }
        }
        if (checked && (frame_counter_ % 600) == 0 && Once(fmt::format("cbv{}", frame_counter_)))
            LOG_INFO("Vulkan", "copy-back check: {} pages outside the copied bytes compared so far, {} changed", checked, outside);
    }
    b.stat_copies++;
    b.unchanged_copies = lo < hi ? 0 : std::min<u32>(b.unchanged_copies + 1, 1u << 20);
    if (lo < hi) {
        MarkTexturesDirty(b.addr + lo, hi - lo);
        for (auto& r : b.cpu_ranges) // our own writes dirtied the pages
            g.Mem().TrackWrites(r.cpu, r.size, 1);
    }
}

void VulkanRenderer::PollReadbacks(bool wait, const GpuBuf* until) {
    size_t need = wait && !until ? readbacks_.size() : 0;
    if (until)
        for (size_t i = 0; i < readbacks_.size(); i++)
            if (readbacks_[i].b == until)
                need = std::max(need, i + 1);
    while (!readbacks_.empty()) {
        Readback rb = readbacks_.front();
        // A newer copy of the same buffer supersedes this one (it contains every change made since).
        bool superseded = false;
        for (size_t i = 1; i < readbacks_.size() && !superseded; i++)
            superseded = readbacks_[i].b == rb.b && readbacks_[i].lo <= rb.lo && readbacks_[i].hi >= rb.hi;
        if (!superseded) {
            if (!BatchDone(rb.batch)) {
                if (!need)
                    break;
                WaitBatch(rb.batch); // (may submit what was recorded so far)
            }
            SyncForRead(rb.staging);
            ApplyReadback(*rb.b, rb.staging.map, rb.size, rb.serial, rb.lo, rb.hi);
        }
        rb.b->in_flight--;
        staging_pool_.push_back(rb.staging);
        readbacks_.pop_front();
        if (need)
            need--;
    }
    while (staging_pool_.size() > 96) { // (the pool keeps what a frame's copy-backs need)
        Retire(staging_pool_.front());
        staging_pool_.erase(staging_pool_.begin());
    }
}

void VulkanRenderer::SyncGuest(u64 gpu_va, u64 size, const char* why) {
    if ((!gpu_dirty_any_ && readbacks_.empty()) || gpu_va >= gbuf_hi_ || gpu_va + size <= gbuf_lo_)
        return;
    for (size_t i = 0; i < gbufs_.size(); i++) {
        GpuBuf* b = gbufs_[i].get();
        if ((b->in_flight || b->gpu_dirty) && gpu_va < b->addr + b->size && b->addr < gpu_va + size)
            FlushGpuBuf(*b, why);
    }
}

// ================================================================ dispatch
void VulkanRenderer::Dispatch(const ComputeLaunch& l) {
    const ProfScope prof(prof_.dispatch);
    auto& g = G();
    const u32* const grid = l.grid;
    if (!grid[0] || !grid[1] || !grid[2])
        return;
    BeginFrame();
    // ---- program and launch shape
    const u64 prog = l.program;
    const u64 key = prog ^ (u64(l.block[0]) << 40) ^ (u64(l.block[1]) << 50) ^ (u64(l.block[2]) << 56) ^ (u64(l.shared_bytes) << 20);
    Shader* base = nullptr;
    if (auto it = compute_by_key_.find(key); it != compute_by_key_.end()) {
        base = it->second;
    } else {
        // Compute programs have no header: put them behind a zeroed one like the graphics stages'.
        std::vector<u8> buf(0x50 + 0x40000, 0);
        size_t got = g.ReadGpuPartial(prog, buf.data() + 0x50, 0x40000);
        if (got < 0x10)
            return;
        const size_t whole = shader::ProgramSize(buf.data(), 0x50 + got); // (with the header in front)
        got = WatchCode(prog, whole > 0x50 ? whole - 0x50 : got);
        shader::TranslateOptions opt;
        opt.block[0] = l.block[0], opt.block[1] = l.block[1], opt.block[2] = l.block[2];
        opt.shared_bytes = l.shared_bytes;
        std::vector<u8> cb1;
        if (l.cb_size[1]) { // jump tables for indirect branches
            cb1.assign(l.cb_size[1], 0);
            g.ReadGpuPartial(l.cb_addr[1], cb1.data(), cb1.size());
            opt.cbuf1 = cb1.data();
            opt.cbuf1_size = u32(cb1.size());
        }
        base = BuildShader(shader::Stage::Compute, buf.data(), 0x50 + got, &opt);
        compute_by_key_[key] = base;
    }
    if (!base || !base->ok) {
        if (Once("csfail"))
            LOG_WARN("Vulkan", "compute dispatches skipped: a kernel could not be built (what it computes is missing)");
        return;
    }
    // Debug: MUA3_VK_SKIP_CS=<hash> leaves one kernel's dispatches out (to see on screen what it computes).
    static const u64 skip_cs = [] {
        const char* e = std::getenv("MUA3_VK_SKIP_CS");
        return e ? std::strtoull(e, nullptr, 16) : 0ull;
    }();
    if (skip_cs && base->hash == skip_cs)
        return;
    // ---- constant buffers (the launch's slots) and textures
    ConstBufferBinding cb[18]{};
    for (u32 i = 0; i < 8; i++)
        cb[i] = {l.cb_size[i] != 0, l.cb_addr[i], l.cb_size[i]};
    static thread_local StageTextures tex;
    ReadStageTextures(*base, cb, l.tic_base, tex);
    u32 tu = 0, ts = 0;
    IntegerTextures(*base, tex, tu, ts);
    // The global memory helpers over the windows this dispatch binds (the table read again below), not all 8: a far
    // smaller kernel for the driver's compiler. Not with images, which take the windows after these.
    u32 windows = 0;
    if (narrow_gmem_ && base->info.uses_gmem && base->info.images.empty() && l.cb_size[0] >= 0x310 + 16 * shader::kGmemWindows) {
        u32 table[shader::kGmemWindows][4];
        g.ReadGpu(l.cb_addr[0] + 0x310, table, sizeof(table));
        for (u32 i = 0; i < shader::kGmemWindows; i++) {
            const u64 a = (u64(table[i][1]) << 32) | table[i][0];
            const u32 size = u32(common::AlignUp(table[i][2], 4));
            if (a && size && size <= (64u << 20))
                windows = i + 1;
        }
    }
    u32 fixed = 0, orders[32]; // big kernels: the table buffers' component orders are written into the variant
    if (base->big_text)
        for (auto& t : base->info.textures)
            if (t.dim == shader::TexDim::Buffer && t.slot < 32 && tex.have[t.slot]) {
                fixed |= 1u << t.slot;
                orders[t.slot] = Tic{tex.tic[t.slot]}.Swizzle();
            }
    Shader* cs = GetVariant(base, 0, tu, ts, windows, fixed, orders);
    if (!cs->ok)
        return;
    if (!AwaitBuild(cs->pipe_state)) { // (its pipeline is still with a worker thread, or the driver refused it)
        if (cs->pipe_state.load(std::memory_order_acquire) == kBuilding)
            waiting_dispatches_++;
        return;
    }
    const bool log = Once(fmt::format("dispatch{:x}", key)) && (dispatches_ < 4000 || base->big_text);
    if (log && base->big_text) // (what a big kernel works on: its tables)
        for (auto& t : base->info.textures)
            if (t.slot < 32 && tex.have[t.slot]) {
                const Tic tic{tex.tic[t.slot]};
                LOG_INFO("Vulkan", "  kernel {:016x} table {}: {:#x}, format {:#x}, {} wide", cs->hash, t.slot, tic.Address(), tic.Format(), tic.Width());
            }
    if (log)
        LOG_INFO("Vulkan", "dispatch {:#x} cs {:016x} grid {}x{}x{} block {}x{}x{} shared {:#x}", prog, cs->hash, grid[0], grid[1], grid[2],
                 l.block[0], l.block[1], l.block[2], l.shared_bytes);
    u32 drv[kDriverBytes / 4]{};
    StageInput in;
    in.cb = cb, in.tic_base = l.tic_base, in.tsc_base = l.tsc_base, in.textures = &tex;
    // ---- global memory windows: NVN's storage buffer table in c0 at 0x310 ({address lo, hi, size, -} each)
    PollReadbacks(false);
    GpuBuf* win[shader::kGmemWindows]{};
    u64 win_at[shader::kGmemWindows]{}; // the windows as the game gave them (a kernel writes inside its own windows)
    u32 win_bytes[shader::kGmemWindows]{};
    if (cs->info.uses_gmem && l.cb_size[0] >= 0x310 + 16 * shader::kGmemWindows) {
        u32 table[shader::kGmemWindows][4];
        g.ReadGpu(l.cb_addr[0] + 0x310, table, sizeof(table));
        for (u32 i = 0; i < shader::kGmemWindows; i++) {
            const u64 a = (u64(table[i][1]) << 32) | table[i][0];
            const u32 size = u32(common::AlignUp(table[i][2], 4));
            if (!a || !size || size > (64u << 20))
                continue;
            GpuBuf* w = ComputeBuffer(a, size);
            if (!w)
                continue;
            win[i] = w;
            win_at[i] = a, win_bytes[i] = size;
            drv[kDrvGmem + i * 4] = u32(w->addr);
            drv[kDrvGmem + i * 4 + 1] = u32(w->addr >> 32);
            drv[kDrvGmem + i * 4 + 2] = w->size; // (the buffer may be a larger one containing this window: its own range)
            if (log)
                LOG_INFO("Vulkan", "  memory window {}: {:#x} size {:#x}", i, a, size);
        }
    }
    // ---- images: mapped as extra memory windows over their guest storage
    u32 next_window = 0;
    while (next_window < shader::kGmemWindows && win[next_window])
        next_window++;
    for (u32 k = 0; k < cs->info.images.size() && k < 8; k++) {
        u32 h = 0, tic_words[8]{};
        g.ReadGpu(l.cb_addr[kTextureHandleCb] + cs->info.images[k], &h, 4);
        g.ReadGpu(l.tic_base + u64(h & 0xFFFFF) * 32, tic_words, 32);
        const Tic tic{tic_words};
        const u32 fmt = tic.Format(), rt = tic.RType();
        const u32 mode = fmt == 0x03 ? 1u : fmt == 0x01 ? 2u : (fmt == 0x08 && rt == 2) ? 3u : fmt == 0x0F ? 4u
                       : fmt == 0x0C && rt == 7 ? 5u : fmt == 0x04 ? 6u : fmt == 0x21 ? 7u : 0u;
        const u32 bpb = mode == 2 ? 16 : (mode == 1 || mode == 6) ? 8 : 4;
        const u32 w = tic.Width(), hgt = tic.Type() == 0 ? 1 : tic.Height(), dep = tic.Type() == 2 ? tic.Depth() : 1;
        // The same small-image block shrinking as a texture's level 0.
        u32 bh = tic.BlockHeight(), bd = tic.BlockDepth();
        while (bh > 0 && (8u << (bh - 1)) >= hgt)
            bh--;
        while (bd > 0 && (1u << (bd - 1)) >= dep)
            bd--;
        const u64 size = BlockLinearSize(w, hgt, dep, bpb, bh, bd);
        if (!mode || next_window >= shader::kGmemWindows || size > (64u << 20)) {
            if (Once(fmt::format("imgstore{:#x}{}", fmt, rt)))
                LOG_WARN("Vulkan", "compute image store: format {:#x}/{} not handled, or no free window", fmt, rt);
            continue;
        }
        const u64 a = tic.Address();
        GpuBuf* gw = ComputeBuffer(a, u32(size));
        if (!gw)
            continue;
        const u32 i = next_window++;
        win[i] = gw;
        win_at[i] = a, win_bytes[i] = u32(size);
        drv[kDrvGmem + i * 4] = u32(gw->addr);
        drv[kDrvGmem + i * 4 + 1] = u32(gw->addr >> 32);
        drv[kDrvGmem + i * 4 + 2] = gw->size;
        drv[kDrvImage + k * 4] = u32(a);
        drv[kDrvImage + k * 4 + 1] = u32(a >> 32);
        drv[kDrvImage + k * 4 + 2] = w | (hgt << 16);
        drv[kDrvImage + k * 4 + 3] = dep | (mode << 16) | (bh << 24) | (bd << 28);
    }
    // Two windows served by one buffer (adjacent guest ranges that were merged): both describe the same range, and the
    // kernel's lookup takes the first window that contains an address, so the later slot is given no range.
    for (u32 i = 0; i < shader::kGmemWindows; i++) {
        if (!win[i])
            continue;
        bool dup = false;
        for (u32 j = 0; j < i; j++)
            dup |= win[j] == win[i];
        if (dup) {
            drv[kDrvGmem + i * 4 + 2] = 0;
        } else {
            in.uav[i] = win[i]->buf.buffer;
            in.uav_size[i] = win[i]->capacity;
        }
    }
    // ---- what the kernel samples (render targets included: none is being drawn into from here on)
    EndPass("kernel");
    draw_targets_ = {};
    static thread_local StageResources res;
    bool depth_in_place = false;
    PrepareStage(*cs, in, drv, res, depth_in_place);
    const VkDescriptorSet set = BindStage(*cs, in, drv, res);
    EndPass("kernel");
    VkCommandBuffer cmd = Cur().draw;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cs->pipeline);
    if (set)
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cs->pipeline_layout, 0, 1, &set, res.dyn_count, res.dyn_offsets);
    if (gpu_times_) {
        if (!gpu_costs_.count(0xC000000000000000ull ^ cs->hash))
            gpu_costs_[0xC000000000000000ull ^ cs->hash].name = fmt::format("kernel {:016x} (of {:016x})", cs->hash, base->hash);
        GpuMark(0xC000000000000000ull ^ cs->hash);
    }
    vkCmdDispatch(cmd, grid[0], grid[1], grid[2]);
    BufferBarrier(cmd);
    GpuMark(1);
    dispatches_++;
    if (cs->info.writes_gmem)
        g.BumpMemEpoch(); // (what was uploaded from that memory by address is no longer known to be current)
    // ---- results stay on the GPU (the CPU and host-side reads see them after the copy-back: Present, SyncGuest)
    for (u32 i = 0; i < shader::kGmemWindows && cs->info.writes_gmem; i++) {
        GpuBuf* w = win[i];
        if (!w)
            continue;
        w->gpu_written = true;
        w->gpu_dirty = true;
        gpu_dirty_any_ = true;
        w->gpu_writes++;
        compute_epoch_++;
        const u32 at = u32(std::min<u64>(win_at[i] > w->addr ? win_at[i] - w->addr : 0, w->size));
        w->dirty_lo = std::min(w->dirty_lo, at);
        w->dirty_hi = std::max(w->dirty_hi, u32(std::min<u64>(u64(at) + win_bytes[i], w->size)));
    }
}

// ================================================================ indirect quads
bool VulkanRenderer::PrepareQuadIndirect(GpuBuf& args, u32 off, u32& slot_offset) {
    if (quad_failed_)
        return false;
    QuadSlot& q = quad_slots_[args.addr + off];
    if (q.last_frame == 0) { // new: a slot of its own (the last one is shared by whatever does not fit)
        if (!quad_free_.empty())
            q.slot = quad_free_.back(), quad_free_.pop_back();
        else
            q.slot = std::min(quad_next_++, kQuadSlots - 1);
    }
    q.last_frame = frame_counter_ + 1;
    slot_offset = q.slot * kQuadSlotBytes;
    if (q.buf_uid == args.uid && q.stamp == args.Stamp() && q.slot != kQuadSlots - 1)
        return true; // (converted since the buffer last changed)
    if (!RunQuadHelper(args, off, q.slot))
        return false;
    q.buf_uid = args.uid, q.stamp = args.Stamp();
    quad_late_++;
    return true;
}

// Before a pass begins: the argument blocks drawn from lately whose buffers changed are converted now, outside it.
void VulkanRenderer::ConvertStaleQuads() {
    if (quads_checked_epoch_ == compute_epoch_ || quad_slots_.empty() || quad_failed_ || !quad_args_cs_)
        return;
    quads_checked_epoch_ = compute_epoch_;
    for (auto it = quad_slots_.begin(); it != quad_slots_.end();) {
        QuadSlot& q = it->second;
        if (q.last_frame + 120 < frame_counter_) { // not drawn from for a while: its slot is free again
            if (q.slot != kQuadSlots - 1)
                quad_free_.push_back(q.slot);
            it = quad_slots_.erase(it);
            continue;
        }
        const u64 addr = it->first;
        ++it;
        if (q.last_frame + 2 < frame_counter_ || q.slot == kQuadSlots - 1)
            continue;
        GpuBuf* b = ResidentBuffer(addr, 16);
        if (!b || (q.buf_uid == b->uid && q.stamp == b->Stamp()))
            continue;
        if (RunQuadHelper(*b, u32(addr - b->addr), q.slot)) {
            q.buf_uid = b->uid, q.stamp = b->Stamp();
            quad_early_++;
        }
    }
}

bool VulkanRenderer::RunQuadHelper(GpuBuf& args, u32 off, u32 slot) {
    if (quad_failed_)
        return false;
    constexpr u32 kQuads = 1u << 17;
    if (!quad_args_cs_) {
        // {count, instances, first, base instance} of a quad draw -> an indexed draw's {index count, instances, first
        // index, vertex offset, first instance} over the fixed list below
        static const char* const src =
            "cbuffer Params : register(b0) {\n    uint4 params;\n};\n"
            "ByteAddressBuffer a : register(t0);\nRWByteAddressBuffer o : register(u0);\n"
            "[numthreads(1, 1, 1)]\nvoid main(uint3 ltid : SV_GroupThreadID, uint3 gid : SV_GroupID) {\n"
            "    uint count = a.Load(params.x);\n"
            "    uint instances = a.Load(params.x + 4u);\n"
            "    uint first = a.Load(params.x + 8u);\n"
            "    uint base = a.Load(params.x + 12u);\n"
            "    o.Store(params.y, count / 4u * 6u);\n"
            "    o.Store(params.y + 4u, instances);\n"
            "    o.Store(params.y + 8u, 0u);\n"
            "    o.Store(params.y + 12u, first);\n"
            "    o.Store(params.y + 16u, base);\n}\n";
        quad_args_cs_ = std::make_unique<Shader>();
        quad_args_cs_->stage = shader::Stage::Compute;
        quad_args_cs_->hash = 0x51554144; // ("QUAD", for the log and dumps)
        // (a tiny kernel, built in place: in the workers' queue it would stand behind whatever they are building)
        build_inline_ = true;
        quad_args_cs_->plain_sets = true;
        quad_args_cs_->ok = Compile(*quad_args_cs_, src);
        build_inline_ = false;
        if (!quad_args_cs_->ok || !quad_args_cs_->pipeline) {
            quad_failed_ = true;
            LOG_WARN("Vulkan", "indirect quad draws (particles) are read back instead: their helper kernel did not build");
            return false;
        }
        quad_args_buf_ = MakeBuffer(kQuadSlots * kQuadSlotBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, false);
        quad_index_buf_ = MakeBuffer(u64(kQuads) * 6 * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
        VkBuffer sb;
        u64 so;
        u32* idx = reinterpret_cast<u32*>(Stage(u64(kQuads) * 6 * 4, sb, so));
        for (u32 q = 0; q < kQuads; q++) {
            const u32 b = q * 4;
            const u32 six[6] = {b, b + 1, b + 2, b, b + 2, b + 3};
            std::memcpy(idx + size_t(q) * 6, six, sizeof(six));
        }
        const VkBufferCopy region{so, 0, u64(kQuads) * 6 * 4};
        vkCmdCopyBuffer(Cur().upload, sb, quad_index_buf_.buffer, 1, &region);
    }
    Frame& f = Cur();
    Shader& s = *quad_args_cs_;
    const VkDescriptorSet set = AllocSet(s.layout);
    if (!set)
        return false;
    const u64 align = std::max<u64>(256, limits_.minUniformBufferOffsetAlignment);
    u64 uo;
    if (!Alloc(f.uniform, 16, align, uo))
        return false;
    const u32 params[4] = {off, slot * kQuadSlotBytes, 0, 0};
    std::memcpy(f.uniform.map + uo, params, 16);
    VkDescriptorBufferInfo infos[3] = {{f.uniform.buffer, uo, 16}, {args.buf.buffer, 0, VK_WHOLE_SIZE}, {quad_args_buf_.buffer, 0, VK_WHOLE_SIZE}};
    std::vector<VkWriteDescriptorSet> writes;
    for (auto& b : s.bindings) {
        const int which = b.kind == dxbc::SpirvBinding::UniformBuffer ? 0 : b.kind == dxbc::SpirvBinding::ReadBuffer ? 1 : 2;
        writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1,
                          which == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &infos[which], nullptr});
    }
    vkUpdateDescriptorSets(dev_, u32(writes.size()), writes.data(), 0, nullptr);
    EndPass("quad helper kernel");
    VkCommandBuffer cmd = f.draw;
    GpuMark(6, "between passes: particle draw argument kernels");
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.pipeline_layout, 0, 1, &set, 0, nullptr);
    vkCmdDispatch(cmd, 1, 1, 1);
    BufferBarrier(cmd);
    GpuMark(1);
    return true;
}

// A block-linear image inside a kernel's resident buffer, put in rows into a buffer of its own (from there one copy
// fills the texture's image): `row_bytes` x `rows` from byte `off`, block height 2^bhl. Recorded where the frame is.
bool VulkanRenderer::RunDeswizzle(GpuBuf& src, u32 off, u32 row_bytes, u32 rows, u32 bhl) {
    if (deswizzle_failed_ || !row_bytes || !rows || row_bytes % 4)
        return false;
    if (!deswizzle_cs_) {
        static const char* const text =
            "cbuffer Params : register(b0) {\n    uint4 p;\n    uint4 q;\n};\n"
            "ByteAddressBuffer a : register(t0);\nRWByteAddressBuffer o : register(u0);\n"
            "[numthreads(64, 1, 1)]\nvoid main(uint3 ltid : SV_GroupThreadID, uint3 gid : SV_GroupID) {\n"
            "    uint x = (gid.x * 64u + ltid.x) * 4u;\n"
            "    uint y = gid.y;\n"
            "    if (x < p.y) {\n"
            "        uint bs = 512u << p.w;\n"
            "        uint off = p.x + (y >> (3u + p.w)) * q.y * bs + ((y & ((8u << p.w) - 1u)) >> 3u) * 512u + (x >> 6u) * bs;\n"
            "        off = off + ((x >> 5u) & 1u) * 256u + ((y >> 1u) & 3u) * 64u + ((x >> 4u) & 1u) * 32u + (y & 1u) * 16u + (x & 15u);\n"
            "        o.Store(q.x + y * p.y + x, a.Load(off));\n"
            "    }\n}\n";
        deswizzle_cs_ = std::make_unique<Shader>();
        deswizzle_cs_->stage = shader::Stage::Compute;
        deswizzle_cs_->hash = 0x4445535A; // ("DESZ", for the log and dumps)
        build_inline_ = true;
        deswizzle_cs_->plain_sets = true;
        deswizzle_cs_->ok = Compile(*deswizzle_cs_, text);
        build_inline_ = false;
        if (!deswizzle_cs_->ok || !deswizzle_cs_->pipeline) {
            deswizzle_failed_ = true;
            LOG_WARN("Vulkan", "block-linear textures in kernels' buffers are read from guest memory: their helper kernel did not build");
            return false;
        }
    }
    const u64 need = u64(row_bytes) * rows;
    if (deswizzle_buf_.size < need) {
        if (deswizzle_buf_.buffer)
            Retire(deswizzle_buf_);
        deswizzle_buf_ = MakeBuffer(common::AlignUp(need, 0x10000), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false);
        if (!deswizzle_buf_.buffer)
            return false;
    }
    Frame& f = Cur();
    Shader& s = *deswizzle_cs_;
    const VkDescriptorSet set = AllocSet(s.layout);
    if (!set)
        return false;
    const u64 align = std::max<u64>(256, limits_.minUniformBufferOffsetAlignment);
    u64 uo;
    if (!Alloc(f.uniform, 32, align, uo))
        return false;
    const u32 params[8] = {off, row_bytes, rows, bhl, 0, (row_bytes + 63) / 64, 0, 0};
    std::memcpy(f.uniform.map + uo, params, 32);
    VkDescriptorBufferInfo infos[3] = {{f.uniform.buffer, uo, 32}, {src.buf.buffer, 0, VK_WHOLE_SIZE}, {deswizzle_buf_.buffer, 0, VK_WHOLE_SIZE}};
    std::vector<VkWriteDescriptorSet> writes;
    for (auto& b : s.bindings) {
        const int which = b.kind == dxbc::SpirvBinding::UniformBuffer ? 0 : b.kind == dxbc::SpirvBinding::ReadBuffer ? 1 : 2;
        writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1,
                          which == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &infos[which], nullptr});
    }
    vkUpdateDescriptorSets(dev_, u32(writes.size()), writes.data(), 0, nullptr);
    VkCommandBuffer cmd = f.draw;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.pipeline_layout, 0, 1, &set, 0, nullptr);
    vkCmdDispatch(cmd, (row_bytes / 4 + 63) / 64, rows, 1);
    BufferBarrier(cmd);
    return true;
}

// ================================================================ the culling pass
// MUA3's culling geometry program: for each visible triangle it atomically reserves three slots in an index list
// (counter address at the geometry stage's c0[0x410], list base at c0[0x420]) and stores the vertex ids. Later draws
// index that list. The host keeps every triangle (culling is only an optimisation), so the list is the draw's own
// indices: indexed draws only remember where those are, and the draw that consumes the list reads them from there.
void VulkanRenderer::EmulateCullingGs() {
    auto& g = G();
    const auto& m = g.State();
    const auto& dr = m.draw;
    const auto& cb = m.cb[kCbGeometry][0];
    if (!cb.enabled || cb.size < 0x428 || dr.topology != 4)
        return;
    u32 c0[2], base[2];
    g.ReadGpu(cb.address + 0x410, c0, 8);
    g.ReadGpu(cb.address + 0x420, base, 8);
    const u64 counter_va = u64(c0[0]) | (u64(c0[1]) << 32), list_va = u64(base[0]) | (u64(base[1]) << 32);
    if (!counter_va || !list_va)
        return;
    const u32 tris = dr.count / 3;
    if (!tris)
        return;
    u32 counter = 0;
    SyncGuest(counter_va, 4, "the culling pass's counter");
    g.ReadGpu(counter_va, &counter, 4);
    const u64 list = list_va + u64(counter) * 4;
    if (dr.indexed) {
        const u32 isz = m.index_format == 0 ? 1 : m.index_format == 1 ? 2 : 4;
        cull_lists_[list] = {tris * 3, u32(frame_counter_)};
        cull_src_[list] = {m.index_addr + u64(dr.first) * isz, isz, tris * 3};
    } else { // (no indices of its own: the list is written out)
        static thread_local std::vector<u32> out;
        out.resize(size_t(tris) * 3);
        for (u32 i = 0; i < tris * 3; i++)
            out[i] = dr.first + i;
        const size_t bytes = out.size() * 4;
        const u8* cur = g.GpuPtr(list, bytes);
        if (!cur || std::memcmp(cur, out.data(), bytes) != 0)
            g.WriteGpu(list, out.data(), bytes);
        cull_lists_[list] = {tris * 3, u32(frame_counter_)};
        cull_src_.erase(list);
    }
    counter += tris * 3;
    g.WriteGpu(counter_va, &counter, 4);
}

// Old lists go at the end of a frame: never mid-frame, where a frame's earlier lists would be lost before the draws
// that read them.
// Lists no frame has written for two seconds go, a little at a time: every 32 frames once there are a few thousand.
// (Waiting for 65536 of them made one sweep of 15 to 30 ms every half minute or so on a phone: a late frame.)
void VulkanRenderer::EvictCullLists() {
    const u32 now = u32(frame_counter_);
    if (cull_lists_.size() <= 4096 || now - cull_swept_ < 32)
        return;
    cull_swept_ = now;
    for (auto it = cull_lists_.begin(); it != cull_lists_.end();) {
        if (now - it->second.frame > 120) {
            cull_src_.erase(it->first);
            it = cull_lists_.erase(it);
        } else
            ++it;
    }
}

} // namespace gpu
