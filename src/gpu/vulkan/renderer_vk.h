// The Vulkan renderer (PC and Android): gpu::Renderer over Vulkan 1.3, mirroring what gpu/d3d11/renderer_d3d11.cpp
// does for the game's draws.
//
// Everything here runs on the GPU thread, the swapchain included. One command buffer pair per frame: texture and
// buffer uploads go into the first, draws into the second, both submitted at Present.
#pragma once
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <vulkan/vulkan.h>

#include "gpu/dxbc/spirv.h"
#include "gpu/gpu.h"
#include "gpu/renderer.h"
#include "gpu/shader/translator.h"
#include "gpu/vulkan/vk_display.h"

namespace gpu {

class VulkanRenderer final : public Renderer {
public:
    explicit VulkanRenderer(VkDisplay& display);
    ~VulkanRenderer() override;

    void ClearColor(u32 rt, const float color[4]) override;
    void ClearDepthStencil(bool depth, bool stencil, float depth_value, u8 stencil_value) override;
    void Draw() override;
    void Present(const PresentInfo& p) override;
    void InvalidateRegion(u64 gpu_va, u64 size) override;
    u64 CodeGeneration() const override { return code_generation_; }
    void CheckShaderCode() override;

    // ---- test and debug aids (any thread)
    // The next presented frame, at the game's own size, as a .bmp (mua3_cmd "shot").
    void RequestFrameShot(const fs::path& path) {
        std::lock_guard lk(shot_mutex_);
        shot_path_ = path;
    }
    // Every render target into rt_dump/ at the next present (mua3_cmd "dumprt").
    std::atomic<bool> dump_surfaces_{false};
    u64 FramesShown() const { return frame_counter_; }

private:
    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        u8* map = nullptr;
        u64 size = 0, used = 0;
    };
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        u32 width = 0, height = 0, depth = 1, layers = 1, levels = 1;
    };
    struct Surface { // a render target, by its guest address
        Image img;
        VkImageView sample_view = VK_NULL_HANDLE; // depth: the depth aspect only
        u64 gpu_va = 0, cpu_va = 0;
        u32 format = 0;
        bool depth = false;
        u64 last_use = 0;
    };
    struct Texture {
        Image img;
        VkImageViewType view_type = VK_IMAGE_VIEW_TYPE_2D;
        std::vector<std::pair<u64, u64>> ranges; // guest memory it was decoded from (cpu address, size)
        u64 gpu_va = 0, bytes = 0;
        bool dirty = false, ok = false;
        u64 last_use = 0;
    };
    struct Shader {
        bool ok = false;
        VkShaderModule module = VK_NULL_HANDLE;
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        shader::TranslateResult info; // (hlsl cleared)
        std::vector<dxbc::SpirvBinding> bindings;
        u64 hash = 0;
    };
    struct Pipeline {
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
    };
    struct Frame {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer upload = VK_NULL_HANDLE, draw = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkSemaphore acquired = VK_NULL_HANDLE, rendered = VK_NULL_HANDLE;
        VkDescriptorPool descriptors = VK_NULL_HANDLE;
        Buffer uniform, vertex, staging;
        std::vector<Buffer> big_staging;   // uploads too large for the ring: freed when the frame comes round again
        std::vector<Image> retired_images; // replaced surfaces and textures, likewise
        std::vector<VkImageView> retired_views;
        std::vector<Buffer> retired_buffers;
        bool begun = false;
    };

    // ---- device helpers
    u32 MemoryType(u32 type_bits, VkMemoryPropertyFlags flags) const;
    Buffer MakeBuffer(u64 size, VkBufferUsageFlags usage, bool host_visible);
    void DestroyBuffer(Buffer& b);
    bool MakeImage(Image& img, VkImageType type, VkFormat format, u32 w, u32 h, u32 d, u32 layers, u32 levels,
                   VkImageUsageFlags usage, VkImageCreateFlags flags, VkImageViewType view_type, VkImageAspectFlags aspect);
    VkImageView MakeView(const Image& img, VkImageViewType type, VkImageAspectFlags aspect);
    void Retire(Image& img);
    void Transition(VkCommandBuffer cmd, Image& img, VkImageLayout to);

    // ---- frame
    Frame& Cur() { return frames_[frame_index_]; }
    void BeginFrame();
    void EndPass();
    bool Alloc(Buffer& ring, u64 size, u64 align, u64& offset);
    // `size` bytes of staging memory for an upload in this frame: the buffer and the offset in it.
    u8* Stage(u64 size, VkBuffer& buffer, u64& offset);

    // ---- resources
    Surface* GetSurface(u64 gpu_va, u32 width, u32 height, u32 format, u32 tile, bool depth);
    Surface* FindSurfaceByGpu(u64 gpu_va);
    Shader* LoadShader(shader::Stage stage, u64 addr, const DrawState& m);
    Shader* BuildShader(shader::Stage stage, const u8* code, size_t size, const shader::TranslateOptions* opt, u64 variant,
                        const DrawState& m);
    bool GeometryEmits(u64 addr);
    Texture* GetTexture(const u32* tic, const shader::TextureUse& use);
    void DecodeTexture(Texture& t, const u32* tic, const shader::TextureUse& use);
    VkSampler GetSampler(const u32* tsc, bool shadow);
    VkImageView DummyView(shader::TexDim dim, bool array);
    VkDescriptorSet BindStage(Shader& s, u32 cb_stage, const DrawState& m, const float viewport[4]);
    Pipeline* GetPipeline(Shader* vs, Shader* ps, const DrawState& m, VkPrimitiveTopology topology, bool restart, u64 vertex_key,
                          const std::vector<VkVertexInputBindingDescription>& vb,
                          const std::vector<VkVertexInputAttributeDescription>& va, u32 color_count, const VkFormat* color_formats,
                          VkFormat depth_format);
    void ForgetCode();
    // Copies a target's texels out at the end of this frame's commands; written to `path` once the frame has run.
    void QueueDump(Surface& s, const fs::path& path);
    void WriteDumps();
    struct Dump {
        Buffer buffer;
        fs::path path;
        VkFormat format = VK_FORMAT_UNDEFINED;
        u32 width = 0, height = 0;
        bool depth = false;
    };
    std::vector<Dump> dumps_;
    std::mutex shot_mutex_;
    fs::path shot_path_;

    VkDisplay& display_;
    VkDevice dev_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mem_props_{};
    VkPhysicalDeviceLimits limits_{};
    std::array<Frame, 2> frames_;
    u32 frame_index_ = 0;
    u64 frame_counter_ = 0;

    // the render pass in progress (dynamic rendering)
    bool in_pass_ = false;
    std::array<Surface*, 8> pass_color_{};
    Surface* pass_depth_ = nullptr;
    u32 pass_count_ = 0;

    std::unordered_map<u64, std::unique_ptr<Surface>> surfaces_;
    std::unordered_map<u64, std::unique_ptr<Texture>> textures_;
    std::unordered_map<u64, VkSampler> samplers_;
    std::unordered_map<u64, std::unique_ptr<Shader>> shaders_;      // by code hash (and variant)
    std::unordered_map<u64, Shader*> shader_by_addr_;               // by address, stage and variant
    std::unordered_map<u64, bool> geometry_emits_;
    std::unordered_map<u64, Pipeline> pipelines_;
    struct Watched {
        u64 cpu = 0, size = 0, hash = 0;
    };
    std::unordered_map<u64, Watched> watched_; // by gpu address: shader code the address caches depend on
    u64 code_generation_ = 1;

    Buffer zero_buffer_, default_attrib_;
    VkBufferView dummy_buffer_view_ = VK_NULL_HANDLE;
    Image dummy_2d_, dummy_3d_, dummy_cube_;
    std::unordered_map<u32, VkImageView> dummy_views_;
    VkSampler dummy_sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout empty_layout_ = VK_NULL_HANDLE;
    std::unordered_map<std::string, int> logged_;
    bool Once(const std::string& what) { return logged_[what]++ == 0; }
    u64 skipped_draws_ = 0, drawn_ = 0;
};

} // namespace gpu
