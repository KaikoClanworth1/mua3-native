// The Vulkan renderer's textures: decoded from guest memory (block-linear, compressed, ASTC where the GPU lacks it),
// texel buffers, samplers, what unbound slots read, and the eviction of what is no longer used.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "core/hle/hud.h"
#include "core/memory.h"
#include "gpu/shader/harvest.h"
#include "gpu/vulkan/renderer_vk.h"

namespace gpu {

using namespace vk;

// ================================================================ what unbound slots read
VkImageView VulkanRenderer::DummyView(shader::TexDim dim, bool array, int int_kind) {
    const u32 key = (u32(dim) * 2 + (array ? 1 : 0)) * 3 + u32(int_kind);
    if (auto it = dummy_views_.find(key); it != dummy_views_.end())
        return it->second;
    BeginFrame();
    const VkFormat format = int_kind == 1 ? VK_FORMAT_R8G8B8A8_UINT : int_kind == 2 ? VK_FORMAT_R8G8B8A8_SINT : VK_FORMAT_R8G8B8A8_UNORM;
    auto make = [&](Image& img, VkImageType type, u32 layers, VkImageCreateFlags flags, VkImageViewType vt) {
        if (img.image)
            return;
        MakeImage(img, type, format, 1, 1, 1, layers, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, flags, vt,
                  VK_IMAGE_ASPECT_COLOR_BIT);
        VkCommandBuffer up = Cur().upload;
        Transition(up, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue grey{{0.5f, 0.5f, 0.5f, 1.0f}};
        if (int_kind)
            grey = VkClearColorValue{}; // (integer textures: zeros)
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
        vkCmdClearColorImage(up, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &grey, 1, &range);
        Transition(up, img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    };
    VkImageView v = VK_NULL_HANDLE;
    if (dim == shader::TexDim::Tex3D) {
        make(dummy_3d_[int_kind], VK_IMAGE_TYPE_3D, 1, 0, VK_IMAGE_VIEW_TYPE_3D);
        v = dummy_3d_[int_kind].view;
    } else if (dim == shader::TexDim::Cube) {
        make(dummy_cube_[int_kind], VK_IMAGE_TYPE_2D, 6, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, VK_IMAGE_VIEW_TYPE_CUBE);
        v = array && display_.Features().imageCubeArray ? MakeView(dummy_cube_[int_kind], VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, VK_IMAGE_ASPECT_COLOR_BIT)
                                                        : dummy_cube_[int_kind].view;
    } else if (dim == shader::TexDim::Tex1D) {
        make(dummy_1d_[int_kind], VK_IMAGE_TYPE_1D, 1, 0, VK_IMAGE_VIEW_TYPE_1D);
        v = array ? MakeView(dummy_1d_[int_kind], VK_IMAGE_VIEW_TYPE_1D_ARRAY, VK_IMAGE_ASPECT_COLOR_BIT) : dummy_1d_[int_kind].view;
    } else {
        make(dummy_2d_[int_kind], VK_IMAGE_TYPE_2D, 1, 0, VK_IMAGE_VIEW_TYPE_2D);
        v = array ? MakeView(dummy_2d_[int_kind], VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_ASPECT_COLOR_BIT) : dummy_2d_[int_kind].view;
    }
    dummy_views_[key] = v;
    return v;
}

VkBufferView VulkanRenderer::DummyBufferView(int int_kind) {
    if (auto it = dummy_buffer_views_.find(int_kind); it != dummy_buffer_views_.end())
        return it->second;
    VkBufferViewCreateInfo bvi{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
    bvi.buffer = zero_buffer_.buffer;
    bvi.format = int_kind == 1 ? VK_FORMAT_R32G32B32A32_UINT : int_kind == 2 ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_SFLOAT;
    bvi.range = 4096;
    VkBufferView v = VK_NULL_HANDLE;
    vkCreateBufferView(dev_, &bvi, nullptr, &v);
    dummy_buffer_views_[int_kind] = v;
    return v;
}

// ================================================================ textures
namespace {
// Three-component texels (no such sampled format on most GPUs) widened to four: alpha 1.
void WidenRgb32(const u8* src, u8* dst, size_t texels, bool is_float) {
    const u32 one = is_float ? 0x3F800000u : 1u;
    for (size_t i = 0; i < texels; i++) {
        std::memcpy(dst + i * 16, src + i * 12, 12);
        std::memcpy(dst + i * 16 + 12, &one, 4);
    }
}
} // namespace

void VulkanRenderer::DecodeTexture(Texture& t, const u32* words, const shader::TextureUse& use) {
    const Tic tic{words};
    const OptScope slow(slow_ms_ ? &slow_.tex_ns : nullptr);
    slow_.tex_n++;
    slow_.tex_again += t.img.image != VK_NULL_HANDLE;
    t.ok = false;
    t.dirty = false;
    const u32 type = tic.Type();
    const TexFormatInfo fi = TicFormat(tic.Format(), tic.RType(), tic.Srgb());
    const bool srgb = fi.dxgi == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    VkFormat vf = fi.astc ? AstcFormat(fi.block_w, fi.block_h, srgb) : ToVk(fi.dxgi);
    const u32 bpb = fi.bytes_per_block;
    auto fail = [&](const char* why) {
        if (Once(fmt::format("tex{}{:#x}{}", why, tic.Format(), type)))
            LOG_WARN("Vulkan", "texture at {:#x} not shown ({}): format {:#x}, type {}, {}x{}x{}", tic.Address(), why, tic.Format(), type,
                     tic.Width(), tic.Height(), tic.Depth());
    };
    // ASTC on a GPU without it (every desktop card): decoded to RGBA8 here. Three 32-bit components: widened to four.
    const bool astc_cpu = fi.astc && !display_.Features().textureCompressionASTC_LDR;
    const bool widen = bpb == 12;
    if (astc_cpu)
        vf = srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    if (widen)
        vf = fi.dxgi == DXGI_FORMAT_R32G32B32_UINT ? VK_FORMAT_R32G32B32A32_UINT : fi.dxgi == DXGI_FORMAT_R32G32B32_SINT ? VK_FORMAT_R32G32B32A32_SINT
                                                                                                                       : VK_FORMAT_R32G32B32A32_SFLOAT;
    if (vf == VK_FORMAT_UNDEFINED)
        return fail("format not handled");
    if (fi.block_w == 4 && !fi.astc && !display_.Features().textureCompressionBC)
        return fail("compressed format the GPU lacks");
    const bool one_d = type == 0 || type == 4 || type == 6;
    const u32 width = tic.Width(), height = one_d ? 1 : tic.Height();
    u32 depth = 1, layers = 1;
    if (type == 2)
        depth = tic.Depth();
    else if (type == 4 || type == 5)
        layers = tic.Depth();
    else if (type == 3)
        layers = 6;
    else if (type == 8)
        layers = tic.Depth() * 6;
    const u32 mips = type == 7 ? 1 : std::min<u32>(tic.MaxMip() + 1, 16);
    const bool block_linear = tic.HeaderVersion() >= 3;
    // The image and the view the shader's declaration needs (as the Direct3D renderer picks them).
    VkImageType image_type = VK_IMAGE_TYPE_2D;
    VkImageViewType vt = VK_IMAGE_VIEW_TYPE_2D;
    VkImageCreateFlags flags = 0;
    if (use.dim == shader::TexDim::Tex3D) {
        if (type != 2)
            return fail("used as a 3D texture");
        image_type = VK_IMAGE_TYPE_3D, vt = VK_IMAGE_VIEW_TYPE_3D;
    } else if (use.dim == shader::TexDim::Tex1D) {
        if (height != 1)
            return fail("used as a 1D texture");
        image_type = VK_IMAGE_TYPE_1D, vt = use.array ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
    } else if (use.dim == shader::TexDim::Cube) {
        if (layers % 6 != 0 || width != height)
            return fail("used as a cube");
        if (use.array && !display_.Features().imageCubeArray)
            return fail("cube arrays, which the GPU lacks");
        flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        vt = use.array ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
    } else if (use.dim == shader::TexDim::Buffer) {
        return fail("used as a buffer");
    } else {
        vt = use.array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    }
    // A 3D texture the shader declares as a 2D one (the game's 1x1x1 defaults): its first slice, as Direct3D shows it.
    const bool first_slice = type == 2 && use.dim != shader::TexDim::Tex3D;
    if (astc_cpu && (depth != 1 || one_d))
        return fail("ASTC of this shape");
    struct Level {
        u32 w, h, d, bw, bh, bhl, bdl;
        u64 offset, size;
    };
    std::vector<Level> levels;
    u64 layer_size = 0;
    auto pitch_of = [&](const Level& l) { return tic.IsBuffer() ? l.bw * bpb : tic.Pitch(); };
    for (u32 mip = 0; mip < mips; mip++) {
        Level l{};
        l.w = std::max(1u, width >> mip), l.h = std::max(1u, height >> mip), l.d = std::max(1u, depth >> mip);
        l.bw = (l.w + fi.block_w - 1) / fi.block_w, l.bh = (l.h + fi.block_h - 1) / fi.block_h;
        l.bhl = tic.BlockHeight(), l.bdl = tic.BlockDepth();
        while (l.bhl > 0 && (8u << (l.bhl - 1)) >= l.bh)
            l.bhl--;
        while (l.bdl > 0 && (1u << (l.bdl - 1)) >= l.d)
            l.bdl--;
        l.offset = layer_size;
        l.size = block_linear ? BlockLinearSize(l.bw, l.bh, l.d, bpb, l.bhl, l.bdl) : u64(pitch_of(l)) * l.bh * l.d;
        layer_size += l.size;
        levels.push_back(l);
    }
    if (block_linear && layers > 1)
        layer_size = common::AlignUp(layer_size, 512ull << (tic.BlockHeight() + tic.BlockDepth()));
    const u64 total = layer_size * layers;
    if (!total || total > (512ull << 20))
        return fail("size");
    // The guest memory behind it: watched for writes from now, then read.
    t.gpu_va = tic.Address();
    t.bytes = total;
    slow_.tex_bytes += total;
    t.ranges.clear();
    for (u64 at = 0; at < total;) {
        u64 run = 0;
        const u64 cpu = G().As().TranslateRun(t.gpu_va + at, run);
        if (!cpu || !run)
            return fail("memory not mapped");
        run = std::min(run, total - at);
        t.ranges.emplace_back(cpu, run);
        G().Mem().TrackWrites(cpu, run, 0);
        at += run;
    }
    // Inside memory a compute kernel wrote, with results that are not yet copied back: its bytes are copied into the
    // image on the GPU, in the order of the frame's draws (block-linear ones through a small kernel that puts them
    // in rows first: an image the game's kernel stores into, texel by texel). Reading them from guest
    // memory means waiting for the GPU to finish everything recorded so far, every frame the kernel runs (an effect
    // the game computes into a texture: frames of over 30 ms on a phone).
    for (auto& bp : gbufs_) {
        GpuBuf& b = *bp;
        if (b.retired || !b.gpu_written || !(b.in_flight || b.gpu_dirty) || t.gpu_va >= b.addr + b.size || b.addr >= t.gpu_va + total)
            continue;
        const char* why = nullptr;
        if (t.gpu_va < b.addr || t.gpu_va + total > b.addr + b.size)
            why = "it lies partly outside that buffer";
        else if (block_linear && (depth != 1 || layers != 1 || mips != 1 || bpb % 4 || one_d))
            why = "it is stored block-linear with layers or smaller levels";
        else if (astc_cpu || widen || first_slice || use.shadow)
            why = "its texels are converted on the CPU";
        else if (g_decoded_level_hook && bpb == 16 && !fi.astc && depth == 1 && (type == 1 || type == 7))
            why = "a texture replacement looks at it";
        else if (!texture_gpu_copy_)
            why = "switched off";
        const u64 base = t.gpu_va - b.addr;
        std::vector<VkBufferImageCopy> regions;
        if (block_linear && !why && base % 4)
            why = "its rows do not line up with texels";
        for (u32 layer = 0; layer < layers && !why && !block_linear; layer++)
            for (u32 mip = 0; mip < mips && !why; mip++) {
                const Level& l = levels[mip];
                const u32 pitch = pitch_of(l);
                const u64 off = base + u64(layer) * layer_size + l.offset;
                if (off % 4 || off % bpb || !pitch || pitch % bpb || pitch / bpb < l.bw) {
                    why = "its rows do not line up with texels";
                    break;
                }
                VkBufferImageCopy r{};
                r.bufferOffset = off;
                r.bufferRowLength = pitch / bpb * fi.block_w;
                r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1};
                r.imageExtent = {l.w, l.h, l.d};
                regions.push_back(r);
            }
        if (Once(fmt::format("texgbuf{:x}{}", t.gpu_va, why ? why : "")))
            LOG_INFO("Vulkan", "texture {:#x} ({}x{}x{}, format {:#x}, type {}, {} levels, {} KB) lies in a kernel's buffer {:#x}+{:#x} whose results are "
                               "still on the GPU: {}{}",
                     t.gpu_va, width, height, std::max(depth, layers), tic.Format(), type, mips, total >> 10, b.addr, b.size,
                     why ? "read from guest memory after waiting for the GPU, because " : "copied on the GPU", why ? why : "");
        if (why)
            break;
        BeginFrame();
        if (ComputeBuffer(b.addr, b.size) != &b) // (picks up what the CPU wrote; never a new buffer, the size fits)
            break;
        if (!t.img.image || t.img.format != vf || t.img.width != width || t.img.height != height || t.img.depth != depth || t.img.layers != layers ||
            t.img.levels != mips || t.view_type != vt) {
            if (t.img.image)
                Retire(t.img);
            if (!MakeImage(t.img, image_type, vf, width, height, depth, layers, mips, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, flags, vt,
                           VK_IMAGE_ASPECT_COLOR_BIT))
                return fail("the driver refused the image");
            t.view_type = vt;
        }
        EndPass("texture copied from a kernel's buffer");
        VkCommandBuffer cmd = Cur().draw;
        GpuMark(7, "between passes: tables copied from kernels' buffers");
        VkBuffer from = b.buf.buffer;
        if (block_linear) {
            const Level& l = levels[0];
            if (!RunDeswizzle(b, u32(base), l.bw * bpb, l.bh, l.bhl)) {
                GpuMark(1);
                break; // (the helper kernel did not build: from guest memory, as before)
            }
            VkBufferImageCopy r{};
            r.bufferRowLength = l.bw * fi.block_w;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {l.w, l.h, 1};
            regions.assign(1, r);
            from = deswizzle_buf_.buffer;
        }
        Transition(cmd, t.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyBufferToImage(cmd, from, t.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, u32(regions.size()), regions.data());
        Transition(cmd, t.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        GpuMark(1);
        slow_.tex_gpu++;
        t.ok = true;
        return;
    }
    SyncGuest(t.gpu_va, total, "a texture");
    std::vector<u8> copy;
    const u8* src = G().GpuPtr(t.gpu_va, total);
    if (!src) {
        copy.resize(total);
        if (!G().ReadGpu(t.gpu_va, copy.data(), total))
            return fail("memory not readable");
        src = copy.data();
    }
    BeginFrame();
    if (t.img.image)
        Retire(t.img);
    // A 16-bit texture compared against (a baked shadow map): a depth format, the only kind Vulkan lets a
    // comparison sampler read. (Direct3D compares R16 as it is.)
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    if (use.shadow && vf == VK_FORMAT_R16_UNORM && image_type == VK_IMAGE_TYPE_2D &&
        FormatHas(VK_FORMAT_D16_UNORM, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) {
        vf = VK_FORMAT_D16_UNORM;
        aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    }
    if (!MakeImage(t.img, image_type, vf, width, height, first_slice ? 1 : depth, layers, mips, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, flags, vt,
                   aspect))
        return fail("the driver refused the image");
    t.view_type = vt;
    VkCommandBuffer up = Cur().upload;
    Transition(up, t.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    std::vector<VkBufferImageCopy> regions;
    VkBuffer sb = VK_NULL_HANDLE;
    // bytes of a level as the image takes them
    auto out_size = [&](const Level& l) -> u64 {
        if (astc_cpu)
            return u64(l.w) * l.h * 4;
        return u64(l.bw) * (widen ? 16 : bpb) * l.bh * (first_slice ? 1 : l.d);
    };
    u64 linear_total = 0;
    for (auto& l : levels)
        linear_total += common::AlignUp(out_size(l), 16);
    u64 so = 0;
    u8* dst = Stage(linear_total * layers, sb, so);
    static thread_local std::vector<u8> scratch;
    u64 at = 0;
    for (u32 layer = 0; layer < layers; layer++) {
        for (u32 mip = 0; mip < mips; mip++) {
            const Level& l = levels[mip];
            const u8* s = src + u64(layer) * layer_size + l.offset;
            const u32 row = l.bw * bpb;
            const size_t lin_size = size_t(row) * l.bh * l.d;
            const bool direct = !astc_cpu && !widen && !first_slice; // deswizzled straight into the staging memory
            if (!direct && scratch.size() < lin_size)
                scratch.resize(lin_size);
            u8* lin = direct ? dst + at : scratch.data();
            if (block_linear) {
                Deswizzle(s, lin, l.bw, l.bh, l.d, bpb, l.bhl, l.bdl, row);
            } else {
                const u32 pitch = pitch_of(l);
                for (u32 y = 0; y < l.bh * l.d; y++)
                    std::memcpy(lin + u64(y) * row, s + u64(y) * pitch, std::min<u32>(row, pitch));
            }
            if (g_decoded_level_hook && bpb == 16 && !fi.astc && l.d == 1 && (type == 1 || type == 7))
                g_decoded_level_hook(const_cast<u8*>(s), lin, l.bw, l.bh, block_linear, l.bhl, pitch_of(l));
            if (astc_cpu)
                DecodeAstc(lin, dst + at, l.w, l.h, fi.block_w, fi.block_h);
            else if (widen)
                WidenRgb32(lin, dst + at, size_t(l.bw) * l.bh * (first_slice ? 1 : l.d), IntKind(vf) == 0);
            else if (first_slice)
                std::memcpy(dst + at, lin, size_t(row) * l.bh);
            VkBufferImageCopy r{};
            r.bufferOffset = so + at;
            r.imageSubresource = {aspect, mip, layer, 1};
            r.imageExtent = {l.w, l.h, first_slice ? 1 : l.d};
            regions.push_back(r);
            at += common::AlignUp(out_size(l), 16);
        }
    }
    vkCmdCopyBufferToImage(up, sb, t.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, u32(regions.size()), regions.data());
    Transition(up, t.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    t.ok = true;
}

VulkanRenderer::Texture* VulkanRenderer::GetTexture(const u32* tic, const shader::TextureUse& use) {
    const u64 key = Hash64(tic, 32) ^ (u64(use.dim) << 56) ^ (u64(use.array) << 60);
    auto& slot = textures_[key];
    if (!slot) {
        slot = std::make_unique<Texture>();
        DecodeTexture(*slot, tic, use);
        slot->edge_key = EdgeKey(slot->gpu_va, slot->bytes);
    } else if (slot->checked_epoch == G().MemEpoch() && slot->last_use == frame_counter_ && !slot->dirty && !slot->edge_check) {
        // Looked at already for this frame, and no submit or kernel has come since (the memory epoch): what a draw
        // may read of guest memory is what the last look saw. A scene's draws sample the same textures hundreds of
        // times a frame, and each look walks the texture's pages.
        return slot.get();
    } else {
        slot->checked_epoch = G().MemEpoch();
        // The write flag is per page. A write to a page that lies wholly inside the texture is the texture's; one to
        // its first or last page may have been to a neighbour (a table the game rewrites every frame), so there the
        // texture's own bytes on those pages decide. Whatever else is cached from the written pages is told, since
        // the flag is now used up.
        bool inside = false, edge = slot->edge_check;
        for (auto& [cpu, n] : slot->ranges) {
            const u64 end = cpu + n, first = common::AlignUp(cpu, 0x1000), last = end & ~0xFFFull;
            if (slot->ranges.size() > 1) { // (in several pieces of memory: no telling which page is an end)
                inside |= G().Mem().ConsumeDirty(cpu, n, 0);
                continue;
            }
            if (first >= last) {
                edge |= G().Mem().ConsumeDirty(cpu, n, 0);
                continue;
            }
            if (cpu < first)
                edge |= G().Mem().ConsumeDirty(cpu, first - cpu, 0);
            if (last < end)
                edge |= G().Mem().ConsumeDirty(last, end - last, 0);
            inside |= G().Mem().ConsumeDirty(first, last - first, 0);
        }
        slot->edge_check = false;
        if (inside || edge)
            MarkNeighbours(slot.get(), slot->gpu_va, slot->bytes);
        if (inside) {
            slot->dirty = true;
        } else if (edge && !slot->dirty) {
            const u64 now = EdgeKey(slot->gpu_va, slot->bytes);
            if (now != slot->edge_key)
                slot->dirty = true;
        }
        if (slot->dirty) {
            DecodeTexture(*slot, tic, use);
            slot->edge_key = EdgeKey(slot->gpu_va, slot->bytes);
        }
    }
    slot->last_use = frame_counter_;
    return slot.get();
}

// A buffer texture: the texels as a typed buffer. A rewritten one gets a new buffer (draws already recorded keep
// reading the old one, which goes when its frame comes round again).
VulkanRenderer::TexelBuffer* VulkanRenderer::GetTexelBuffer(const u32* words) {
    const Tic tic{words};
    const OptScope slow(slow_ms_ ? &slow_.tb_ns : nullptr);
    const u64 key = Hash64(words, 32);
    auto& slot = texel_buffers_[key];
    if (!slot)
        slot = std::make_unique<TexelBuffer>(), slot->dirty = true;
    TexelBuffer& t = *slot;
    t.last_use = frame_counter_;
    if (const u64 epoch = G().MemEpoch(); t.checked_epoch == epoch && t.compared_frame == frame_counter_ && t.ok && !t.dirty) {
        t.used_batch = batch_; // (looked at already for this frame and memory epoch: see GetTexture)
        return &t;
    } else {
        t.checked_epoch = epoch;
    }
    bool written = false;
    for (auto& [cpu, n] : t.ranges)
        written |= G().Mem().ConsumeDirty(cpu, n, 0);
    if (written) { // (see GetTexture: the others on these pages; this one compares its bytes below)
        MarkNeighbours(&t, t.gpu_va, t.bytes);
        t.dirty = true;
    }
    static const bool by_content = [] {
        const char* e = std::getenv("MUA3_TB_BY_CONTENT"); // (=0: write tracking only)
        return !e || std::atoi(e) != 0;
    }();
    // Compared with what was uploaded: once a frame (writes the tracking did not see), and whenever it is marked
    // changed (a write to its pages may have been to a neighbour: then nothing is uploaded).
    if (by_content && t.ok && !t.shadow.empty() && (t.dirty || t.compared_frame != frame_counter_)) {
        t.compared_frame = frame_counter_;
        static thread_local std::vector<u8> now;
        now.resize(t.shadow.size());
        const size_t got = G().ReadGpuPartial(t.gpu_va, now.data(), now.size());
        std::memset(now.data() + got, 0, now.size() - got);
        tb_compared_bytes_ += now.size();
        const bool changed = std::memcmp(now.data(), t.shadow.data(), now.size()) != 0;
        if (changed && !t.dirty)
            tb_found_changed_++;
        t.dirty = changed;
    }
    if (!t.dirty) {
        t.used_batch = batch_;
        return &t;
    }
    t.dirty = false;
    const bool had = t.ok && t.buf.buffer && t.view;
    const TexFormatInfo fi = TicFormat(tic.Format(), tic.RType(), tic.Srgb());
    VkFormat vf = ToVk(fi.dxgi);
    const u32 bpb = fi.bytes_per_block;
    const bool widen = bpb == 12;
    if (widen)
        vf = fi.dxgi == DXGI_FORMAT_R32G32B32_UINT ? VK_FORMAT_R32G32B32A32_UINT : fi.dxgi == DXGI_FORMAT_R32G32B32_SINT ? VK_FORMAT_R32G32B32A32_SINT
                                                                                                                       : VK_FORMAT_R32G32B32A32_SFLOAT;
    auto fail = [&](const char* why) {
        if (Once(fmt::format("tb{}{:#x}", why, tic.Format())))
            LOG_WARN("Vulkan", "texel buffer at {:#x} not shown ({}): format {:#x}, {} texels", tic.Address(), why, tic.Format(), tic.Width());
        t.ok = false;
        return &t;
    };
    const u64 texels = std::min<u64>(tic.Width(), limits_.maxTexelBufferElements);
    // (a buffer texture is linear; a 1D texture read as a buffer is stored block-linear: its first row is taken out)
    const bool block_linear = tic.HeaderVersion() >= 3;
    const u64 bytes = block_linear ? BlockLinearSize(u32(texels), 1, 1, bpb, 0, 0) : texels * bpb;
    if (vf == VK_FORMAT_UNDEFINED || fi.block_w != 1 || !FormatHas(vf, 0, VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT))
        return fail("format not usable for buffers on this GPU");
    if (!bytes || bytes > (128ull << 20))
        return fail("size");
    t.gpu_va = tic.Address();
    t.bytes = bytes;
    t.ranges.clear();
    for (u64 at = 0; at < bytes;) {
        u64 run = 0;
        const u64 cpu = G().As().TranslateRun(t.gpu_va + at, run);
        if (!cpu || !run)
            break; // (the rest reads zeros)
        run = std::min(run, bytes - at);
        t.ranges.emplace_back(cpu, run);
        G().Mem().TrackWrites(cpu, run, 0);
        at += run;
    }
    SyncGuest(t.gpu_va, bytes, "a table buffer read from guest memory");
    BeginFrame();
    const u64 out_bytes = texels * (widen ? 16 : bpb);
    // (the upload below runs before every draw and kernel of this batch: in place only if none of them read it yet)
    const bool in_place = had && t.used_batch != batch_ && t.out_bytes == out_bytes;
    if (!in_place) {
        if (t.view)
            Cur().retired_buffer_views.push_back(t.view), t.view = VK_NULL_HANDLE;
        Retire(t.buf);
        t.buf = MakeBuffer(common::AlignUp(out_bytes, 16), VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
    }
    t.out_bytes = out_bytes;
    t.used_batch = batch_;
    VkBuffer sb;
    u64 so;
    u8* dst = Stage(out_bytes, sb, so);
    if (widen || block_linear) {
        std::vector<u8> raw(bytes);
        const size_t got = G().ReadGpuPartial(t.gpu_va, raw.data(), bytes);
        std::memset(raw.data() + got, 0, bytes - got);
        std::vector<u8> lin;
        if (block_linear) {
            lin.resize(texels * bpb);
            Deswizzle(raw.data(), lin.data(), u32(texels), 1, 1, bpb, 0, 0, u32(texels * bpb));
        }
        const u8* texel_bytes = block_linear ? lin.data() : raw.data();
        if (widen)
            WidenRgb32(texel_bytes, dst, texels, IntKind(vf) == 0);
        else
            std::memcpy(dst, texel_bytes, texels * bpb);
    } else {
        const size_t got = G().ReadGpuPartial(t.gpu_va, dst, bytes);
        std::memset(dst + got, 0, bytes - got);
    }
    const VkBufferCopy region{so, 0, out_bytes};
    vkCmdCopyBuffer(Cur().upload, sb, t.buf.buffer, 1, &region);
    t.shadow.clear();
    if (bytes <= (1u << 20)) { // (the small ones are compared by content each frame; see TexelBuffer::shadow)
        t.shadow.resize(bytes);
        const size_t got = G().ReadGpuPartial(t.gpu_va, t.shadow.data(), bytes);
        std::memset(t.shadow.data() + got, 0, bytes - got);
        t.compared_frame = frame_counter_;
    }
    if (!in_place) {
        VkBufferViewCreateInfo bvi{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
        bvi.buffer = t.buf.buffer;
        bvi.format = vf;
        bvi.range = out_bytes;
        if (vkCreateBufferView(dev_, &bvi, nullptr, &t.view) != VK_SUCCESS)
            return fail("the driver refused the view");
    }
    t.ok = true;
    return &t;
}

// A copy of the decal table at `addr` with the characters' rings transparent (once a frame each: the game fills two
// or three in turn). The table itself stays as the game wrote it.
VkBufferView VulkanRenderer::DecalsWithoutRings(u64 addr, VkBufferView table) {
    RingTable& r = ring_tables_[addr];
    if (r.view && r.frame == frame_counter_)
        return r.view;
    constexpr u32 kFloats = hle::hud::kDecals * hle::hud::kDecalRows * 4;
    static std::vector<float> data(kFloats);
    SyncGuest(addr, kFloats * 4, "the decal table");
    G().ReadGpuPartial(addr, data.data(), kFloats * 4);
    if (hle::hud::HideRings(data.data()) == 0)
        return table;
    if (ring_tables_.size() > 16) { // (tables of earlier stages)
        for (auto& [a, old] : ring_tables_) {
            if (old.view)
                Cur().retired_buffer_views.push_back(old.view);
            Retire(old.buf);
        }
        ring_tables_.clear();
        return DecalsWithoutRings(addr, table);
    }
    BeginFrame();
    if (r.view)
        Cur().retired_buffer_views.push_back(r.view), r.view = VK_NULL_HANDLE;
    Retire(r.buf); // (draws already recorded keep reading the old copy)
    r.buf = MakeBuffer(kFloats * 4, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
    VkBuffer sb;
    u64 so;
    std::memcpy(Stage(kFloats * 4, sb, so), data.data(), kFloats * 4);
    const VkBufferCopy region{so, 0, kFloats * 4};
    vkCmdCopyBuffer(Cur().upload, sb, r.buf.buffer, 1, &region);
    VkBufferViewCreateInfo bvi{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
    bvi.buffer = r.buf.buffer;
    bvi.format = VK_FORMAT_R32G32B32A32_SFLOAT;
    bvi.range = kFloats * 4;
    if (vkCreateBufferView(dev_, &bvi, nullptr, &r.view) != VK_SUCCESS)
        return table;
    r.frame = frame_counter_;
    return r.view;
}

// A cached texture or table used up the write flag of its pages: the others cached from those pages. One that only
// shares its first or last page with the range checks its bytes there at its next use; one that the range reaches
// into is taken as changed.
void VulkanRenderer::MarkNeighbours(const void* self, u64 gpu_va, u64 size) {
    const u64 lo = gpu_va & ~0xFFFull, hi = common::AlignUp(gpu_va + size, 0x1000);
    for (auto& [key, t] : textures_) {
        if (t.get() == self || t->gpu_va >= hi || lo >= t->gpu_va + t->bytes)
            continue;
        const u64 inner_lo = common::AlignUp(t->gpu_va, 0x1000), inner_hi = (t->gpu_va + t->bytes) & ~0xFFFull;
        if (inner_lo < inner_hi && lo < inner_hi && inner_lo < hi)
            t->dirty = true;
        else
            t->edge_check = true;
    }
    for (auto& [key, t] : texel_buffers_)
        if (t.get() != self && t->gpu_va < hi && lo < t->gpu_va + t->bytes)
            t->dirty = true; // (compared with its uploaded bytes before anything is uploaded)
}

// The texture's bytes on its first and last memory page (all of it, if it is that small).
u64 VulkanRenderer::EdgeKey(u64 gpu_va, u64 bytes) {
    u8 buf[0x2000];
    const u64 end = gpu_va + bytes, first = common::AlignUp(gpu_va, 0x1000), last = end & ~0xFFFull;
    if (bytes <= sizeof(buf) && first >= last) {
        const size_t got = G().ReadGpuPartial(gpu_va, buf, bytes);
        return ContentKey(buf, got) | 1;
    }
    u64 key = 0;
    if (gpu_va < first) {
        const size_t got = G().ReadGpuPartial(gpu_va, buf, std::min<u64>(first - gpu_va, bytes));
        key = ContentKey(buf, got);
    }
    if (last < end && last >= gpu_va) {
        const size_t got = G().ReadGpuPartial(last, buf, end - last);
        key = (key ^ ContentKey(buf, got)) * 0x9E3779B97F4A7C15ull;
    }
    return key | 1;
}

void VulkanRenderer::MarkTexturesDirty(u64 gpu_va, u64 size) {
    for (auto& [key, t] : textures_)
        if (t->gpu_va < gpu_va + size && gpu_va < t->gpu_va + t->bytes)
            t->dirty = true;
    for (auto& [key, t] : texel_buffers_)
        if (t->gpu_va < gpu_va + size && gpu_va < t->gpu_va + t->bytes)
            t->dirty = true;
}

// Textures, texel buffers and render targets nothing used for a while give their memory back (a stage left behind,
// the title after a level). Checked once a second.
void VulkanRenderer::EvictIdle() {
    constexpr u64 kIdleFrames = 900;
    if (frame_counter_ % 60 != 0)
        return;
    BeginFrame();
    u32 gone = 0;
    for (auto it = textures_.begin(); it != textures_.end();) {
        if (frame_counter_ - it->second->last_use > kIdleFrames) {
            Retire(it->second->img);
            it = textures_.erase(it);
            gone++;
        } else
            ++it;
    }
    for (auto it = texel_buffers_.begin(); it != texel_buffers_.end();) {
        if (frame_counter_ - it->second->last_use > kIdleFrames) {
            if (it->second->view)
                Cur().retired_buffer_views.push_back(it->second->view);
            Retire(it->second->buf);
            it = texel_buffers_.erase(it);
            gone++;
        } else
            ++it;
    }
    for (auto it = surfaces_.begin(); it != surfaces_.end();) {
        if (!it->second) {
            it = surfaces_.erase(it);
        } else if (frame_counter_ - it->second->last_use > kIdleFrames) {
            DropSurfaceImages(*it->second);
            it = surfaces_.erase(it);
            gone++;
        } else
            ++it;
    }
    if (gone && Once(fmt::format("evict{}", frame_counter_ / 3600)))
        LOG_INFO("Vulkan", "{} idle textures, buffers and targets released ({} textures, {} targets left)", gone, textures_.size(), surfaces_.size());
}

// ================================================================ samplers
VkSampler VulkanRenderer::GetSampler(const u32* tsc, bool shadow) {
    const u64 key = Hash64(tsc, 32) ^ (shadow ? 0x5AD0ull << 40 : 0);
    if (auto it = samplers_.find(key); it != samplers_.end())
        return it->second;
    bool border_used = false;
    auto wrap = [&](u32 m) {
        switch (m) {
        case 0: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 3:
        case 6: border_used = true; return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case 5:
        case 7: return display_.MirrorClamp() ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        }
    };
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = wrap(tsc[0] & 7);
    si.addressModeV = wrap((tsc[0] >> 3) & 7);
    si.addressModeW = wrap((tsc[0] >> 6) & 7);
    const bool mag = (tsc[1] & 3) == 2, min = ((tsc[1] >> 4) & 3) == 2;
    const u32 mip = (tsc[1] >> 6) & 3;
    si.magFilter = mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mip == 3 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    const u32 aniso = (tsc[0] >> 20) & 7;
    if (aniso > 0 && mag && min && display_.Features().samplerAnisotropy) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = std::min(float(1u << aniso), std::min(16.0f, limits_.maxSamplerAnisotropy));
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR; // (Direct3D's anisotropic filter is linear in every direction)
    }
    si.mipLodBias = std::clamp(float(s32(((tsc[1] >> 12) & 0x1FFF) << 19) >> 19) / 256.0f, -limits_.maxSamplerLodBias, limits_.maxSamplerLodBias);
    si.minLod = float(tsc[2] & 0xFFF) / 256.0f;
    si.maxLod = mip == 1 ? 0.0f : float((tsc[2] >> 12) & 0xFFF) / 256.0f;
    if (shadow) {
        si.compareEnable = VK_TRUE;
        si.compareOp = CompareOp(((tsc[0] >> 10) & 7) + 1);
    }
    // The border colour: one of the fixed three where it is one, else the exact colour where the driver can.
    float border[4];
    std::memcpy(border, &tsc[4], 16);
    VkSamplerCustomBorderColorCreateInfoEXT custom{VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    const bool black = border[0] == 0 && border[1] == 0 && border[2] == 0, white = border[0] == 1 && border[1] == 1 && border[2] == 1;
    if (black && border[3] == 0)
        si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    else if (black && border[3] == 1)
        si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    else if (white && border[3] == 1)
        si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    else if (border_used && display_.CustomBorderColors()) {
        si.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
        std::memcpy(custom.customBorderColor.float32, border, 16);
        custom.format = VK_FORMAT_UNDEFINED;
        si.pNext = &custom;
    } else { // the nearest of the fixed ones
        si.borderColor = border[3] < 0.5f ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                         : border[0] > 0.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        if (border_used && Once("bordercolour"))
            LOG_INFO("Vulkan", "a sampler's border colour ({}, {}, {}, {}) is approximated: the driver has no custom border colours", border[0],
                     border[1], border[2], border[3]);
    }
    VkSampler s = VK_NULL_HANDLE;
    vkCreateSampler(dev_, &si, nullptr, &s);
    samplers_[key] = s;
    return s;
}

} // namespace gpu
