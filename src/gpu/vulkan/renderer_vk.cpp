#include "gpu/vulkan/renderer_vk.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iterator>
#include <thread>

#include "core/memory.h"
#include "gpu/formats.h"
#include "gpu/shader/harvest.h"
#include "gpu/shader/maxwell_isa.h"

// Vulkan 1.3 entry points: the NDK's libvulkan for this API level only exports up to 1.1, so these come from the device.
static PFN_vkCmdBeginRendering pCmdBeginRendering = nullptr;
static PFN_vkCmdEndRendering pCmdEndRendering = nullptr;
static PFN_vkCmdSetCullMode pCmdSetCullMode = nullptr;
static PFN_vkCmdSetDepthBiasEnable pCmdSetDepthBiasEnable = nullptr;
static PFN_vkCmdSetDepthCompareOp pCmdSetDepthCompareOp = nullptr;
static PFN_vkCmdSetDepthTestEnable pCmdSetDepthTestEnable = nullptr;
static PFN_vkCmdSetDepthWriteEnable pCmdSetDepthWriteEnable = nullptr;
static PFN_vkCmdSetFrontFace pCmdSetFrontFace = nullptr;
static PFN_vkCmdSetStencilOp pCmdSetStencilOp = nullptr;
static PFN_vkCmdSetStencilTestEnable pCmdSetStencilTestEnable = nullptr;
#define vkCmdBeginRendering pCmdBeginRendering
#define vkCmdEndRendering pCmdEndRendering
#define vkCmdSetCullMode pCmdSetCullMode
#define vkCmdSetDepthBiasEnable pCmdSetDepthBiasEnable
#define vkCmdSetDepthCompareOp pCmdSetDepthCompareOp
#define vkCmdSetDepthTestEnable pCmdSetDepthTestEnable
#define vkCmdSetDepthWriteEnable pCmdSetDepthWriteEnable
#define vkCmdSetFrontFace pCmdSetFrontFace
#define vkCmdSetStencilOp pCmdSetStencilOp
#define vkCmdSetStencilTestEnable pCmdSetStencilTestEnable

namespace gpu {

namespace {

constexpr u64 kUniformRing = 24ull << 20, kVertexRing = 96ull << 20, kStagingRing = 64ull << 20;
constexpr u32 kDefaultAttribBinding = 16; // attributes without a stream read {0, 0, 0, 1} from here
constexpr u32 kDriverCb = 13;
constexpr u32 kDriverBytes = 1568; // the translator's "Driver" cbuffer (shader/translator.cpp)

VkFormat ToVk(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case DXGI_FORMAT_R32G32B32A32_UINT: return VK_FORMAT_R32G32B32A32_UINT;
    case DXGI_FORMAT_R32G32B32A32_SINT: return VK_FORMAT_R32G32B32A32_SINT;
    case DXGI_FORMAT_R32G32B32_FLOAT: return VK_FORMAT_R32G32B32_SFLOAT;
    case DXGI_FORMAT_R32G32B32_UINT: return VK_FORMAT_R32G32B32_UINT;
    case DXGI_FORMAT_R32G32B32_SINT: return VK_FORMAT_R32G32B32_SINT;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case DXGI_FORMAT_R16G16B16A16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case DXGI_FORMAT_R16G16B16A16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case DXGI_FORMAT_R16G16B16A16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case DXGI_FORMAT_R16G16B16A16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    case DXGI_FORMAT_R32G32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
    case DXGI_FORMAT_R32G32_UINT: return VK_FORMAT_R32G32_UINT;
    case DXGI_FORMAT_R32G32_SINT: return VK_FORMAT_R32G32_SINT;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case DXGI_FORMAT_R10G10B10A2_UINT: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case DXGI_FORMAT_R11G11B10_FLOAT: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case DXGI_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
    case DXGI_FORMAT_R8G8B8A8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case DXGI_FORMAT_R8G8B8A8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case DXGI_FORMAT_R8G8B8A8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case DXGI_FORMAT_R16G16_FLOAT: return VK_FORMAT_R16G16_SFLOAT;
    case DXGI_FORMAT_R16G16_UNORM: return VK_FORMAT_R16G16_UNORM;
    case DXGI_FORMAT_R16G16_UINT: return VK_FORMAT_R16G16_UINT;
    case DXGI_FORMAT_R16G16_SNORM: return VK_FORMAT_R16G16_SNORM;
    case DXGI_FORMAT_R16G16_SINT: return VK_FORMAT_R16G16_SINT;
    case DXGI_FORMAT_D32_FLOAT: return VK_FORMAT_D32_SFLOAT;
    case DXGI_FORMAT_R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
    case DXGI_FORMAT_R32_UINT: return VK_FORMAT_R32_UINT;
    case DXGI_FORMAT_R32_SINT: return VK_FORMAT_R32_SINT;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return VK_FORMAT_D32_SFLOAT_S8_UINT; // (24-bit depth is rare on phones)
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return VK_FORMAT_D32_SFLOAT_S8_UINT;
    case DXGI_FORMAT_D16_UNORM: return VK_FORMAT_D16_UNORM;
    case DXGI_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R8G8_UINT: return VK_FORMAT_R8G8_UINT;
    case DXGI_FORMAT_R8G8_SNORM: return VK_FORMAT_R8G8_SNORM;
    case DXGI_FORMAT_R8G8_SINT: return VK_FORMAT_R8G8_SINT;
    case DXGI_FORMAT_R16_FLOAT: return VK_FORMAT_R16_SFLOAT;
    case DXGI_FORMAT_R16_UNORM: return VK_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R16_UINT: return VK_FORMAT_R16_UINT;
    case DXGI_FORMAT_R16_SNORM: return VK_FORMAT_R16_SNORM;
    case DXGI_FORMAT_R16_SINT: return VK_FORMAT_R16_SINT;
    case DXGI_FORMAT_R8_UNORM: return VK_FORMAT_R8_UNORM;
    case DXGI_FORMAT_A8_UNORM: return VK_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R8_UINT: return VK_FORMAT_R8_UINT;
    case DXGI_FORMAT_R8_SNORM: return VK_FORMAT_R8_SNORM;
    case DXGI_FORMAT_R8_SINT: return VK_FORMAT_R8_SINT;
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    case DXGI_FORMAT_BC1_UNORM: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case DXGI_FORMAT_BC1_UNORM_SRGB: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case DXGI_FORMAT_BC2_UNORM: return VK_FORMAT_BC2_UNORM_BLOCK;
    case DXGI_FORMAT_BC2_UNORM_SRGB: return VK_FORMAT_BC2_SRGB_BLOCK;
    case DXGI_FORMAT_BC3_UNORM: return VK_FORMAT_BC3_UNORM_BLOCK;
    case DXGI_FORMAT_BC3_UNORM_SRGB: return VK_FORMAT_BC3_SRGB_BLOCK;
    case DXGI_FORMAT_BC4_UNORM: return VK_FORMAT_BC4_UNORM_BLOCK;
    case DXGI_FORMAT_BC4_SNORM: return VK_FORMAT_BC4_SNORM_BLOCK;
    case DXGI_FORMAT_BC5_UNORM: return VK_FORMAT_BC5_UNORM_BLOCK;
    case DXGI_FORMAT_BC5_SNORM: return VK_FORMAT_BC5_SNORM_BLOCK;
    case DXGI_FORMAT_BC6H_UF16: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
    case DXGI_FORMAT_BC6H_SF16: return VK_FORMAT_BC6H_SFLOAT_BLOCK;
    case DXGI_FORMAT_BC7_UNORM: return VK_FORMAT_BC7_UNORM_BLOCK;
    case DXGI_FORMAT_BC7_UNORM_SRGB: return VK_FORMAT_BC7_SRGB_BLOCK;
    case DXGI_FORMAT_B5G6R5_UNORM: return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case DXGI_FORMAT_B5G5R5A1_UNORM: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case DXGI_FORMAT_B4G4R4A4_UNORM: return VK_FORMAT_A4R4G4B4_UNORM_PACK16;
    case DXGI_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    default: return VK_FORMAT_UNDEFINED;
    }
}

VkFormat AstcFormat(u32 bw, u32 bh, bool srgb) {
    static const struct {
        u32 w, h;
        VkFormat unorm, srgb;
    } k[] = {
        {4, 4, VK_FORMAT_ASTC_4x4_UNORM_BLOCK, VK_FORMAT_ASTC_4x4_SRGB_BLOCK},
        {5, 4, VK_FORMAT_ASTC_5x4_UNORM_BLOCK, VK_FORMAT_ASTC_5x4_SRGB_BLOCK},
        {5, 5, VK_FORMAT_ASTC_5x5_UNORM_BLOCK, VK_FORMAT_ASTC_5x5_SRGB_BLOCK},
        {6, 5, VK_FORMAT_ASTC_6x5_UNORM_BLOCK, VK_FORMAT_ASTC_6x5_SRGB_BLOCK},
        {6, 6, VK_FORMAT_ASTC_6x6_UNORM_BLOCK, VK_FORMAT_ASTC_6x6_SRGB_BLOCK},
        {8, 5, VK_FORMAT_ASTC_8x5_UNORM_BLOCK, VK_FORMAT_ASTC_8x5_SRGB_BLOCK},
        {8, 6, VK_FORMAT_ASTC_8x6_UNORM_BLOCK, VK_FORMAT_ASTC_8x6_SRGB_BLOCK},
        {8, 8, VK_FORMAT_ASTC_8x8_UNORM_BLOCK, VK_FORMAT_ASTC_8x8_SRGB_BLOCK},
        {10, 5, VK_FORMAT_ASTC_10x5_UNORM_BLOCK, VK_FORMAT_ASTC_10x5_SRGB_BLOCK},
        {10, 6, VK_FORMAT_ASTC_10x6_UNORM_BLOCK, VK_FORMAT_ASTC_10x6_SRGB_BLOCK},
        {10, 8, VK_FORMAT_ASTC_10x8_UNORM_BLOCK, VK_FORMAT_ASTC_10x8_SRGB_BLOCK},
        {10, 10, VK_FORMAT_ASTC_10x10_UNORM_BLOCK, VK_FORMAT_ASTC_10x10_SRGB_BLOCK},
        {12, 10, VK_FORMAT_ASTC_12x10_UNORM_BLOCK, VK_FORMAT_ASTC_12x10_SRGB_BLOCK},
        {12, 12, VK_FORMAT_ASTC_12x12_UNORM_BLOCK, VK_FORMAT_ASTC_12x12_SRGB_BLOCK},
    };
    for (auto& e : k)
        if (e.w == bw && e.h == bh)
            return srgb ? e.srgb : e.unorm;
    return VK_FORMAT_UNDEFINED;
}

// Texture image control (the guest's texture descriptor: 8 words).
struct Tic {
    const u32* w;
    u32 Format() const { return w[0] & 0x7F; }
    u32 RType() const { return (w[0] >> 7) & 7; }
    u32 Swizzle() const { return (w[0] >> 19) & 0xFFF; }
    u64 Address() const { return (u64(w[2] & 0xFFFF) << 32) | w[1]; }
    u32 HeaderVersion() const { return (w[2] >> 21) & 7; }
    u32 BlockHeight() const { return (w[3] >> 3) & 7; }
    u32 BlockDepth() const { return (w[3] >> 6) & 7; }
    u32 MaxMip() const { return (w[3] >> 28) & 0xF; }
    u32 Pitch() const { return (w[3] & 0xFFFF) << 5; }
    bool IsBuffer() const { return HeaderVersion() == 0; }
    u32 Width() const { return (IsBuffer() ? ((w[3] & 0xFFFF) << 16) | (w[4] & 0xFFFF) : w[4] & 0xFFFF) + 1; }
    bool Srgb() const { return (w[4] >> 22) & 1; }
    u32 Type() const { return (w[4] >> 23) & 0xF; }
    u32 Height() const { return (w[5] & 0xFFFF) + 1; }
    u32 Depth() const { return ((w[5] >> 16) & 0x3FFF) + 1; }
};

// Vertex attribute register -> format, as gpu/d3d11's AttribFormat. `kind`: 0 float input, 1 uint, 2 sint (the
// shader's input type has to match), +2 when the integers are "scaled" (converted to float in the shader),
// 5 = 10:10:10:2 signed normalised (unpacked in the shader).
VkFormat AttribFormat(u32 f, u32& kind) {
    const u32 size = (f >> 21) & 0x3F, type = (f >> 27) & 7;
    const bool bgra = f >> 31;
    kind = type == 4 ? 1 : type == 3 ? 2 : type == 5 ? 3 : type == 6 ? 4 : 0;
    const bool u = type == 4 || type == 5, s = type == 3 || type == 6, sn = type == 1, un = type == 2;
    auto pick = [&](VkFormat fl, VkFormat ui, VkFormat si, VkFormat unorm, VkFormat snorm) {
        return u ? ui : s ? si : un ? unorm : sn ? snorm : fl;
    };
    const VkFormat X = VK_FORMAT_UNDEFINED;
    switch (size) {
    case 0x01: return pick(VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT, X, X);
    case 0x02: return pick(VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32_SINT, X, X);
    case 0x04: return pick(VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_SINT, X, X);
    case 0x12: return pick(VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT, X, X);
    case 0x03:
    case 0x05:
        return pick(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_SINT,
                    VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SNORM);
    case 0x0F:
        return pick(VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM);
    case 0x1B: return pick(VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16_UINT, VK_FORMAT_R16_SINT, VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM);
    case 0x0A:
    case 0x13:
        if (bgra && un)
            return VK_FORMAT_B8G8R8A8_UNORM;
        return pick(X, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM);
    case 0x18: return pick(X, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SNORM);
    case 0x1D: return pick(X, VK_FORMAT_R8_UINT, VK_FORMAT_R8_SINT, VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SNORM);
    case 0x30:
        if (un)
            return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        kind = sn ? 5 : 1;
        return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case 0x31: kind = 0; return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    default: return X;
    }
}

VkCompareOp CompareOp(u32 f) {
    static const VkCompareOp k[8] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL,
                                     VK_COMPARE_OP_GREATER, VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_ALWAYS};
    if (f >= 1 && f <= 8)
        return k[f - 1];
    if (f >= 0x200 && f <= 0x207)
        return k[f - 0x200];
    return VK_COMPARE_OP_ALWAYS;
}
VkStencilOp StencilOp(u32 o) {
    switch (o) {
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}
VkBlendFactor BlendFactor(u32 f, bool alpha) {
    f &= ~0x4000u; // (the GL-encoded values)
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return alpha ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return alpha ? VK_BLEND_FACTOR_DST_ALPHA : VK_BLEND_FACTOR_DST_COLOR;
    case 0xA: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0xB: return alpha ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0xE:
    case 0xF: return alpha ? VK_BLEND_FACTOR_CONSTANT_ALPHA : VK_BLEND_FACTOR_CONSTANT_COLOR;
    default: return VK_BLEND_FACTOR_ONE; // (no shader writes a second colour: the SRC1 factors are not used)
    }
}
VkBlendOp BlendOp(u32 e) {
    switch (e & ~0x8000u) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

bool Replace(std::string& s, const std::string& from, const std::string& to) {
    const size_t at = s.find(from);
    if (at == std::string::npos)
        return false;
    s.replace(at, from.size(), to);
    return true;
}

} // namespace

