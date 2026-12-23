// What the platform layer draws over the shown frame (gpu/overlay.h): the phone's on-screen controls today.
#include <cstring>

#include "gpu/vulkan/renderer_vk.h"

namespace gpu {

// (Vulkan 1.3 entry points come from the device: renderer_vk.cpp)
static PFN_vkCmdBeginRendering pBeginRendering = nullptr;
static PFN_vkCmdEndRendering pEndRendering = nullptr;

// ================================================================ overlay
// Rounded boxes and atlas glyphs over the shown frame, alpha-blended. The two shaders are written in the translator's
// own dialect and go through the same SPIR-V generator as the game's.
namespace {
const char* const kOverlayVs = R"hlsl(
struct VSIn { float4 a0 : ATTR0; float4 a1 : ATTR1; float4 a2 : ATTR2; float4 a3 : ATTR3; float4 a4 : ATTR4; };
struct VSOut { float4 pos : SV_Position; float4 a0 : ATTR0; float4 a1 : ATTR1; float4 a2 : ATTR2; float4 a3 : ATTR3; float4 a4 : ATTR4; };
VSOut main(VSIn input) {
    VSOut o;
    o.pos = float4(input.a0.x, input.a0.y, 0.0f, 1.0f);
    o.a0 = input.a0;
    o.a1 = input.a1;
    o.a2 = input.a2;
    o.a3 = input.a3;
    o.a4 = input.a4;
    return o;
}
)hlsl";
const char* const kOverlayPs = R"hlsl(
Texture2D<float4> tex0 : register(t0);
SamplerState smp0 : register(s0);
struct PSIn { float4 pos : SV_Position; float4 a0 : ATTR0; float4 a1 : ATTR1; float4 a2 : ATTR2; float4 a3 : ATTR3; float4 a4 : ATTR4; };
struct PSOut { float4 c0 : SV_Target0; };
PSOut main(PSIn i) {
    PSOut o;
    if (i.a4.z > 0.5f) {
        float4 t = tex0.SampleLevel(smp0, float2(i.a4.x, i.a4.y), 0.0f);
        o.c0 = float4(i.a1.x, i.a1.y, i.a1.z, i.a1.w * t.x);
        return o;
    }
    float qx = abs(i.a0.z) - (i.a3.x - i.a3.z);
    float qy = abs(i.a0.w) - (i.a3.y - i.a3.z);
    float mx = max(qx, 0.0f);
    float my = max(qy, 0.0f);
    float d = sqrt(mx * mx + my * my) + min(max(qx, qy), 0.0f) - i.a3.z;
    float inside = saturate(0.5f - d);
    float ring = inside * saturate(d + i.a3.w + 0.5f);
    float af = i.a1.w * inside * (1.0f - ring);
    float ar = i.a2.w * ring;
    float a = af + ar;
    float inv = 1.0f / max(a, 0.0001f);
    o.c0 = float4((i.a1.x * af + i.a2.x * ar) * inv, (i.a1.y * af + i.a2.y * ar) * inv, (i.a1.z * af + i.a2.z * ar) * inv, a);
    return o;
}
)hlsl";
constexpr u32 kOverlayVertex = 80; // five float4: position + local, fill, ring, shape, atlas
} // namespace

void VulkanRenderer::SetOverlayAtlas(std::vector<u8> pixels, u32 width, u32 height) {
    std::lock_guard lk(atlas_mutex_);
    atlas_pending_ = std::move(pixels);
    atlas_w_ = width, atlas_h_ = height;
}

