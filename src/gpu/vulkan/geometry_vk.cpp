// The Vulkan renderer's geometry cache: index and vertex data the game draws again frame after frame is kept in
// buffers on the GPU, by guest address, and refreshed where the CPU writes it (gpu/d3d11's CachedIndices /
// CachedVertices). Data seen for one frame only (ring-buffer contents) and data rewritten every frame is not kept:
// those draws upload what they use into the frame's vertex memory.
#include <algorithm>
#include <cstring>

#include "core/memory.h"
#include "gpu/shader/harvest.h"
#include "gpu/vulkan/renderer_vk.h"

namespace gpu {

using namespace vk;

// A copy into a buffer on the GPU, in order with the draws and kernels recorded around it (ends the pass).
void VulkanRenderer::UploadTo(Buffer& dst, u64 off, u64 n, const u8* data) {
    if (!n)
        return;
    BeginFrame();
    EndPass("buffer upload in order");
    VkBuffer sb;
    u64 so;
    u8* staged = Stage(n, sb, so);
    std::memcpy(staged, data, n);
    const VkBufferCopy region{so, off, n};
    VkCommandBuffer cmd = Cur().draw;
    GpuMark(5, "between passes: buffer uploads in order");
    vkCmdCopyBuffer(cmd, sb, dst.buffer, 1, &region);
    BufferBarrier(cmd);
    GpuMark(1);
}

bool VulkanRenderer::RefreshGeometry(GeomBuf& b, VkBufferUsageFlags usage, bool& fill) {
    auto& g = G();
    b.last_use = frame_counter_;
    if (b.streaming)
        return false;
    if (!b.buf.buffer) { // only data drawn again in a later frame is kept (not one-off ring-buffer contents)
        if (b.first_seen == ~0ull || b.first_seen == frame_counter_) {
            b.first_seen = frame_counter_;
            return false;
        }
    }
    SyncGuest(b.addr, b.size, "vertex or index data read from guest memory");
    fill = !b.buf.buffer;
    auto edge_hash = [&](u32 off, u32 n) {
        u8 bytes[0x1000];
        n = std::min<u32>(n, sizeof(bytes));
        std::memset(bytes, 0, n);
        g.ReadGpuPartial(b.addr + off, bytes, n);
        return Hash64(bytes, n);
    };
    std::vector<std::pair<u32, u32>> runs;
    if (!fill) {
        const u32 now = g.Mem().ClearSerial(2);
        CollectCpuWrites(b.cpu_ranges, runs, 2, b.seen);
        if (runs.empty()) {
            b.seen = now;
            b.dirty_streak = 0;
            return true;
        }
        // Tracked again before anything is read: a write that lands meanwhile marks its page again.
        for (auto& r : b.cpu_ranges)
            g.Mem().TrackWrites(r.cpu, r.size, 2);
        b.seen = g.Mem().ClearSerial(2);
        // A page it has only a part of: the write may have been to a neighbour, its own bytes decide.
        std::erase_if(runs, [&](const std::pair<u32, u32>& r) {
            if (r.second >= 0x1000 || r.first >= b.size)
                return false;
            auto e = std::find_if(b.edges.begin(), b.edges.end(), [&](auto& x) { return x.first == r.first; });
            const u64 h = edge_hash(r.first, r.second);
            if (e == b.edges.end())
                return b.edges.emplace_back(r.first, h), false;
            const bool same = e->second == h;
            e->second = h;
            return same;
        });
        if (runs.empty()) {
            b.dirty_streak = 0;
            return true;
        }
        if (++b.dirty_streak >= 8) { // rewritten every frame: stop keeping it
            b.streaming = true;
            Retire(b.buf);
            return false;
        }
        if (usage & VK_BUFFER_USAGE_INDEX_BUFFER_BIT)
            fill = true; // small, and the vertex range has to be found again anyway
    } else {
        b.buf = MakeBuffer(b.size, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
        b.cpu_ranges.clear();
        for (u64 off = 0; off < b.size;) {
            u64 run = 0;
            const u64 cpu = g.As().TranslateRun(b.addr + off, run);
            if (!cpu || !run)
                break;
            const u64 n = std::min<u64>(run, b.size - off);
            b.cpu_ranges.push_back({u32(off), cpu, n});
            off += n;
        }
        for (auto& r : b.cpu_ranges) // (before the caller reads it)
            g.Mem().TrackWrites(r.cpu, r.size, 2);
        b.seen = g.Mem().ClearSerial(2);
        b.edges.clear();
        for (auto& r : b.cpu_ranges) {
            const u64 end = r.cpu + r.size;
            const u32 head = u32(std::min(common::AlignUp(r.cpu, 0x1000), end) - r.cpu);
            if (head)
                b.edges.emplace_back(r.off, edge_hash(r.off, head));
            if (const u64 tail = end & ~0xFFFull; end != tail && tail >= r.cpu + head)
                b.edges.emplace_back(r.off + u32(tail - r.cpu), edge_hash(r.off + u32(tail - r.cpu), u32(end - tail)));
        }
    }
    if (!fill) {
        static thread_local std::vector<u8> tmp;
        for (auto [off, n] : runs) {
            if (off >= b.size)
                continue;
            n = std::min(n, b.size - off);
            tmp.resize(n);
            g.ReadGpu(b.addr + off, tmp.data(), n);
            UploadTo(b.buf, off, n, tmp.data());
        }
    }
    return true;
}

VulkanRenderer::GeomBuf* VulkanRenderer::CachedIndices(u64 addr, u32 count, u32 index_size, bool strip) {
    if (!count || count > (16u << 20))
        return nullptr;
    const u64 key = addr ^ (u64(count) << 34) ^ (u64(index_size) << 61) ^ (strip ? 1ull << 63 : 0);
    GeomBuf& b = index_cache_[key];
    const u32 size = u32(common::AlignUp(count * std::max<u32>(index_size, 2), 4));
    if (b.addr != addr || b.size != size || b.index_size != index_size) { // new, or two lists under one key
        Retire(b.buf);
        b = {};
        b.addr = addr;
        b.size = size;
        b.index_size = index_size;
    }
    bool fill = false;
    if (!RefreshGeometry(b, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, fill))
        return nullptr;
    if (fill) {
        std::vector<u8> raw(size_t(count) * index_size);
        G().ReadGpu(addr, raw.data(), raw.size());
        std::vector<u8> data(b.size, 0);
        u32 lo = ~0u, hi = 0;
        const u32 restart = index_size == 4 ? ~0u : 0xFFFF;
        for (u32 i = 0; i < count; i++) {
            u32 v = 0;
            std::memcpy(&v, &raw[size_t(i) * index_size], index_size);
            if (index_size == 1) { // widened: Vulkan's core has no 8-bit indices
                const u16 v16 = u16(v);
                std::memcpy(&data[size_t(i) * 2], &v16, 2);
            }
            if (strip && v == restart && index_size != 1)
                continue; // strips are cut at all-ones indices
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        if (index_size != 1)
            std::memcpy(data.data(), raw.data(), raw.size());
        b.index_type = index_size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        b.min_v = lo == ~0u ? 0 : lo;
        b.max_v = lo == ~0u ? 0 : hi;
        UploadTo(b.buf, 0, b.size, data.data());
    }
    return &b;
}

VulkanRenderer::GeomBuf* VulkanRenderer::CachedVertices(u64 addr, u32 size) {
    GeomBuf& b = vertex_cache_[addr];
    if (b.size < size) { // new or grew: start over
        const u64 seen = b.first_seen;
        Retire(b.buf);
        b = {};
        b.first_seen = seen;
        b.addr = addr;
        b.size = u32(common::AlignUp(size, 16));
    }
    bool fill = false;
    if (!RefreshGeometry(b, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, fill))
        return nullptr;
    if (fill) {
        std::vector<u8> data(b.size, 0);
        G().ReadGpuPartial(addr, data.data(), std::min(size, b.size));
        UploadTo(b.buf, 0, b.size, data.data());
    }
    return &b;
}

// Once a frame: what was not drawn for a while goes, and entries never kept (seen for a frame or two) at once.
void VulkanRenderer::EvictGeometry() {
    for (auto* cache : {&index_cache_, &vertex_cache_})
        for (auto it = cache->begin(); it != cache->end();) {
            const u64 idle = frame_counter_ - it->second.last_use;
            if (idle > 600 || (!it->second.buf.buffer && !it->second.streaming && idle > 2)) {
                Retire(it->second.buf);
                it = cache->erase(it);
            } else
                ++it;
        }
}

} // namespace gpu