// ================================================================ device helpers
VulkanRenderer::VulkanRenderer(android::VkDisplay& display) : display_(display), dev_(display.Device()) {
    pCmdBeginRendering = reinterpret_cast<PFN_vkCmdBeginRendering>(vkGetDeviceProcAddr(dev_, "vkCmdBeginRendering"));
    pCmdEndRendering = reinterpret_cast<PFN_vkCmdEndRendering>(vkGetDeviceProcAddr(dev_, "vkCmdEndRendering"));
    pCmdSetCullMode = reinterpret_cast<PFN_vkCmdSetCullMode>(vkGetDeviceProcAddr(dev_, "vkCmdSetCullMode"));
    pCmdSetDepthBiasEnable = reinterpret_cast<PFN_vkCmdSetDepthBiasEnable>(vkGetDeviceProcAddr(dev_, "vkCmdSetDepthBiasEnable"));
    pCmdSetDepthCompareOp = reinterpret_cast<PFN_vkCmdSetDepthCompareOp>(vkGetDeviceProcAddr(dev_, "vkCmdSetDepthCompareOp"));
    pCmdSetDepthTestEnable = reinterpret_cast<PFN_vkCmdSetDepthTestEnable>(vkGetDeviceProcAddr(dev_, "vkCmdSetDepthTestEnable"));
    pCmdSetDepthWriteEnable = reinterpret_cast<PFN_vkCmdSetDepthWriteEnable>(vkGetDeviceProcAddr(dev_, "vkCmdSetDepthWriteEnable"));
    pCmdSetFrontFace = reinterpret_cast<PFN_vkCmdSetFrontFace>(vkGetDeviceProcAddr(dev_, "vkCmdSetFrontFace"));
    pCmdSetStencilOp = reinterpret_cast<PFN_vkCmdSetStencilOp>(vkGetDeviceProcAddr(dev_, "vkCmdSetStencilOp"));
    pCmdSetStencilTestEnable = reinterpret_cast<PFN_vkCmdSetStencilTestEnable>(vkGetDeviceProcAddr(dev_, "vkCmdSetStencilTestEnable"));
    if (!pCmdBeginRendering || !pCmdSetCullMode)
        PANIC("Vulkan: the driver lacks the 1.3 functions the renderer uses");
    vkGetPhysicalDeviceMemoryProperties(display_.Gpu(), &mem_props_);
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(display_.Gpu(), &props);
    limits_ = props.limits;
    for (Frame& f : frames_) {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.queueFamilyIndex = display_.QueueFamily();
        vkCreateCommandPool(dev_, &pci, nullptr, &f.pool);
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = f.pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 2;
        VkCommandBuffer cmds[2];
        vkAllocateCommandBuffers(dev_, &cai, cmds);
        f.upload = cmds[0], f.draw = cmds[1];
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vkCreateFence(dev_, &fci, nullptr, &f.fence);
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(dev_, &sci, nullptr, &f.acquired);
        vkCreateSemaphore(dev_, &sci, nullptr, &f.rendered);
        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 40000}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 40000},
                                              {VK_DESCRIPTOR_TYPE_SAMPLER, 40000},        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8000},
                                              {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 2000}};
        VkDescriptorPoolCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dci.maxSets = 8000;
        dci.poolSizeCount = 5;
        dci.pPoolSizes = sizes;
        vkCreateDescriptorPool(dev_, &dci, nullptr, &f.descriptors);
        f.uniform = MakeBuffer(kUniformRing, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        f.vertex = MakeBuffer(kVertexRing, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, true);
        f.staging = MakeBuffer(kStagingRing, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
    }
    // What unbound resources read: zeros (as Direct3D), and {0, 0, 0, 1} for attributes without a stream.
    zero_buffer_ = MakeBuffer(65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                         VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT, true);
    std::memset(zero_buffer_.map, 0, 65536);
    default_attrib_ = MakeBuffer(64, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, true);
    const float one[4] = {0, 0, 0, 1};
    std::memcpy(default_attrib_.map, one, 16);
    VkBufferViewCreateInfo bvi{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
    bvi.buffer = zero_buffer_.buffer;
    bvi.format = VK_FORMAT_R32G32B32A32_SFLOAT;
    bvi.range = 4096;
    vkCreateBufferView(dev_, &bvi, nullptr, &dummy_buffer_view_);
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.maxLod = VK_LOD_CLAMP_NONE;
    vkCreateSampler(dev_, &si, nullptr, &dummy_sampler_);
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    vkCreateDescriptorSetLayout(dev_, &li, nullptr, &empty_layout_);
    LOG_INFO("Vulkan", "renderer ready: rings {} / {} / {} MB a frame, two frames", kUniformRing >> 20, kVertexRing >> 20, kStagingRing >> 20);
}

VulkanRenderer::~VulkanRenderer() {
    if (dev_)
        vkDeviceWaitIdle(dev_); // (the process ends with the renderer: the driver frees the rest)
}

u32 VulkanRenderer::MemoryType(u32 type_bits, VkMemoryPropertyFlags flags) const {
    for (u32 i = 0; i < mem_props_.memoryTypeCount; i++)
        if ((type_bits & (1u << i)) && (mem_props_.memoryTypes[i].propertyFlags & flags) == flags)
            return i;
    for (u32 i = 0; i < mem_props_.memoryTypeCount; i++)
        if (type_bits & (1u << i))
            return i;
    return 0;
}

VulkanRenderer::Buffer VulkanRenderer::MakeBuffer(u64 size, VkBufferUsageFlags usage, bool host_visible) {
    Buffer b;
    b.size = size;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    if (vkCreateBuffer(dev_, &bi, nullptr, &b.buffer) != VK_SUCCESS)
        PANIC("Vulkan: no buffer of {} bytes", size);
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(dev_, b.buffer, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = MemoryType(req.memoryTypeBits, host_visible ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                                                     : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(dev_, &ai, nullptr, &b.memory) != VK_SUCCESS)
        PANIC("Vulkan: no memory for a buffer of {} bytes", size);
    vkBindBufferMemory(dev_, b.buffer, b.memory, 0);
    if (host_visible) {
        void* p = nullptr;
        vkMapMemory(dev_, b.memory, 0, VK_WHOLE_SIZE, 0, &p);
        b.map = static_cast<u8*>(p);
    }
    return b;
}

void VulkanRenderer::DestroyBuffer(Buffer& b) {
    if (b.buffer)
        vkDestroyBuffer(dev_, b.buffer, nullptr);
    if (b.memory)
        vkFreeMemory(dev_, b.memory, nullptr);
    b = {};
}

VkImageView VulkanRenderer::MakeView(const Image& img, VkImageViewType type, VkImageAspectFlags aspect) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img.image;
    vi.viewType = type;
    vi.format = img.format;
    vi.subresourceRange = {aspect, 0, img.levels, 0, img.layers};
    if (type == VK_IMAGE_VIEW_TYPE_2D || type == VK_IMAGE_VIEW_TYPE_1D || type == VK_IMAGE_VIEW_TYPE_3D)
        vi.subresourceRange.layerCount = 1;
    else if (type == VK_IMAGE_VIEW_TYPE_CUBE)
        vi.subresourceRange.layerCount = 6;
    VkImageView v = VK_NULL_HANDLE;
    vkCreateImageView(dev_, &vi, nullptr, &v);
    return v;
}

bool VulkanRenderer::MakeImage(Image& img, VkImageType type, VkFormat format, u32 w, u32 h, u32 d, u32 layers, u32 levels,
                               VkImageUsageFlags usage, VkImageCreateFlags flags, VkImageViewType view_type, VkImageAspectFlags aspect) {
    img = {};
    img.format = format;
    img.width = w, img.height = h, img.depth = d, img.layers = layers, img.levels = levels;
    img.aspect = aspect;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.flags = flags;
    ii.imageType = type;
    ii.format = format;
    ii.extent = {w, h, d};
    ii.mipLevels = levels;
    ii.arrayLayers = layers;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    if (vkCreateImage(dev_, &ii, nullptr, &img.image) != VK_SUCCESS) {
        img = {};
        return false;
    }
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(dev_, img.image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(dev_, &ai, nullptr, &img.memory) != VK_SUCCESS) {
        vkDestroyImage(dev_, img.image, nullptr);
        img = {};
        return false;
    }
    vkBindImageMemory(dev_, img.image, img.memory, 0);
    img.view = MakeView(img, view_type, aspect);
    return true;
}

// The image may still be in use by commands recorded this frame: it goes when the frame comes round again.
void VulkanRenderer::Retire(Image& img) {
    if (img.image)
        Cur().retired_images.push_back(img);
    img = {};
}

void VulkanRenderer::Transition(VkCommandBuffer cmd, Image& img, VkImageLayout to) {
    if (img.layout == to)
        return;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = img.layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img.image;
    b.subresourceRange = {img.aspect, 0, img.levels, 0, img.layers};
    b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    img.layout = to;
}

// ================================================================ frame
void VulkanRenderer::BeginFrame() {
    Frame& f = Cur();
    if (f.begun)
        return;
    vkWaitForFences(dev_, 1, &f.fence, VK_TRUE, UINT64_MAX);
    for (Image& i : f.retired_images) {
        vkDestroyImageView(dev_, i.view, nullptr);
        vkDestroyImage(dev_, i.image, nullptr);
        vkFreeMemory(dev_, i.memory, nullptr);
    }
    f.retired_images.clear();
    for (VkImageView v : f.retired_views)
        vkDestroyImageView(dev_, v, nullptr);
    f.retired_views.clear();
    for (Buffer& b : f.big_staging)
        DestroyBuffer(b);
    f.big_staging.clear();
    vkResetCommandPool(dev_, f.pool, 0);
    vkResetDescriptorPool(dev_, f.descriptors, 0);
    f.uniform.used = f.vertex.used = f.staging.used = 0;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(f.upload, &bi);
    vkBeginCommandBuffer(f.draw, &bi);
    f.begun = true;
}

void VulkanRenderer::EndPass() {
    if (!in_pass_)
        return;
    vkCmdEndRendering(Cur().draw);
    in_pass_ = false;
    pass_count_ = 0;
    pass_color_ = {};
    pass_depth_ = nullptr;
}

bool VulkanRenderer::Alloc(Buffer& ring, u64 size, u64 align, u64& offset) {
    const u64 at = common::AlignUp(ring.used, align);
    if (at + size > ring.size)
        return false;
    offset = at;
    ring.used = at + size;
    return true;
}

u8* VulkanRenderer::Stage(u64 size, VkBuffer& buffer, u64& offset) {
    Frame& f = Cur();
    if (Alloc(f.staging, size, 16, offset)) {
        buffer = f.staging.buffer;
        return f.staging.map + offset;
    }
    Buffer b = MakeBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
    f.big_staging.push_back(b);
    buffer = b.buffer;
    offset = 0;
    return b.map;
}

// ================================================================ surfaces
VulkanRenderer::Surface* VulkanRenderer::FindSurfaceByGpu(u64 gpu_va) {
    auto it = surfaces_.find(gpu_va);
    return it == surfaces_.end() ? nullptr : it->second.get();
}

VulkanRenderer::Surface* VulkanRenderer::GetSurface(u64 gpu_va, u32 width, u32 height, u32 format, u32 tile, bool depth) {
    if (!width || !height || width > 16384 || height > 16384)
        return nullptr;
    auto& slot = surfaces_[gpu_va];
    if (slot && slot->img.width == width && slot->img.height == height && slot->format == format && slot->depth == depth) {
        slot->last_use = frame_counter_;
        return slot.get();
    }
    const RtFormatInfo fi = depth ? ZetaFormat(format) : RtFormat(format);
    const VkFormat vf = ToVk(fi.dxgi);
    if (vf == VK_FORMAT_UNDEFINED) {
        if (Once(fmt::format("rtfmt{}{:#x}", depth, format)))
            LOG_ERROR("Vulkan", "{} target format {:#x} is not handled", depth ? "depth" : "colour", format);
        return nullptr;
    }
    BeginFrame();
    if (slot) { // replaced: its contents are dropped, as the Direct3D renderer does
        for (u32 i = 0; i < pass_count_; i++)
            if (pass_color_[i] == slot.get())
                EndPass();
        if (pass_depth_ == slot.get())
            EndPass();
        if (slot->sample_view)
            Cur().retired_views.push_back(slot->sample_view);
        Retire(slot->img);
    }
    auto s = std::make_unique<Surface>();
    s->gpu_va = gpu_va;
    s->cpu_va = G().As().Translate(gpu_va);
    s->format = format;
    s->depth = depth;
    s->last_use = frame_counter_;
    const bool stencil = vf == VK_FORMAT_D32_SFLOAT_S8_UINT;
    const VkImageAspectFlags aspect = depth ? (VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)) : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageUsageFlags usage = (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!MakeImage(s->img, VK_IMAGE_TYPE_2D, vf, width, height, 1, 1, 1, usage, 0, VK_IMAGE_VIEW_TYPE_2D, aspect)) {
        LOG_ERROR("Vulkan", "no image for a {}x{} target of format {:#x}", width, height, format);
        slot.reset();
        return nullptr;
    }
    s->sample_view = depth ? MakeView(s->img, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT) : VK_NULL_HANDLE;
    // First contents: what the guest has there (colour, block-linear), else cleared.
    VkCommandBuffer up = Cur().upload;
    Transition(up, s->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    bool filled = false;
    const bool pitch_linear = (tile >> 12) & 1;
    if (!depth && !pitch_linear && s->cpu_va && fi.bpp && (64 % fi.bpp) == 0) {
        const u32 bh = (tile >> 4) & 0xF;
        const u64 size = BlockLinearSize(width, height, 1, fi.bpp, bh, 0);
        std::vector<u8> raw(size);
        if (G().ReadGpuPartial(gpu_va, raw.data(), size) == size) {
            VkBuffer sb;
            u64 so;
            u8* dst = Stage(u64(width) * height * fi.bpp, sb, so);
            Deswizzle(raw.data(), dst, width, height, 1, fi.bpp, bh, 0, width * fi.bpp);
            VkBufferImageCopy r{};
            r.bufferOffset = so;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {width, height, 1};
            vkCmdCopyBufferToImage(up, sb, s->img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            filled = true;
        }
    }
    if (!filled) {
        const VkImageSubresourceRange range{aspect, 0, 1, 0, 1};
        if (depth) {
            const VkClearDepthStencilValue v{1.0f, 0};
            vkCmdClearDepthStencilImage(up, s->img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
        } else {
            const VkClearColorValue v{};
            vkCmdClearColorImage(up, s->img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
        }
    }
    Transition(up, s->img, depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    LOG_INFO("Vulkan", "{} target {:#x}: {}x{}, format {:#x}{}", depth ? "depth" : "colour", gpu_va, width, height, format,
             filled ? ", from guest memory" : "");
    slot = std::move(s);
    return slot.get();
}

void VulkanRenderer::ClearColor(u32 rt, const float color[4]) {
    const DrawState& m = G().State();
    if (rt >= 8 || !m.color[rt].format)
        return;
    Surface* s = GetSurface(m.color[rt].addr, m.color[rt].width, m.color[rt].height, m.color[rt].format, m.color[rt].tile, false);
    if (!s)
        return;
    BeginFrame();
    EndPass();
    VkCommandBuffer cmd = Cur().draw;
    Transition(cmd, s->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue v{};
    std::memcpy(v.float32, color, 16);
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, s->img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
}

void VulkanRenderer::ClearDepthStencil(bool depth, bool stencil, float depth_value, u8 stencil_value) {
    const DrawState& m = G().State();
    if (!m.depth.enabled || (!depth && !stencil))
        return;
    Surface* s = GetSurface(m.depth.addr, m.depth.width, m.depth.height, m.depth.format, 0, true);
    if (!s)
        return;
    BeginFrame();
    EndPass();
    VkCommandBuffer cmd = Cur().draw;
    Transition(cmd, s->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageAspectFlags aspects = 0;
    if (depth)
        aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (stencil && (s->img.aspect & VK_IMAGE_ASPECT_STENCIL_BIT))
        aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!aspects)
        return;
    const VkClearDepthStencilValue v{depth_value, stencil_value};
    const VkImageSubresourceRange range{aspects, 0, 1, 0, 1};
    vkCmdClearDepthStencilImage(cmd, s->img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
}

// ================================================================ shaders
void VulkanRenderer::ForgetCode() {
    shader_by_addr_.clear();
    geometry_emits_.clear();
    watched_.clear();
    code_generation_++;
}

void VulkanRenderer::CheckShaderCode() {
    bool changed = false;
    for (auto& [addr, w] : watched_) {
        if (!w.cpu || !G().Mem().ConsumeDirty(w.cpu, w.size, 3))
            continue;
        G().Mem().TrackWrites(w.cpu, w.size, 3);
        if (Hash64(G().Mem().Ptr(w.cpu), w.size) != w.hash)
            changed = true;
    }
    if (changed)
        ForgetCode();
}

void VulkanRenderer::InvalidateRegion(u64 gpu_va, u64 size) {
    for (auto& [key, t] : textures_)
        if (t->gpu_va < gpu_va + size && gpu_va < t->gpu_va + t->bytes)
            t->dirty = true;
    for (auto& [addr, w] : watched_)
        if (addr < gpu_va + size && gpu_va < addr + w.size) {
            ForgetCode();
            break;
        }
}

bool VulkanRenderer::GeometryEmits(u64 addr) {
    auto [it, fresh] = geometry_emits_.try_emplace(addr, false);
    if (!fresh)
        return it->second;
    std::vector<u8> buf(0x10000);
    size_t got = G().ReadGpuPartial(addr, buf.data(), buf.size());
    if (got < 0x60)
        return it->second = true;
    const size_t size = shader::ProgramSize(buf.data(), got);
    bool emits = false;
    for (size_t off = 0x50 + 8; off + 8 <= size; off += 8) {
        if (((off - 0x50) % 32) == 0)
            continue; // a scheduling word
        u64 insn;
        std::memcpy(&insn, buf.data() + off, 8);
        const shader::Op op = shader::Decode(insn);
        emits |= op == shader::Op::OUT_reg || op == shader::Op::OUT_cbuf || op == shader::Op::OUT_imm;
    }
    return it->second = emits;
}

VulkanRenderer::Shader* VulkanRenderer::BuildShader(shader::Stage stage, const u8* code, size_t size, const shader::TranslateOptions* opt,
                                                    u64 variant, const DrawState& m) {
    u64 hash = Hash64(code, size) ^ (u64(stage) << 60);
    if (opt && opt->cbuf1)
        hash ^= Hash64(opt->cbuf1, opt->cbuf1_size) * 0x9E3779B97F4A7C15ull;
    const u64 key = hash ^ (variant * 0xC2B2AE3D27D4EB4Full);
    auto& slot = shaders_[key];
    if (slot)
        return slot.get();
    slot = std::make_unique<Shader>();
    Shader& s = *slot;
    s.hash = key;
    shader::TranslateOptions o = opt ? *opt : shader::TranslateOptions{};
    s.info = shader::Translate(stage, code, size, o);
    if (s.info.ok && s.info.uses_loop) { // (no implicit derivatives inside loops)
        o.force_lod0 = true;
        s.info = shader::Translate(stage, code, size, o);
    }
    if (!s.info.ok) {
        LOG_ERROR("Vulkan", "shader {:016x}: translation failed: {}", hash, s.info.error);
        return &s;
    }
    for (auto& u : s.info.unimplemented)
        if (Once("unimpl" + u))
            LOG_WARN("Vulkan", "shader {:016x}: not translated: {}", hash, u);
    std::string hlsl = std::move(s.info.hlsl);
    s.info.hlsl.clear();
    if (stage == shader::Stage::Vertex) { // integer attributes: the input's type has to be the buffer format's
        for (u32 i = 0; i < 32; i++) {
            if (!(s.info.attrib_in_mask & (1u << i)))
                continue;
            const u32 kind = (variant >> (i * 3)) & 7;
            if (!kind)
                continue;
            const bool is_signed = kind == 2 || kind == 4;
            Replace(hlsl, fmt::format("    float4 a{} : ATTR{};", i, i), fmt::format("    {} a{} : ATTR{};", is_signed ? "int4" : "uint4", i, i));
            if (kind == 3 || kind == 4)
                Replace(hlsl, fmt::format("    vin{} = asuint(input.a{});", i, i), fmt::format("    vin{} = asuint(float4(input.a{}));", i, i));
            if (kind == 5) {
                Replace(hlsl, fmt::format("    vin{} = asuint(input.a{});", i, i), fmt::format("    vin{} = asuint(Snorm1010102(input.a{}));", i, i));
                if (hlsl.find("float4 Snorm1010102") == std::string::npos)
                    Replace(hlsl, "struct VSIn {",
                            "float4 Snorm1010102(uint4 v) {\n"
                            "    const int4 s = int4(v << uint4(22u, 22u, 22u, 30u)) >> int4(22, 22, 22, 30);\n"
                            "    return max(float4(s) / float4(511.0f, 511.0f, 511.0f, 1.0f), -1.0f);\n}\nstruct VSIn {");
            }
        }
    }
    (void)m;
    std::vector<u32> words;
    std::string err;
    const auto t0 = std::chrono::steady_clock::now();
    u32 doubles = 0;
    if (!dxbc::CompileHlslToSpirv(hlsl, stage == shader::Stage::Vertex ? dxbc::Stage::Vertex : dxbc::Stage::Pixel, words, err, &s.bindings, &doubles)) {
        LOG_ERROR("Vulkan", "shader {:016x} ({}): SPIR-V generation failed: {}", hash, stage == shader::Stage::Vertex ? "vertex" : "pixel", err);
        return &s;
    }
    if (doubles) // (see WithoutDoubles in gpu/dxbc/spirv.cpp)
        LOG_WARN("Vulkan", "shader {:016x}: {} double precision lines give zero", hash, doubles);
    if (std::getenv("MUA3_VK_DUMP")) { // test aid: every shader's HLSL and SPIR-V into vk_dump/ (for spirv-val on a PC)
        std::error_code ec;
        fs::create_directories("vk_dump", ec);
        const std::string base = fmt::format("vk_dump/{:016x}.{}", key, stage == shader::Stage::Vertex ? "vs" : "ps");
        common::WriteFile(base + ".hlsl", {reinterpret_cast<const u8*>(hlsl.data()), hlsl.size()});
        common::WriteFile(base + ".spv", {reinterpret_cast<const u8*>(words.data()), words.size() * 4});
    }
    // One entry per binding (a texture's two samplers can share a register).
    std::sort(s.bindings.begin(), s.bindings.end(), [](auto& a, auto& b) { return a.binding < b.binding; });
    s.bindings.erase(std::unique(s.bindings.begin(), s.bindings.end(), [](auto& a, auto& b) { return a.binding == b.binding; }), s.bindings.end());
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = words.size() * 4;
    mi.pCode = words.data();
    if (vkCreateShaderModule(dev_, &mi, nullptr, &s.module) != VK_SUCCESS) {
        LOG_ERROR("Vulkan", "shader {:016x}: the driver refused the module", hash);
        return &s;
    }
    std::vector<VkDescriptorSetLayoutBinding> lb;
    for (auto& b : s.bindings) {
        VkDescriptorSetLayoutBinding l{};
        l.binding = b.binding;
        l.descriptorCount = 1;
        l.stageFlags = stage == shader::Stage::Vertex ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
        switch (b.kind) {
        case dxbc::SpirvBinding::UniformBuffer: l.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; break;
        case dxbc::SpirvBinding::Texture: l.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; break;
        case dxbc::SpirvBinding::TexelBuffer: l.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER; break;
        case dxbc::SpirvBinding::Sampler: l.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; break;
        default: l.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; break;
        }
        lb.push_back(l);
    }
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = u32(lb.size());
    li.pBindings = lb.data();
    vkCreateDescriptorSetLayout(dev_, &li, nullptr, &s.layout);
    s.ok = true;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (shaders_.size() <= 20 || shaders_.size() % 100 == 0)
        LOG_INFO("Vulkan", "shader {:016x} ({}): {} KB of HLSL -> {} KB of SPIR-V in {:.1f} ms ({} shaders so far)", hash,
                 stage == shader::Stage::Vertex ? "vertex" : "pixel", hlsl.size() >> 10, (words.size() * 4) >> 10, ms, shaders_.size());
    return &s;
}

VulkanRenderer::Shader* VulkanRenderer::LoadShader(shader::Stage stage, u64 addr, const DrawState& m) {
    u64 variant = 0;
    if (stage == shader::Stage::Vertex) { // the attributes' integer kinds (three bits each)
        for (u32 i = 0; i < 21; i++) {
            const u32 f = m.attrib[i], b = f & 0x1F;
            u32 kind = 0;
            const VkFormat vf = AttribFormat(f, kind);
            const bool stream_on = b < 16 && m.streams[b].enabled;
            if ((f & 0x40) || vf == VK_FORMAT_UNDEFINED || !stream_on)
                kind = 0;
            variant |= u64(kind) << (i * 3);
        }
    }
    const u64 key = addr ^ (u64(stage) << 60) ^ (variant * 0x9E3779B97F4A7C15ull);
    if (auto it = shader_by_addr_.find(key); it != shader_by_addr_.end())
        return it->second;
    std::vector<u8> buf(0x10000);
    size_t got = G().ReadGpuPartial(addr, buf.data(), buf.size());
    if (got < 0x60)
        return nullptr;
    got = shader::ProgramSize(buf.data(), got);
    // Watch the code: an address cache entry is only good while the program there is the same.
    if (const u64 cpu = G().As().Translate(addr)) {
        G().Mem().TrackWrites(cpu, got, 3);
        G().ReadGpuPartial(addr, buf.data(), got);
        watched_[addr] = {cpu, got, Hash64(buf.data(), got)};
    }
    shader::TranslateOptions opt;
    std::vector<u8> c1;
    if (shader::UsesBrx(buf.data(), got)) { // jump tables are in the stage's constant buffer 1
        const ConstBufferBinding& b = m.cb[stage == shader::Stage::Vertex ? kCbVertex : kCbFragment][1];
        if (b.enabled && b.size) {
            c1.resize(std::min<u32>(b.size, 0x10000));
            G().ReadGpu(b.address, c1.data(), c1.size());
            opt.cbuf1 = c1.data();
            opt.cbuf1_size = u32(c1.size());
        }
    }
    Shader* s = BuildShader(stage, buf.data(), got, opt.cbuf1 ? &opt : nullptr, variant, m);
    shader_by_addr_[key] = s;
    return s;
}

// ================================================================ textures
VkImageView VulkanRenderer::DummyView(shader::TexDim dim, bool array) {
    const u32 key = u32(dim) * 2 + (array ? 1 : 0);
    if (auto it = dummy_views_.find(key); it != dummy_views_.end())
        return it->second;
    BeginFrame();
    auto make = [&](Image& img, VkImageType type, u32 d, u32 layers, VkImageCreateFlags flags, VkImageViewType vt) {
        if (img.image)
            return;
        MakeImage(img, type, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, d, layers, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, flags, vt,
                  VK_IMAGE_ASPECT_COLOR_BIT);
        VkCommandBuffer up = Cur().upload;
        Transition(up, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearColorValue grey{{0.5f, 0.5f, 0.5f, 1.0f}};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
        vkCmdClearColorImage(up, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &grey, 1, &range);
        Transition(up, img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    };
    VkImageView v = VK_NULL_HANDLE;
    if (dim == shader::TexDim::Tex3D) {
        make(dummy_3d_, VK_IMAGE_TYPE_3D, 1, 1, 0, VK_IMAGE_VIEW_TYPE_3D);
        v = dummy_3d_.view;
    } else if (dim == shader::TexDim::Cube) {
        make(dummy_cube_, VK_IMAGE_TYPE_2D, 1, 6, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, VK_IMAGE_VIEW_TYPE_CUBE);
        v = array ? MakeView(dummy_cube_, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, VK_IMAGE_ASPECT_COLOR_BIT) : dummy_cube_.view;
    } else {
        make(dummy_2d_, VK_IMAGE_TYPE_2D, 1, 1, 0, VK_IMAGE_VIEW_TYPE_2D);
        // (1D uses are given the 2D picture's type only when the driver allows; 1D textures are rare here)
        v = array ? MakeView(dummy_2d_, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_ASPECT_COLOR_BIT) : dummy_2d_.view;
    }
    dummy_views_[key] = v;
    return v;
}

void VulkanRenderer::DecodeTexture(Texture& t, const u32* words, const shader::TextureUse& use) {
    const Tic tic{words};
    t.ok = false;
    t.dirty = false;
    const u32 type = tic.Type();
    const TexFormatInfo fi = TicFormat(tic.Format(), tic.RType(), tic.Srgb());
    VkFormat vf = fi.astc ? AstcFormat(fi.block_w, fi.block_h, fi.dxgi == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) : ToVk(fi.dxgi);
    const u32 bpb = fi.bytes_per_block;
    auto fail = [&](const char* why) {
        if (Once(fmt::format("tex{}{:#x}{}", why, tic.Format(), type)))
            LOG_WARN("Vulkan", "texture at {:#x} not shown ({}): format {:#x}, type {}, {}x{}x{}", tic.Address(), why, tic.Format(), type,
                     tic.Width(), tic.Height(), tic.Depth());
    };
    if (fi.depth) // (a depth texture that is no render target: the same bits as one red channel)
        vf = tic.Format() == 0x2F ? VK_FORMAT_R32_SFLOAT : tic.Format() == 0x3A ? VK_FORMAT_R16_UNORM : VK_FORMAT_UNDEFINED;
    if (vf == VK_FORMAT_UNDEFINED || bpb == 12 || type == 6 || tic.IsBuffer())
        return fail("format or kind not handled yet");
    if ((fi.astc && !display_.Features().textureCompressionASTC_LDR) ||
        (fi.block_w == 4 && !fi.astc && !display_.Features().textureCompressionBC))
        return fail("compressed format the GPU lacks");
    const bool one_d = type == 0 || type == 4, three_d = type == 2, cube = type == 3 || type == 8;
    const u32 width = tic.Width(), height = one_d ? 1 : tic.Height(), depth = three_d ? tic.Depth() : 1;
    const u32 layers = type == 3 ? 6 : (type == 4 || type == 5) ? tic.Depth() : type == 8 ? tic.Depth() * 6 : 1;
    const u32 mips = type == 7 ? 1 : std::min<u32>(tic.MaxMip() + 1, 16);
    const bool block_linear = tic.HeaderVersion() >= 3;
    // The view the shader's declaration needs has to exist for this texture.
    VkImageViewType vt;
    switch (use.dim) {
    case shader::TexDim::Tex1D: vt = use.array ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D; break;
    case shader::TexDim::Tex3D: vt = VK_IMAGE_VIEW_TYPE_3D; break;
    case shader::TexDim::Cube: vt = use.array ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE; break;
    default: vt = use.array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D; break;
    }
    const bool fits = (use.dim == shader::TexDim::Tex1D) == one_d && (use.dim == shader::TexDim::Tex3D) == three_d &&
                      (use.dim != shader::TexDim::Cube || cube);
    if (!fits)
        return fail("used as another kind of texture");
    struct Level {
        u32 w, h, d, bw, bh, bhl, bdl;
        u64 offset, size;
    };
    std::vector<Level> levels;
    u64 layer_size = 0;
    const u32 pitch = tic.Pitch();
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
        l.size = block_linear ? BlockLinearSize(l.bw, l.bh, l.d, bpb, l.bhl, l.bdl) : u64(pitch) * l.bh * l.d;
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
    const VkImageCreateFlags flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    if (!MakeImage(t.img, one_d ? VK_IMAGE_TYPE_1D : three_d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, vf, width, height, depth, layers, mips,
                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, flags, vt, VK_IMAGE_ASPECT_COLOR_BIT))
        return fail("the driver refused the image");
    t.view_type = vt;
    VkCommandBuffer up = Cur().upload;
    Transition(up, t.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    std::vector<VkBufferImageCopy> regions;
    VkBuffer sb = VK_NULL_HANDLE;
    u64 linear_total = 0;
    for (auto& l : levels)
        linear_total += u64(l.bw) * bpb * l.bh * l.d;
    u64 so = 0;
    u8* dst = Stage(linear_total * layers, sb, so);
    u64 at = 0;
    for (u32 layer = 0; layer < layers; layer++) {
        for (u32 mip = 0; mip < mips; mip++) {
            const Level& l = levels[mip];
            const u8* s = src + u64(layer) * layer_size + l.offset;
            u8* d = dst + at;
            const u32 row = l.bw * bpb;
            if (block_linear) {
                Deswizzle(s, d, l.bw, l.bh, l.d, bpb, l.bhl, l.bdl, row);
            } else {
                for (u32 y = 0; y < l.bh * l.d; y++)
                    std::memcpy(d + u64(y) * row, s + u64(y) * pitch, std::min<u32>(row, pitch));
            }
            if (g_decoded_level_hook && bpb == 16 && !fi.astc && l.d == 1 && (type == 1 || type == 7))
                g_decoded_level_hook(const_cast<u8*>(s), d, l.bw, l.bh, block_linear, l.bhl, pitch);
            VkBufferImageCopy r{};
            r.bufferOffset = so + at;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1};
            r.imageExtent = {l.w, l.h, l.d};
            regions.push_back(r);
            at += u64(row) * l.bh * l.d;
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
    } else {
        for (auto& [cpu, n] : slot->ranges)
            slot->dirty |= G().Mem().ConsumeDirty(cpu, n, 0);
        if (slot->dirty)
            DecodeTexture(*slot, tic, use);
    }
    slot->last_use = frame_counter_;
    return slot.get();
}

VkSampler VulkanRenderer::GetSampler(const u32* tsc, bool shadow) {
    const u64 key = Hash64(tsc, 32) ^ (shadow ? 0x5AD0ull << 40 : 0);
    if (auto it = samplers_.find(key); it != samplers_.end())
        return it->second;
    auto wrap = [](u32 m) {
        switch (m) {
        case 0: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 3:
        case 6: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case 5:
        case 7: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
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
    }
    si.mipLodBias = std::clamp(float(s32(((tsc[1] >> 12) & 0x1FFF) << 19) >> 19) / 256.0f, -limits_.maxSamplerLodBias, limits_.maxSamplerLodBias);
    si.minLod = float(tsc[2] & 0xFFF) / 256.0f;
    si.maxLod = mip == 1 ? 0.0f : float((tsc[2] >> 12) & 0xFFF) / 256.0f;
    if (shadow) {
        si.compareEnable = VK_TRUE;
        si.compareOp = CompareOp(((tsc[0] >> 10) & 7) + 1);
    }
    // (border colours: the nearest of the fixed ones)
    float border[4];
    std::memcpy(border, &tsc[4], 16);
    si.borderColor = border[3] < 0.5f ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                     : border[0] > 0.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    VkSampler s = VK_NULL_HANDLE;
    vkCreateSampler(dev_, &si, nullptr, &s);
    samplers_[key] = s;
    return s;
}

// ================================================================ one stage's resources for a draw
VkDescriptorSet VulkanRenderer::BindStage(Shader& s, u32 cb_stage, const DrawState& m, const float viewport[4]) {
    if (s.bindings.empty())
        return VK_NULL_HANDLE;
    Frame& f = Cur();
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = f.descriptors;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &s.layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(dev_, &ai, &set) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    const u64 align = std::max<u64>(256, std::max(limits_.minUniformBufferOffsetAlignment, limits_.minStorageBufferOffsetAlignment));

    // The stage's own copy of the driver constants.
    u32 drv[kDriverBytes / 4]{};
    std::memcpy(&drv[0], viewport, 16);
    for (u32 i = 0; i < 32; i++)
        drv[4 + i * 4] = m.attrib[i];
    drv[324] = m.draw.instance, drv[325] = m.alpha_func, drv[326] = m.alpha_ref, drv[327] = m.alpha_test ? 1u : 0u;

    std::vector<VkDescriptorBufferInfo> buffers(s.bindings.size());
    std::vector<VkDescriptorImageInfo> images(s.bindings.size());
    std::vector<VkWriteDescriptorSet> writes;
    // A constant buffer's bytes are uploaded once per stage, for the block and for its raw view alike.
    struct Uploaded {
        u64 offset = 0;
        u32 size = 0;
        bool done = false;
    } cbs[18];
    auto upload_cb = [&](u32 i) -> Uploaded& {
        Uploaded& u = cbs[i];
        if (u.done)
            return u;
        u.done = true;
        const ConstBufferBinding& b = m.cb[cb_stage][i];
        if (!b.enabled || !b.size)
            return u;
        const bool dyn = (s.info.cbuf_dyn_mask >> i) & 1;
        const u32 need = dyn ? 65536u : s.info.cbuf_rows[i] * 16u;
        const u32 size = u32(common::AlignUp(std::max(std::min({b.size, 65536u, need}), 16u), 16));
        u64 off;
        if (!Alloc(f.uniform, size, align, off))
            return u;
        if (const u8* src = G().GpuPtr(b.address, size))
            std::memcpy(f.uniform.map + off, src, size);
        else if (!G().ReadGpu(b.address, f.uniform.map + off, size))
            std::memset(f.uniform.map + off, 0, size);
        u.offset = off, u.size = size;
        return u;
    };
    // Textures first: their swizzles go into the driver constants.
    for (size_t k = 0; k < s.bindings.size(); k++) {
        const auto& b = s.bindings[k];
        if (b.kind != dxbc::SpirvBinding::Texture && b.kind != dxbc::SpirvBinding::Sampler)
            continue;
        const shader::TextureUse* use = nullptr;
        for (auto& t : s.info.textures)
            if ((b.kind == dxbc::SpirvBinding::Texture ? t.slot : t.sampler) == b.reg) {
                use = &t;
                if (b.kind == dxbc::SpirvBinding::Texture || t.shadow)
                    break; // (a shared sampler register: the comparison one if any texture needs it)
            }
        VkDescriptorImageInfo& ii = images[k];
        ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        u32 tic[8]{}, tsc[8]{};
        bool have = false;
        if (use) {
            u32 handle = 0;
            const ConstBufferBinding& hb = m.cb[cb_stage][kTextureHandleCb];
            if (hb.enabled && G().ReadGpu(hb.address + use->cbuf_offset, &handle, 4))
                have = G().ReadGpu(m.tic_base + u64(handle & 0xFFFFF) * 32, tic, 32) &&
                       G().ReadGpu(m.tsc_base + u64((handle >> 20) & 0xFFF) * 32, tsc, 32);
        }
        if (b.kind == dxbc::SpirvBinding::Sampler) {
            ii.sampler = have ? GetSampler(tsc, use->shadow) : dummy_sampler_;
            writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &ii, nullptr, nullptr});
            continue;
        }
        ii.imageView = use ? DummyView(use->dim, use->array) : DummyView(shader::TexDim::Tex2D, false);
        u32 swizzle = 0xB1A;
        if (have) {
            const Tic t{tic};
            Surface* surf = use->dim == shader::TexDim::Tex2D && !use->array ? FindSurfaceByGpu(t.Address()) : nullptr;
            if (surf) { // a render target sampled as a texture: its own image
                bool bound = surf == pass_depth_;
                for (u32 i = 0; i < pass_count_; i++)
                    bound |= pass_color_[i] == surf;
                if (!bound && surf->img.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    ii.imageView = surf->depth ? surf->sample_view : surf->img.view;
                    swizzle = surf->depth ? 0xB1A : t.Swizzle();
                }
            } else if (Texture* tex = GetTexture(tic, *use); tex && tex->ok) {
                ii.imageView = tex->img.view;
                swizzle = t.Swizzle();
            }
        }
        if (b.reg < 32)
            drv[196 + b.reg * 4] = swizzle;
        writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii, nullptr, nullptr});
    }
    for (size_t k = 0; k < s.bindings.size(); k++) {
        const auto& b = s.bindings[k];
        VkDescriptorBufferInfo& bi = buffers[k];
        bi.buffer = zero_buffer_.buffer;
        bi.range = 65536;
        if (b.kind == dxbc::SpirvBinding::UniformBuffer) {
            if (b.reg == kDriverCb) {
                u64 off;
                if (Alloc(f.uniform, kDriverBytes, align, off)) {
                    std::memcpy(f.uniform.map + off, drv, kDriverBytes);
                    bi = {f.uniform.buffer, off, kDriverBytes};
                }
            } else if (b.reg < 18) {
                if (const Uploaded& u = upload_cb(b.reg); u.size)
                    bi = {f.uniform.buffer, u.offset, u.size};
            }
            writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bi, nullptr});
        } else if (b.kind == dxbc::SpirvBinding::ReadBuffer || b.kind == dxbc::SpirvBinding::WriteBuffer) {
            if (b.kind == dxbc::SpirvBinding::ReadBuffer && b.reg >= 32 && b.reg < 50)
                if (const Uploaded& u = upload_cb(b.reg - 32); u.size)
                    bi = {f.uniform.buffer, u.offset, u.size};
            writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi, nullptr});
        } else if (b.kind == dxbc::SpirvBinding::TexelBuffer) {
            writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, nullptr, nullptr,
                              &dummy_buffer_view_});
        }
    }
    vkUpdateDescriptorSets(dev_, u32(writes.size()), writes.data(), 0, nullptr);
    return set;
}

// ================================================================ pipelines
VulkanRenderer::Pipeline* VulkanRenderer::GetPipeline(Shader* vs, Shader* ps, const DrawState& m, VkPrimitiveTopology topology, bool restart,
                                                      u64 vertex_key, const std::vector<VkVertexInputBindingDescription>& vb,
                                                      const std::vector<VkVertexInputAttributeDescription>& va, u32 color_count,
                                                      const VkFormat* color_formats, VkFormat depth_format) {
    // What is baked into a pipeline: shaders, vertex layout, topology class, blending and the target formats.
    // The rest (depth, stencil, culling, bias, viewport) is dynamic state.
    struct Key {
        u64 vs, ps, vertex;
        u32 topology, color_count;
        VkFormat formats[9];
        struct {
            u32 enable, mask, eq_rgb, src_rgb, dst_rgb, eq_a, src_a, dst_a;
        } blend[8];
    } key{};
    key.vs = vs->hash, key.ps = ps ? ps->hash : 0, key.vertex = vertex_key;
    key.topology = u32(topology) | (restart ? 0x100 : 0);
    key.color_count = color_count;
    for (u32 i = 0; i < color_count; i++) {
        key.formats[i] = color_formats[i];
        key.blend[i] = {m.blend_enable[i], m.color_mask[i], m.blend[i].eq_rgb, m.blend[i].src_rgb, m.blend[i].dst_rgb,
                        m.blend[i].eq_a,   m.blend[i].src_a, m.blend[i].dst_a};
        if (!m.blend_enable[i])
            key.blend[i] = {0, m.color_mask[i]};
    }
    key.formats[8] = depth_format;
    const u64 h = Hash64(&key, sizeof(key));
    auto [it, fresh] = pipelines_.try_emplace(h);
    if (!fresh)
        return it->second.pipeline ? &it->second : nullptr;
    Pipeline& p = it->second;
    const auto t0 = std::chrono::steady_clock::now();
    const VkDescriptorSetLayout sets[2] = {vs->layout ? vs->layout : empty_layout_, ps && ps->layout ? ps->layout : empty_layout_};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 2;
    pli.pSetLayouts = sets;
    vkCreatePipelineLayout(dev_, &pli, nullptr, &p.layout);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs->module, "main", nullptr};
    if (ps)
        stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ps->module, "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = u32(vb.size());
    vi.pVertexBindingDescriptions = vb.data();
    vi.vertexAttributeDescriptionCount = u32(va.size());
    vi.pVertexAttributeDescriptions = va.data();
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = topology;
    ia.primitiveRestartEnable = restart;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.maxDepthBounds = 1.0f;
    VkPipelineColorBlendAttachmentState att[8]{};
    for (u32 i = 0; i < color_count; i++) {
        const u32 k = display_.Features().independentBlend ? i : 0;
        att[i].colorWriteMask = m.color_mask[k] & 0xF;
        att[i].blendEnable = m.blend_enable[k];
        att[i].colorBlendOp = BlendOp(m.blend[k].eq_rgb);
        att[i].alphaBlendOp = BlendOp(m.blend[k].eq_a);
        att[i].srcColorBlendFactor = BlendFactor(m.blend[k].src_rgb, false);
        att[i].dstColorBlendFactor = BlendFactor(m.blend[k].dst_rgb, false);
        att[i].srcAlphaBlendFactor = BlendFactor(m.blend[k].src_a, true);
        att[i].dstAlphaBlendFactor = BlendFactor(m.blend[k].dst_a, true);
    }
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = color_count;
    cb.pAttachments = att;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                  VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                  VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
                                  VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
                                  VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = u32(std::size(dyn));
    dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = color_count;
    ri.pColorAttachmentFormats = color_formats;
    ri.depthAttachmentFormat = depth_format;
    ri.stencilAttachmentFormat = depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ? depth_format : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.pNext = &ri;
    gi.stageCount = ps ? 2 : 1;
    gi.pStages = stages;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &ds;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &dy;
    gi.layout = p.layout;
    const VkResult r = vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gi, nullptr, &p.pipeline);
    const double msec = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (r != VK_SUCCESS) {
        p.pipeline = VK_NULL_HANDLE;
        LOG_ERROR("Vulkan", "pipeline for shaders {:016x} / {:016x} failed ({})", key.vs, key.ps, int(r));
        return nullptr;
    }
    if (pipelines_.size() <= 20 || pipelines_.size() % 100 == 0 || msec > 100)
        LOG_INFO("Vulkan", "pipeline {} built in {:.1f} ms (shaders {:016x} / {:016x})", pipelines_.size(), msec, key.vs, key.ps);
    return &p;
}