void VulkanRenderer::DrawOverlay(VkCommandBuffer cmd, u32 image_index) {
    if (!overlay_source || overlay_failed_)
        return;
    if (!pBeginRendering) {
        pBeginRendering = reinterpret_cast<PFN_vkCmdBeginRendering>(vkGetDeviceProcAddr(dev_, "vkCmdBeginRendering"));
        pEndRendering = reinterpret_cast<PFN_vkCmdEndRendering>(vkGetDeviceProcAddr(dev_, "vkCmdEndRendering"));
    }
    const VkExtent2D e = display_.Extent();
    std::vector<OverlayItem> items;
    overlay_source(items, e.width, e.height);
    if (items.empty())
        return;
    Frame& f = Cur();
    { // a new atlas: uploaded with this frame's uploads
        std::lock_guard lk(atlas_mutex_);
        if (!atlas_pending_.empty() && atlas_w_ && atlas_h_ && atlas_pending_.size() >= size_t(atlas_w_) * atlas_h_) {
            if (atlas_.image)
                Retire(atlas_);
            if (MakeImage(atlas_, VK_IMAGE_TYPE_2D, VK_FORMAT_R8_UNORM, atlas_w_, atlas_h_, 1, 1, 1,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT)) {
                VkBuffer sb;
                u64 so;
                std::memcpy(Stage(size_t(atlas_w_) * atlas_h_, sb, so), atlas_pending_.data(), size_t(atlas_w_) * atlas_h_);
                Transition(f.upload, atlas_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                VkBufferImageCopy r{};
                r.bufferOffset = so;
                r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                r.imageExtent = {atlas_w_, atlas_h_, 1};
                vkCmdCopyBufferToImage(f.upload, sb, atlas_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
                Transition(f.upload, atlas_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
            atlas_pending_.clear();
        }
    }
    if (!overlay_pipeline_) {
        std::vector<u32> vs, ps;
        std::string err;
        if (!dxbc::CompileHlslToSpirv(kOverlayVs, dxbc::Stage::Vertex, vs, err) || !dxbc::CompileHlslToSpirv(kOverlayPs, dxbc::Stage::Pixel, ps, err)) {
            LOG_ERROR("Vulkan", "overlay shaders: {}", err);
            overlay_failed_ = true;
            return;
        }
        VkShaderModule vm = VK_NULL_HANDLE, pm = VK_NULL_HANDLE;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = vs.size() * 4, mi.pCode = vs.data();
        vkCreateShaderModule(dev_, &mi, nullptr, &vm);
        mi.codeSize = ps.size() * 4, mi.pCode = ps.data();
        vkCreateShaderModule(dev_, &mi, nullptr, &pm);
        // The pixel shader's set: its texture (t0) and sampler (s0).
        const VkDescriptorSetLayoutBinding lb[2] = {
            {dxbc::kSpirvTextureBase, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
            {dxbc::kSpirvSamplerBase, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = 2, li.pBindings = lb;
        vkCreateDescriptorSetLayout(dev_, &li, nullptr, &overlay_set_layout_);
        const VkDescriptorSetLayout sets[2] = {empty_layout_, overlay_set_layout_};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 2, pli.pSetLayouts = sets;
        vkCreatePipelineLayout(dev_, &pli, nullptr, &overlay_layout_);
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        vkCreateSampler(dev_, &si, nullptr, &overlay_sampler_);
        const VkPipelineShaderStageCreateInfo stages[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vm, "main", nullptr},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, pm, "main", nullptr}};
        const VkVertexInputBindingDescription vb{0, kOverlayVertex, VK_VERTEX_INPUT_RATE_VERTEX};
        VkVertexInputAttributeDescription va[5];
        for (u32 i = 0; i < 5; i++)
            va[i] = {i, 0, VK_FORMAT_R32G32B32A32_SFLOAT, i * 16};
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vi.vertexBindingDescriptionCount = 1, vi.pVertexBindingDescriptions = &vb;
        vi.vertexAttributeDescriptionCount = 5, vi.pVertexAttributeDescriptions = va;
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = 1, vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL, rs.cullMode = VK_CULL_MODE_NONE, rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkPipelineColorBlendAttachmentState att{};
        att.blendEnable = VK_TRUE;
        att.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA, att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        att.colorBlendOp = att.alphaBlendOp = VK_BLEND_OP_ADD;
        att.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1, cb.pAttachments = &att;
        const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = 2, dy.pDynamicStates = dyn;
        const VkFormat fmt = display_.Format();
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = 1, ri.pColorAttachmentFormats = &fmt;
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &ri;
        gi.stageCount = 2, gi.pStages = stages;
        gi.pVertexInputState = &vi, gi.pInputAssemblyState = &ia, gi.pViewportState = &vp, gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms, gi.pDepthStencilState = &ds, gi.pColorBlendState = &cb, gi.pDynamicState = &dy;
        gi.layout = overlay_layout_;
        if (vkCreateGraphicsPipelines(dev_, pipeline_cache_, 1, &gi, nullptr, &overlay_pipeline_) != VK_SUCCESS) {
            LOG_ERROR("Vulkan", "overlay pipeline failed");
            overlay_failed_ = true;
            return;
        }
    }
    u64 off;
    if (!Alloc(f.vertex, items.size() * 6 * kOverlayVertex, 16, off))
        return;
    float* v = reinterpret_cast<float*>(f.vertex.map + off);
    for (const OverlayItem& s : items) {
        static const float kCorner[6][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, -1}, {1, 1}, {-1, 1}};
        for (auto& c : kCorner) {
            const float lx = c[0] * (s.hw + 1.0f), ly = c[1] * (s.hh + 1.0f); // (a pixel more: the edge's soft half)
            *v++ = (s.x + lx) / float(e.width) * 2.0f - 1.0f;
            *v++ = (s.y + ly) / float(e.height) * 2.0f - 1.0f;
            *v++ = lx;
            *v++ = ly;
            for (float x : s.fill)
                *v++ = x;
            for (float x : s.ring)
                *v++ = x;
            *v++ = s.hw, *v++ = s.hh, *v++ = s.radius, *v++ = s.ring_px;
            *v++ = c[0] < 0 ? s.u0 : s.u1;
            *v++ = c[1] < 0 ? s.v0 : s.v1;
            *v++ = s.glyph ? 1.0f : 0.0f;
            *v++ = 0.0f;
        }
    }
    const VkDescriptorSet set = AllocSet(overlay_set_layout_);
    if (!set)
        return;
    VkDescriptorImageInfo tex{VK_NULL_HANDLE, atlas_.image ? atlas_.view : DummyView(shader::TexDim::Tex2D, false),
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo smp{overlay_sampler_, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    const VkWriteDescriptorSet writes[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, dxbc::kSpirvTextureBase, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &tex, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, dxbc::kSpirvSamplerBase, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &smp, nullptr, nullptr}};
    vkUpdateDescriptorSets(dev_, 2, writes, 0, nullptr);
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = display_.View(image_index);
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, e};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    pBeginRendering(cmd, &ri);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, overlay_pipeline_);
    const VkViewport viewport{0, 0, float(e.width), float(e.height), 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    const VkRect2D scissor{{0, 0}, e};
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, overlay_layout_, 1, 1, &set, 0, nullptr);
    const VkDeviceSize vo = off;
    vkCmdBindVertexBuffers(cmd, 0, 1, &f.vertex.buffer, &vo);
    vkCmdDraw(cmd, u32(items.size() * 6), 1, 0, 0);
    pEndRendering(cmd);
}

} // namespace gpu