// ================================================================ draw
void VulkanRenderer::Draw() {
    const DrawState& m = G().State();
    auto skip = [&](const char* why) {
        skipped_draws_++;
        if (Once(std::string("skip") + why))
            LOG_WARN("Vulkan", "draws skipped: {}", why);
    };
    DrawCall call = m.draw; // (a copy: indirect arguments are filled in here)
    if (call.indirect_args) { // DrawArraysIndirect: count, instances, first vertex, base instance
        u32 a[4]{};
        if (!G().ReadGpu(call.indirect_args, a, 16) || !a[0] || !a[1])
            return;
        call.first = a[2];
        call.count = a[0];
    }
    const DrawCall& dr = call;
    if (!m.program[kStageVertex])
        return skip("no vertex program");
    if (m.program[kStageGeometry] && !GeometryEmits(m.program[kStageGeometry])) {
        EmulateCullingGs(m); // (the game's culling pass: draws nothing itself)
        return;
    }
    Shader* vs = LoadShader(shader::Stage::Vertex, m.program[kStageVertex], m);
    Shader* ps = m.program[kStageFragment] ? LoadShader(shader::Stage::Fragment, m.program[kStageFragment], m) : nullptr;
    if (!vs || !vs->ok)
        return skip("vertex shader not usable");
    if (m.program[kStageFragment] && (!ps || !ps->ok))
        return skip("pixel shader not usable");
    BeginFrame();
    Frame& f = Cur();

    // ---- targets
    Surface* color[8]{};
    u32 color_count = 0;
    for (u32 i = 0; i < m.rt_count && i < 8; i++) {
        if (m.color[i].format)
            color[i] = GetSurface(m.color[i].addr, m.color[i].width, m.color[i].height, m.color[i].format, m.color[i].tile, false);
        if (color[i])
            color_count = i + 1;
    }
    Surface* depth = m.depth.enabled ? GetSurface(m.depth.addr, m.depth.width, m.depth.height, m.depth.format, 0, true) : nullptr;
    if (!color_count && !depth)
        return skip("no render target");
    for (u32 i = 0; i < color_count; i++)
        if (!color[i])
            return skip("a gap in the colour targets"); // (rare: needs an attachment-less slot)
    bool same = in_pass_ && pass_count_ == color_count && pass_depth_ == depth;
    for (u32 i = 0; same && i < color_count; i++)
        same = pass_color_[i] == color[i];

    // ---- a render target sampled as a texture has to be readable before the pass begins
    auto prepare_sampled = [&](Shader* s, u32 cb_stage) {
        if (!s)
            return;
        for (auto& t : s->info.textures) {
            if (t.dim != shader::TexDim::Tex2D || t.array)
                continue;
            u32 handle = 0, tic[8];
            const ConstBufferBinding& hb = m.cb[cb_stage][kTextureHandleCb];
            if (!hb.enabled || !G().ReadGpu(hb.address + t.cbuf_offset, &handle, 4) ||
                !G().ReadGpu(m.tic_base + u64(handle & 0xFFFFF) * 32, tic, 32))
                continue;
            Surface* surf = FindSurfaceByGpu(Tic{tic}.Address());
            if (!surf)
                continue;
            bool target = surf == depth;
            for (u32 i = 0; i < color_count; i++)
                target |= color[i] == surf;
            if (target || surf->img.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                continue; // (a target of this very draw reads as a placeholder for now)
            EndPass();
            same = false;
            Transition(f.draw, surf->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    };
    prepare_sampled(vs, kCbVertex);
    prepare_sampled(ps, kCbFragment);

    // ---- topology and indices
    VkPrimitiveTopology topology;
    bool convert = false;
    switch (dr.topology) {
    case 0: topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
    case 1: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
    case 2: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, convert = true; break;
    case 3: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
    case 4: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
    case 5: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
    case 6:
    case 7:
    case 8:
    case 9: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, convert = true; break;
    default: return skip("topology not handled");
    }
    if (!dr.count)
        return;
    // The source indices (the guest's, or first + i), then the host's list.
    std::vector<u32> src;
    u32 min_v = 0, max_v = 0;
    u32 isize = m.index_format == 0 ? 1 : m.index_format == 1 ? 2 : 4;
    std::vector<u8> raw_indices;
    if (dr.indexed) {
        u64 ia = m.index_addr + u64(dr.first) * isize;
        if (isize == 4) // a culling list: its indices are where the culled draw had them
            if (auto it = cull_src_.find(ia); it != cull_src_.end() && it->second.count == dr.count)
                ia = it->second.addr, isize = it->second.index_size;
        raw_indices.resize(size_t(dr.count) * isize);
        if (!G().ReadGpu(ia, raw_indices.data(), raw_indices.size()))
            return skip("index data not readable");
        min_v = ~0u;
        const u32 cut = isize == 1 ? 0xFFu : isize == 2 ? 0xFFFFu : 0xFFFFFFFFu;
        src.resize(dr.count);
        for (u32 i = 0; i < dr.count; i++) {
            u32 v = 0;
            std::memcpy(&v, raw_indices.data() + size_t(i) * isize, isize);
            src[i] = v;
            if (v != cut || isize == 1)
                min_v = std::min(min_v, v), max_v = std::max(max_v, v);
        }
        if (min_v == ~0u)
            return;
        if (max_v - min_v > 4000000)
            return skip("index range too large");
    }
    std::vector<u32> out;
    auto at = [&](u32 i) { return dr.indexed ? src[i] : i; }; // (non-indexed: relative to the first vertex)
    if (convert) {
        const u32 n = dr.count;
        if (dr.topology == 2) {
            for (u32 i = 0; i < n; i++)
                out.push_back(at(i));
            out.push_back(at(0));
        } else if (dr.topology == 6 || dr.topology == 9) {
            for (u32 i = 2; i < n; i++)
                out.insert(out.end(), {at(0), at(i - 1), at(i)});
        } else if (dr.topology == 7) {
            for (u32 i = 0; i + 3 < n; i += 4)
                out.insert(out.end(), {at(i), at(i + 1), at(i + 2), at(i), at(i + 2), at(i + 3)});
        } else {
            for (u32 i = 0; i + 3 < n; i += 2)
                out.insert(out.end(), {at(i), at(i + 1), at(i + 3), at(i), at(i + 3), at(i + 2)});
        }
        if (out.empty())
            return;
    }
    const bool use_indices = dr.indexed || convert;
    const bool restart = dr.indexed && !convert && (dr.topology == 3 || dr.topology == 5);
    u64 index_offset = 0;
    u32 index_count = dr.count;
    VkIndexType index_type = VK_INDEX_TYPE_UINT16;
    if (convert) {
        index_count = u32(out.size());
        index_type = VK_INDEX_TYPE_UINT32;
        if (!Alloc(f.vertex, out.size() * 4, 4, index_offset))
            return skip("vertex ring full");
        std::memcpy(f.vertex.map + index_offset, out.data(), out.size() * 4);
    } else if (dr.indexed) {
        if (isize == 1) { // widened: Vulkan's core has no 8-bit indices
            if (!Alloc(f.vertex, size_t(dr.count) * 2, 4, index_offset))
                return skip("vertex ring full");
            u16* d = reinterpret_cast<u16*>(f.vertex.map + index_offset);
            for (u32 i = 0; i < dr.count; i++)
                d[i] = u16(raw_indices[i]);
        } else {
            index_type = isize == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            if (!Alloc(f.vertex, raw_indices.size(), 4, index_offset))
                return skip("vertex ring full");
            std::memcpy(f.vertex.map + index_offset, raw_indices.data(), raw_indices.size());
        }
    }

    // ---- vertex layout and data. Indexed draws see the buffer from its first vertex (the shader's vertex number is
    // the index itself, as in Direct3D); non-indexed ones start at dr.first.
    std::vector<VkVertexInputBindingDescription> vb;
    std::vector<VkVertexInputAttributeDescription> va;
    VkBuffer vbuf[17]{};
    VkDeviceSize voff[17]{};
    bool vused[17]{};
    bool need_default = false;
    for (u32 i = 0; i < 32; i++) {
        if (!(vs->info.attrib_in_mask & (1u << i)))
            continue;
        const u32 fr = m.attrib[i], b = fr & 0x1F;
        u32 kind = 0;
        const VkFormat vf = AttribFormat(fr, kind);
        const bool stream_on = b < 16 && m.streams[b].enabled;
        if ((fr & 0x40) || vf == VK_FORMAT_UNDEFINED || !stream_on) {
            va.push_back({i, kDefaultAttribBinding, VK_FORMAT_R32G32B32A32_SFLOAT, 0});
            need_default = true;
        } else {
            va.push_back({i, b, vf, (fr >> 7) & 0x3FFF});
            vused[b] = true;
        }
    }
    for (u32 b = 0; b < 16; b++) {
        if (!vused[b])
            continue;
        const VertexStreamState& st = m.streams[b];
        vb.push_back({b, st.stride, st.divisor ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
        u64 begin, end;
        if (st.divisor) {
            begin = st.addr + u64(st.stride) * (dr.instance / st.divisor);
            end = std::min<u64>(st.limit + 1, begin + st.stride + 64);
        } else if (dr.indexed) {
            begin = st.addr;
            end = std::min<u64>(st.limit + 1, st.addr + u64(max_v + 1) * st.stride + 64);
        } else {
            begin = st.addr + u64(dr.first) * st.stride;
            end = std::min<u64>(st.limit + 1, begin + u64(dr.count) * st.stride + 64);
        }
        if (end <= begin)
            end = begin + 16;
        const u64 size = end - begin;
        u64 off;
        if (!Alloc(f.vertex, size + 64, 16, off))
            return skip("vertex ring full");
        const size_t got = G().ReadGpuPartial(begin, f.vertex.map + off, size);
        std::memset(f.vertex.map + off + got, 0, size + 64 - got);
        vbuf[b] = f.vertex.buffer;
        voff[b] = off;
    }
    if (need_default)
        vb.push_back({kDefaultAttribBinding, 0, VK_VERTEX_INPUT_RATE_VERTEX});
    const u64 vertex_key = Hash64(vb.data(), vb.size() * sizeof(vb[0])) ^ (Hash64(va.data(), va.size() * sizeof(va[0])) * 31);

    // ---- pipeline
    VkFormat formats[8]{};
    for (u32 i = 0; i < color_count; i++)
        formats[i] = color[i]->img.format;
    Pipeline* pipe = GetPipeline(vs, ps, m, topology, restart, vertex_key, vb, va, color_count, formats, depth ? depth->img.format : VK_FORMAT_UNDEFINED);
    if (!pipe)
        return skip("pipeline not built");

    // ---- viewport, as the Direct3D renderer computes it; the shader does the flip and the depth range
    const float sx = std::fabs(m.vp_scale[0]), sy = std::fabs(m.vp_scale[1]);
    const float flip = m.vp_scale[1] > 0 ? -1.0f : 1.0f;
    const float drv_viewport[4] = {flip, m.vp_scale[2], m.vp_translate[2], 1.0f};

    // ---- descriptors (may upload textures: before the pass begins)
    const VkDescriptorSet sets[2] = {BindStage(*vs, kCbVertex, m, drv_viewport), ps ? BindStage(*ps, kCbFragment, m, drv_viewport) : VK_NULL_HANDLE};

    // ---- the pass
    VkCommandBuffer cmd = f.draw;
    if (!same) {
        EndPass();
        u32 w = ~0u, h = ~0u;
        VkRenderingAttachmentInfo ca[8]{};
        for (u32 i = 0; i < color_count; i++) {
            Transition(cmd, color[i]->img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            ca[i] = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            ca[i].imageView = color[i]->img.view;
            ca[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            w = std::min(w, color[i]->img.width), h = std::min(h, color[i]->img.height);
        }
        VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        if (depth) {
            Transition(cmd, depth->img, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
            da.imageView = depth->img.view;
            da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            w = std::min(w, depth->img.width), h = std::min(h, depth->img.height);
        }
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {w, h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = color_count;
        ri.pColorAttachments = ca;
        if (depth) {
            ri.pDepthAttachment = &da;
            if (depth->img.aspect & VK_IMAGE_ASPECT_STENCIL_BIT)
                ri.pStencilAttachment = &da;
        }
        vkCmdBeginRendering(cmd, &ri);
        in_pass_ = true;
        pass_count_ = color_count;
        for (u32 i = 0; i < 8; i++)
            pass_color_[i] = color[i];
        pass_depth_ = depth;
    }
    u32 area_w = ~0u, area_h = ~0u;
    for (u32 i = 0; i < color_count; i++)
        area_w = std::min(area_w, color[i]->img.width), area_h = std::min(area_h, color[i]->img.height);
    if (depth)
        area_w = std::min(area_w, depth->img.width), area_h = std::min(area_h, depth->img.height);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->pipeline);
    const float vx = m.vp_translate[0] - sx, vy = m.vp_translate[1] - sy, vw = 2 * sx, vh = 2 * sy;
    const VkViewport viewport{vx, vy + vh, vw, -vh, 0.0f, 1.0f}; // (negative height: Direct3D's clip space)
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    VkRect2D scissor{{0, 0}, {area_w, area_h}};
    if (m.scissor_enable) {
        const u32 l = std::min(m.scissor[0], area_w), t = std::min(m.scissor[1], area_h);
        const u32 r = std::min(std::max(m.scissor[2], l), area_w), b = std::min(std::max(m.scissor[3], t), area_h);
        scissor = {{s32(l), s32(t)}, {r - l, b - t}};
    }
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    vkCmdSetBlendConstants(cmd, m.blend_color);
    vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, m.stencil_read_mask & 0xFF);
    vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, m.stencil_write_mask & 0xFF);
    vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, m.stencil_ref & 0xFF);
    vkCmdSetDepthBiasEnable(cmd, m.polygon_offset);
    vkCmdSetDepthBias(cmd, float(std::lround(m.depth_bias)), display_.Features().depthBiasClamp ? m.depth_bias_clamp : 0.0f,
                      m.slope_scale_depth_bias);
    vkCmdSetCullMode(cmd, !m.cull_enable ? VK_CULL_MODE_NONE : m.cull_face == 0x404 ? VK_CULL_MODE_FRONT_BIT
                                           : m.cull_face == 0x405 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE);
    bool ccw = m.front_ccw;
    if (flip < 0)
        ccw = !ccw;
    vkCmdSetFrontFace(cmd, ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
    vkCmdSetDepthTestEnable(cmd, depth && m.depth_test);
    vkCmdSetDepthWriteEnable(cmd, depth && m.depth_test && m.depth_write);
    vkCmdSetDepthCompareOp(cmd, CompareOp(m.depth_func));
    const bool stencil = depth && m.stencil_test && (depth->img.aspect & VK_IMAGE_ASPECT_STENCIL_BIT);
    vkCmdSetStencilTestEnable(cmd, stencil);
    vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_BIT, StencilOp(m.stencil_front.op_fail), StencilOp(m.stencil_front.op_zpass),
                      StencilOp(m.stencil_front.op_zfail), CompareOp(m.stencil_front.func));
    vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_BACK_BIT, StencilOp(m.stencil_back.op_fail), StencilOp(m.stencil_back.op_zpass),
                      StencilOp(m.stencil_back.op_zfail), CompareOp(m.stencil_back.func));
    for (u32 i = 0; i < 2; i++)
        if (sets[i])
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->layout, i, 1, &sets[i], 0, nullptr);
    for (u32 b = 0; b < 16; b++)
        if (vused[b])
            vkCmdBindVertexBuffers(cmd, b, 1, &vbuf[b], &voff[b]);
    if (need_default) {
        const VkDeviceSize zero = 0;
        vkCmdBindVertexBuffers(cmd, kDefaultAttribBinding, 1, &default_attrib_.buffer, &zero);
    }
    if (use_indices) {
        vkCmdBindIndexBuffer(cmd, f.vertex.buffer, index_offset, index_type);
        vkCmdDrawIndexed(cmd, index_count, 1, 0, 0, 0);
    } else {
        vkCmdDraw(cmd, index_count, 1, 0, 0);
    }
    drawn_++;
}

// ================================================================ culling pass
u32 VulkanRenderer::CullListCount(u64 index_addr) {
    auto it = cull_lists_.find(index_addr);
    return it == cull_lists_.end() ? 0 : it->second.count;
}

void VulkanRenderer::EmulateCullingGs(const DrawState& m) {
    const DrawCall& dr = m.draw;
    const ConstBufferBinding& cb = m.cb[kCbGeometry][0];
    if (!cb.enabled || cb.size < 0x428 || dr.topology != 4)
        return;
    u64 counter_va = 0, list_va = 0;
    G().ReadGpu(cb.address + 0x410, &counter_va, 8); // the shader's storage buffer 0: the count of indices so far
    G().ReadGpu(cb.address + 0x420, &list_va, 8);    // storage buffer 1: the list
    const u32 tris = dr.count / 3;
    if (!counter_va || !list_va || !tris)
        return;
    u32 counter = 0;
    G().ReadGpu(counter_va, &counter, 4);
    const u64 list = list_va + u64(counter) * 4;
    const u32 isz = m.index_format == 0 ? 1 : m.index_format == 1 ? 2 : 4;
    cull_lists_[list] = {tris * 3, frame_counter_};
    if (dr.indexed) {
        cull_src_[list] = {m.index_addr + u64(dr.first) * isz, isz, tris * 3};
    } else { // (no index buffer to point at: the list itself is written)
        std::vector<u32> idx(size_t(tris) * 3);
        for (u32 i = 0; i < tris * 3; i++)
            idx[i] = dr.first + i;
        G().WriteGpu(list, idx.data(), idx.size() * 4);
        cull_src_.erase(list);
    }
    counter += tris * 3;
    G().WriteGpu(counter_va, &counter, 4);
    if (Once("cullfirst"))
        LOG_INFO("Vulkan", "culling pass on the CPU: counter at {:#x}, list at {:#x}", counter_va, list_va);
}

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
        if (vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gi, nullptr, &overlay_pipeline_) != VK_SUCCESS) {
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
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = f.descriptors;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &overlay_set_layout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(dev_, &ai, &set) != VK_SUCCESS)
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
    vkCmdBeginRendering(cmd, &ri);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, overlay_pipeline_);
    const VkViewport viewport{0, 0, float(e.width), float(e.height), 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    const VkRect2D scissor{{0, 0}, e};
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, overlay_layout_, 1, 1, &set, 0, nullptr);
    const VkDeviceSize vo = off;
    vkCmdBindVertexBuffers(cmd, 0, 1, &f.vertex.buffer, &vo);
    vkCmdDraw(cmd, u32(items.size() * 6), 1, 0, 0);
    vkCmdEndRendering(cmd);
}

// ================================================================ present
void VulkanRenderer::Present(const PresentInfo& p) {
    frame_counter_++;
    G().Mem().FrameTick();
    if (cull_lists_.size() > 65536) // (only between frames: a list may be drawn any time in the frame that made it)
        for (auto it = cull_lists_.begin(); it != cull_lists_.end();) {
            if (frame_counter_ - it->second.frame > 8) {
                cull_src_.erase(it->first);
                it = cull_lists_.erase(it);
            } else {
                ++it;
            }
        }
    common::g_last_present_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    BeginFrame();
    EndPass();
    Frame& f = Cur();
    display_.ServiceSurface();

    Surface* shown = nullptr;
    for (auto& [va, s] : surfaces_)
        if (s && !s->depth && s->cpu_va == p.cpu_addr && (!shown || s->last_use > shown->last_use))
            shown = s.get();
    if (!shown && Once("nopresent"))
        LOG_WARN("Vulkan", "present: no colour target at guest {:#x} ({}x{})", p.cpu_addr, p.width, p.height);
    if (shown && Once("presentfmt"))
        LOG_INFO("Vulkan", "present: target {:#x}, {}x{}, format {:#x}", shown->gpu_va, shown->img.width, shown->img.height, shown->format);

    u32 index = 0;
    VkImage target = VK_NULL_HANDLE;
    const bool have = display_.Acquire(f.acquired, index, target);
    VkCommandBuffer cmd = f.draw;
    if (have) {
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = target;
        b.subresourceRange = range;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        const VkClearColorValue black{};
        vkCmdClearColorImage(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        if (shown) { // the game's frame, fitted and centred
            Transition(cmd, shown->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            const VkExtent2D e = display_.Extent();
            const float s = std::min(float(e.width) / float(shown->img.width), float(e.height) / float(shown->img.height));
            const s32 w = s32(float(shown->img.width) * s), h = s32(float(shown->img.height) * s);
            const s32 x = (s32(e.width) - w) / 2, y = (s32(e.height) - h) / 2;
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.srcOffsets[1] = {s32(shown->img.width), s32(shown->img.height), 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.dstOffsets[0] = {x, y, 0};
            blit.dstOffsets[1] = {x + w, y + h, 1};
            vkCmdBlitImage(cmd, shown->img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                           VK_FILTER_LINEAR);
        }
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        DrawOverlay(cmd, index);
        b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = 0;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    vkEndCommandBuffer(f.upload);
    vkEndCommandBuffer(f.draw);
    const VkCommandBuffer cmds[2] = {f.upload, f.draw};
    const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 2;
    si.pCommandBuffers = cmds;
    if (have) {
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &f.acquired;
        si.pWaitDstStageMask = &wait;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &f.rendered;
    }
    vkResetFences(dev_, 1, &f.fence);
    if (const VkResult r = vkQueueSubmit(display_.Queue(), 1, &si, f.fence); r != VK_SUCCESS)
        LOG_ERROR("Vulkan", "vkQueueSubmit failed ({})", int(r));
    if (have)
        display_.Present(index, f.rendered);
    f.begun = false;
    frame_index_ = (frame_index_ + 1) % u32(frames_.size());
    // Off the screen (home, lock, a call): the game waits here, so it neither plays on unseen nor drains the battery.
    while (!display_.Foreground())
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (frame_counter_ % 600 == 0)
        LOG_INFO("Vulkan", "frame {}: {} draws so far, {} skipped; {} targets, {} textures, {} shaders, {} pipelines", frame_counter_, drawn_,
                 skipped_draws_, surfaces_.size(), textures_.size(), shaders_.size(), pipelines_.size());
}

} // namespace gpu
