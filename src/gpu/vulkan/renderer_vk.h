// The Vulkan renderer (PC and Android): gpu::Renderer over Vulkan 1.3, mirroring what gpu/d3d11/renderer_d3d11.cpp
// does for the game's draws.
//
// Everything here runs on the GPU thread, the swapchain included. Commands are recorded into a pair of command
// buffers (texture uploads into the first, everything else in order into the second) and submitted at Present, or
// earlier when the host has to read something the GPU computed (SubmitAndWait).
//
// Files: renderer_vk.cpp (device helpers, targets, shaders, draws, present), textures_vk.cpp (textures, texel buffers,
// samplers), compute_vk.cpp (compute dispatches, the guest memory they write kept on the GPU, the culling pass).
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <unordered_set>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "gpu/vulkan/vk_api.h"

#include "core/memory.h"
#include "gpu/dxbc/spirv.h"
#include "gpu/formats.h"
#include "gpu/gpu.h"
#include "gpu/overlay.h"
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
    void Dispatch(const ComputeLaunch& l) override;
    void Present(const PresentInfo& p) override;
    void InvalidateRegion(u64 gpu_va, u64 size) override;
    u64 CodeGeneration() const override { return code_generation_; }
    void CheckShaderCode() override;
    void SyncRegion(u64 gpu_va, u64 size) override { SyncGuest(gpu_va, size, "the game reading a kernel's results"); }
    u32 CullListCount(u64 index_addr) override {
        auto it = cull_lists_.find(index_addr);
        return it == cull_lists_.end() ? 0 : it->second.count;
    }

    // What is drawn over the shown frame (gpu/overlay.h).
    using OverlayItem = gpu::OverlayItem;
    std::function<void(std::vector<OverlayItem>&, u32 width, u32 height)> overlay_source; // GPU thread, at each present
    // The atlas the glyph items show: one coverage byte per pixel. Any thread; taken up at the next present.
    // The render scale in thirds of the game's own size (2: two thirds, 3: 1x, 6: 2x ...), for the screen-shaped
    // targets made from now on. MUA3_VK_SCALE3 in the environment overrides it.
    void SetRenderScale(u32 thirds);
    bool gpu_times_ = false; // (see GpuMark)
    void SetOverlayAtlas(std::vector<u8> pixels, u32 width, u32 height);

    // ---- test and debug aids (any thread)
    // The next presented frame, at the game's own size, as a .bmp (mua3_cmd "shot").
    void RequestFrameShot(const fs::path& path) {
        std::lock_guard lk(shot_mutex_);
        shot_path_ = path;
    }
    // The next N presented frames, one after the other, as <prefix>_<k>.bmp (mua3_cmd "shotseq <prefix> <N>": flicker
    // from one frame to the next shows only in consecutive frames).
    void RequestFrameSequence(const fs::path& prefix, int frames) {
        std::lock_guard lk(shot_mutex_);
        seq_prefix_ = prefix, seq_left_ = frames, seq_index_ = 0;
    }
    // Every render target into rt_dump/ at the next present (mua3_cmd "dumprt").
    std::atomic<bool> dump_surfaces_{false};
    // Logs the next N draws: programs, targets, and where each texture came from (mua3_cmd "tracedraws N"; the lines
    // match the Direct3D renderer's TRACE lines, so two logs of one scene can be compared).
    std::atomic<int> trace_draws_{0};
    // Logs every pass of the next N frames: its first target, its draws and what ended it (mua3_cmd "tracepasses N",
    // MUA3_VK_TRACE_PASSES=<frame>,<N>).
    std::atomic<int> trace_passes_{0};
    u64 FramesShown() const { return frame_counter_; }

private:
    // Device memory comes in blocks handed out in pieces: a driver allows only a few thousand allocations (4096 on
    // many), and each one is slow.
    struct MemPiece {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        u64 offset = 0, size = 0;
        u8* map = nullptr; // (host-visible memory)
        u32 block = 0;     // 1 + its index in mem_blocks_; 0: an allocation of its own
    };
    struct MemBlock {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        u64 size = 0;
        u8* map = nullptr;
        u32 type = 0;
        bool images = false;       // (images and buffers keep to blocks of their own: bufferImageGranularity)
        std::map<u64, u64> free;   // offset -> size
    };
    std::vector<MemBlock> mem_blocks_;
    bool AllocMemory(const VkMemoryRequirements& req, u32 type, bool images, MemPiece& out);
    void FreeMemory(MemPiece& p);
    u64 mem_allocated_ = 0; // bytes of device memory held (blocks and own allocations)

    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        MemPiece mem;
        u8* map = nullptr;
        u64 size = 0, used = 0;
        bool readback = false;
    };
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        MemPiece mem;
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
        u32 width = 0, height = 0; // as the game sees it; the image is Scaled(width) x Scaled(height)
        u32 scale3 = 3;            // the render scale in thirds (3: the game's own size), of screen-shaped targets
        u32 Scaled(u32 v) const { return std::max<u32>((v * scale3 + 2) / 3, 1); }
        bool depth = false;
        u64 last_use = 0;
        // A clear the game asked for that has not been carried out: it becomes the load operation of the next pass
        // that renders into the target (on a phone's tiled GPU the old contents are then never loaded), or is
        // carried out by FlushClear when something else needs the contents first.
        // Sampled by a later pass after being drawn into (the usual life of a scene target): made readable as soon as
        // its own pass ends, so the pass that samples it is not ended for the layout change.
        bool read_after_draw = false;
        // A depth target that draws sample while it is bound (soft particles between draws that write depth): kept in
        // the general layout, attachment and texture at once, so those draws do not cut the pass in two each time.
        // Only with MUA3_VK_DEPTH_GENERAL (see Draw).
        bool general = false, want_general = false;
        bool clear_color = false, clear_depth = false, clear_stencil = false;
        VkClearColorValue clear_color_value{};
        VkClearDepthStencilValue clear_ds_value{};
        u64 write_serial = 1; // bumped by every draw or clear that may write it
        // What a draw samples while the surface is one of its own targets: a snapshot taken before the pass.
        Image copy;
        VkImageView copy_view = VK_NULL_HANDLE; // depth: the copy's depth aspect (else copy.view)
        u64 copy_serial = 0, copy_pass = 0;
        u32 copy_barrier = 0;
        // A copy of the top-left region for textures that alias the target with a smaller size.
        Image sub;
        VkImageView sub_view = VK_NULL_HANDLE;
        u64 sub_serial = 0;
    };
    struct Texture {
        Image img;
        VkImageViewType view_type = VK_IMAGE_VIEW_TYPE_2D;
        std::vector<std::pair<u64, u64>> ranges; // guest memory it was decoded from (cpu address, size)
        u64 gpu_va = 0, bytes = 0;
        bool dirty = false, ok = false;
        u64 last_use = 0;
        u64 edge_key = 0;        // of its bytes on its first and last memory page (see GetTexture)
        bool edge_check = false; // a neighbour on one of those pages was written: compare them at the next use
        u64 checked_epoch = 0;   // Gpu::MemEpoch when its pages' write flags were last looked at (once per epoch and frame)
    };
    struct TexelBuffer { // a typed buffer the shaders fetch from (the guest's buffer textures)
        Buffer buf;
        VkBufferView view = VK_NULL_HANDLE;
        std::vector<std::pair<u64, u64>> ranges;
        u64 gpu_va = 0, bytes = 0;
        bool dirty = false, ok = false;
        u64 last_use = 0;
        // The guest's bytes as uploaded, compared with guest memory once a frame: the game rewrites some of these
        // (its decal tables: the rings under the heroes, effects) without the write tracking seeing it.
        std::vector<u8> shadow;
        u64 compared_frame = 0;
        u64 checked_epoch = 0; // (as Texture::checked_epoch)
        // Rewritten contents go into the same buffer unless commands of the batch being recorded already read it.
        u64 used_batch = 0, out_bytes = 0;
    };
    u64 tb_compared_bytes_ = 0, tb_found_changed_ = 0;
    struct Shader {
        bool ok = false;
        shader::Stage stage = shader::Stage::Vertex;
        u32 tex_uint = 0, tex_sint = 0; // texture slots declared with integer types (a variant)
        VkShaderModule module = VK_NULL_HANDLE;
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        shader::TranslateResult info; // (hlsl cleared)
        std::vector<dxbc::SpirvBinding> bindings;
        // Per binding: a constant buffer bound with a dynamic offset (see dyn_budget_). `plain_sets`: none are (the
        // renderer's own small kernels, which write their sets by hand).
        std::vector<u8> dyn_offset;
        bool plain_sets = false;
        u64 hash = 0;
        bool big_text = false; // (512 KB of text and more: a kernel worth cutting down for the driver's compiler)
        bool compiled = true; // (a compute base program is compiled at its first dispatch: most run as a variant)
        // compute: its pipeline, built by a worker thread (kBuilding until it is there)
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
        std::atomic<int> pipe_state{kNone};
    };
    enum : int { kNone, kBuilding, kReady, kFailed };
    struct Pipeline {
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        std::atomic<int> state{kBuilding};
    };
    struct Frame {
        VkCommandPool pool = VK_NULL_HANDLE;
        std::vector<VkCommandBuffer> cmds; // reused every time the frame comes round
        u32 cmds_used = 0;
        VkCommandBuffer upload = VK_NULL_HANDLE, draw = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkSemaphore acquired = VK_NULL_HANDLE;
        std::vector<VkDescriptorPool> pools; // descriptor sets of the frame: more pools as a frame needs them
        u32 pool_index = 0;
        Buffer uniform, vertex, staging;
        std::vector<Buffer> big_staging;   // uploads too large for the ring: freed when the frame comes round again
        std::vector<Image> retired_images; // replaced surfaces and textures, likewise
        std::vector<VkImageView> retired_views;
        std::vector<Buffer> retired_buffers;
        std::vector<VkBufferView> retired_buffer_views;
        VkQueryPool queries = VK_NULL_HANDLE; // GPU times: one timestamp per span start
        std::vector<u64> span_keys;           // what each span is (see GpuMark)
        u64 batch = 0; // the batch its last submit carried (see batch_)
        bool begun = false;
    };

    // ---- device helpers
    u32 MemoryType(u32 type_bits, VkMemoryPropertyFlags flags) const;
    Buffer MakeBuffer(u64 size, VkBufferUsageFlags usage, bool host_visible, bool readback = false);
    void SyncForRead(const Buffer& b);
    void DestroyBuffer(Buffer& b);
    bool MakeImage(Image& img, VkImageType type, VkFormat format, u32 w, u32 h, u32 d, u32 layers, u32 levels,
                   VkImageUsageFlags usage, VkImageCreateFlags flags, VkImageViewType view_type, VkImageAspectFlags aspect);
    VkImageView MakeView(const Image& img, VkImageViewType type, VkImageAspectFlags aspect);
    void DestroyImage(Image& img);
    void Retire(Image& img);
    void Retire(Buffer& b);
    void Transition(VkCommandBuffer cmd, Image& img, VkImageLayout to);
    // After commands that wrote buffers (a copy, a compute kernel): what comes next in the batch sees the result.
    void BufferBarrier(VkCommandBuffer cmd);
    bool FormatHas(VkFormat f, VkFormatFeatureFlags image, VkFormatFeatureFlags buffer = 0) const;

    // ---- frame
    Frame& Cur() { return frames_[frame_index_]; }
    void BeginFrame();
    void BeginCommands(Frame& f);
    void EndPass(const char* why = nullptr);
    struct DynState { // what the draw command buffer has bound and set (see Draw)
        bool valid = false;
        VkPipeline pipeline;
        VkPipelineLayout layout;
        VkViewport viewport;
        VkRect2D scissor;
        float blend[4], bias[3];
        u32 stencil_masks[3], bias_on, raster[2], depth_state[4], stencil_ops[8];
        VkDescriptorSet sets[2];
        u32 set_offsets[2][33]; // ([32]: how many)
        VkBuffer vbuf[17], index_buffer;
        VkDeviceSize voff[17];
    } dyn_{};
    u32 last_drv_[392]{}; // the driver block uploaded last this frame (kDriverBytes)
    u64 last_drv_offset_ = 0;
    bool last_drv_valid_ = false;
    u64 pass_first_draw_ = 0;
    u32 pass_trace_index_ = 0;
    std::unordered_map<const char*, u64> pass_ends_; // (GPU times: what ended the passes)
    // Submits what was recorded so far and waits until the GPU has run it; recording goes on in the same frame.
    void SubmitAndWait();
    bool BatchDone(u64 batch);
    void WaitBatch(u64 batch);
    bool Alloc(Buffer& ring, u64 size, u64 align, u64& offset);
    // `size` bytes of staging memory for an upload in this frame: the buffer and the offset in it.
    u8* Stage(u64 size, VkBuffer& buffer, u64& offset);

    // ---- targets
    Surface* GetSurface(u64 gpu_va, u32 width, u32 height, u32 format, u32 tile, bool depth);
    Surface* FindSurfaceByGpu(u64 gpu_va);
    void DropSurfaceImages(Surface& s);
    // The view a draw samples for a texture that is the render target `s`, `w` x `h` as the texture sees it. May copy
    // (ends the pass). `in_place`: set when it is the draw's own depth target, to be bound read-only for this draw.
    VkImageView SurfaceView(Surface& s, u32 w, u32 h, bool& in_place);
    void FlushClear(Surface& s);
    void EndPassOf(const Surface& s); // ends the pass in progress if it renders into `s`
    u64 clears_as_load_ = 0, clears_flushed_ = 0;
    bool IsTarget(const Surface* s) const;

    // ---- shaders
    Shader* LoadShader(shader::Stage stage, u64 addr, const DrawState& m);
    // The variant of `base` for these vertex attribute kinds and integer texture slots (`base` itself for none).
    Shader* GetVariant(Shader* base, u64 attr_kinds, u32 tex_uint, u32 tex_sint, u32 gmem_windows = 0, u32 fixed_swizzle = 0,
                       const u32* swizzles = nullptr, bool no_alpha_test = false);
    static u64 VariantHash(u64 base_hash, u64 attr_kinds, u32 tex_uint, u32 tex_sint, u32 gmem_windows, u32 fixed_swizzle, const u32* swizzles,
                           bool no_alpha_test, u32 split);
    void VariantText(std::string& hlsl, shader::Stage stage, u32 attrib_in_mask, u64 vh, u64 attr_kinds, u32 tex_uint, u32 tex_sint, u32 gmem_windows,
                     u32 fixed_swizzle, const u32* swizzles, bool no_alpha_test, u32 split, bool quiet);
    bool strip_alpha_test_ = true;
    Shader* BuildShader(shader::Stage stage, const u8* code, size_t size, const shader::TranslateOptions* opt);
    static shader::TranslateResult TranslateProgram(shader::Stage stage, const u8* code, size_t size, shader::TranslateOptions o);
    // What is baked into a pipeline: shaders, vertex layout, topology class, blending and the target formats.
    struct PipelineKey {
        u64 vs, ps, vertex;
        u32 topology, color_count;
        VkFormat formats[9];
        struct {
            u32 enable, mask, eq_rgb, src_rgb, dst_rgb, eq_a, src_a, dst_a;
        } blend[8];
    };
    void StartPipeline(Pipeline& p, Shader* vs, Shader* ps, const PipelineKey& key, const std::vector<VkVertexInputBindingDescription>& vb,
                       const std::vector<VkVertexInputAttributeDescription>& va, VkPrimitiveTopology topology, bool restart, u32 color_count,
                       VkFormat depth_format);

    // ---- programs prepared ahead of use (ahead_vk.cpp)
    // The first time a level's programs are needed, each costs the renderer's thread a translation, a module and a
    // pipeline: in the middle of play after a game update (the kept modules are another build's) or a driver update
    // (its pipeline cache is gone). So every program, variant and pipeline a run needs is written down
    // (shader_cache/vulkan_ahead.bin, on this machine only: it holds the game's own shader code), and the next start
    // prepares them again while the title and loading screens show: threads of their own translate and generate, the
    // renderer's thread then makes the modules and queues the pipelines, a little every frame.
    // MUA3_VK_NO_AHEAD=1: off.
    struct AheadVariant {
        u64 base, attr_kinds;
        u32 tex_uint, tex_sint, gmem_windows, fixed_swizzle, no_alpha_test, prepared;
        u32 swizzles[32];
    };
    struct AheadBase {
        u64 hash = 0;
        shader::Stage stage = shader::Stage::Vertex;
        bool has_opt = false;
        u32 block[3] = {1, 1, 1}, shared_bytes = 0;
        std::vector<u8> code, cb1;
        std::vector<u32> variants; // (indices into ahead_variants_)
    };
    struct AheadPipeline {
        u64 vs = 0, ps = 0;
        PipelineKey key{};
        u32 topology = 0, restart = 0, color_count = 0, depth_format = 0;
        std::vector<VkVertexInputBindingDescription> vb;
        std::vector<VkVertexInputAttributeDescription> va;
    };
    struct AheadModule {
        std::vector<u32> words;
        std::vector<dxbc::SpirvBinding> bindings;
    };
    bool ahead_on_ = false, ahead_now_ = false, ahead_idle_ = true;
    fs::path ahead_path_;
    std::vector<AheadBase> ahead_bases_;       // (fixed once the threads start)
    std::vector<AheadVariant> ahead_variants_; // (`prepared` is written by the threads before the base is handed over)
    std::vector<AheadPipeline> ahead_pipelines_;
    std::unordered_set<u64> ahead_known_; // what the file has already: nothing is written twice
    std::vector<std::thread> ahead_threads_;
    std::atomic<u32> ahead_next_{0}, ahead_left_{0};
    std::atomic<bool> ahead_quit_{false};
    std::mutex ahead_mutex_; // the four below, and spirv_stored_
    std::unordered_map<u64, shader::TranslateResult> ahead_infos_; // translated, not yet taken
    std::unordered_map<u64, AheadModule> ahead_modules_;           // generated, not yet taken (by SpirvKey)
    std::unordered_set<u64> ahead_built_;                          // bases the renderer's thread has built
    std::deque<u32> ahead_ready_;                                  // bases whose variants are all prepared
    u32 ahead_base_ = ~0u, ahead_variant_ = 0, ahead_pipeline_ = 0;
    u32 ahead_made_shaders_ = 0, ahead_made_pipelines_ = 0;
    std::chrono::steady_clock::time_point ahead_t0_;
    void AheadStart();
    void AheadStop();
    void AheadStep(); // once a frame
    void AheadThread();
    void AheadWrite(u32 type, const std::vector<u8>& payload);
    void AheadNoteBase(shader::Stage stage, const u8* code, size_t size, const shader::TranslateOptions* opt, u64 hash);
    void AheadNoteVariant(u64 base, u64 attr_kinds, u32 tex_uint, u32 tex_sint, u32 gmem_windows, u32 fixed_swizzle, const u32* swizzles,
                          bool no_alpha_test);
    void AheadNotePipeline(u64 h, Shader* vs, Shader* ps, const PipelineKey& key, const std::vector<VkVertexInputBindingDescription>& vb,
                           const std::vector<VkVertexInputAttributeDescription>& va, VkPrimitiveTopology topology, bool restart, u32 color_count,
                           VkFormat depth_format);
    bool AheadTakeBase(u64 hash, shader::TranslateResult& info);
    bool AheadTakeSpirv(u64 key, std::vector<u32>& words, std::vector<dxbc::SpirvBinding>& bindings);
    static u64 SpirvKey(const std::string& hlsl, u32 stage, bool float64);
    bool SpirvStored(u64 key);
    bool Compile(Shader& s, std::string hlsl);
    bool GeometryEmits(u64 addr);
    size_t WatchCode(u64 gpu_va, size_t size);
    void ForgetCode();
    // This stage's texture handles and descriptors for the draw or dispatch, read once.
    struct StageTextures {
        u32 handle[32]{};
        u32 tic[32][8]{};
        bool have[32]{};
    };
    void ReadStageTextures(const Shader& s, const ConstBufferBinding* cb, u64 tic_base, StageTextures& out);
    // Which of the shader's texture slots hold integer formats (its declarations have to match).
    void IntegerTextures(const Shader& s, const StageTextures& st, u32& tex_uint, u32& tex_sint);

    // ---- textures (textures_vk.cpp)
    Texture* GetTexture(const u32* tic, const shader::TextureUse& use);
    void DecodeTexture(Texture& t, const u32* tic, const shader::TextureUse& use);
    TexelBuffer* GetTexelBuffer(const u32* tic);
    VkBufferView DummyBufferView(int int_kind);
    // HUD option "character rings" off: the decal table without them
    struct RingTable {
        Buffer buf;
        VkBufferView view = VK_NULL_HANDLE;
        u64 frame = 0;
    };
    std::unordered_map<u64, RingTable> ring_tables_;
    VkBufferView DecalsWithoutRings(u64 addr, VkBufferView table);
    VkSampler GetSampler(const u32* tsc, bool shadow);
    // What an unbound texture reads: `int_kind` as the shader declares it (0 float, 1 uint, 2 sint).
    VkImageView DummyView(shader::TexDim dim, bool array, int int_kind = 0);
    void EvictIdle();
    void MarkTexturesDirty(u64 gpu_va, u64 size);
    void MarkNeighbours(const void* self, u64 gpu_va, u64 size);
    u64 EdgeKey(u64 gpu_va, u64 bytes);
    static u64 ContentKey(const void* data, size_t size); // (a fast hash; see ContentHash)

    // ---- one stage's resources
    struct StageInput {
        const ConstBufferBinding* cb = nullptr; // [18]
        u64 tic_base = 0, tsc_base = 0;
        const StageTextures* textures = nullptr;
        // compute: the storage buffers behind uN
        VkBuffer uav[shader::kGmemWindows]{};
        u64 uav_size[shader::kGmemWindows]{};
    };
    struct StageResources {
        std::vector<VkDescriptorImageInfo> images; // per binding (textures and samplers)
        std::vector<VkBufferView> texel_views;     // per binding (typed buffers)
        // (BindStage) where this draw's constants lie in the frame's buffer, for the bindings with a dynamic offset,
        // in binding order: handed to vkCmdBindDescriptorSets with the set
        u32 dyn_offsets[32]{};
        u32 dyn_count = 0;
    };
    // Reads what the stage samples and makes it ready (uploads, copies, layouts). Before the pass: may end it.
    void PrepareStage(Shader& s, const StageInput& in, u32* drv, StageResources& res, bool& depth_in_place);
    VkDescriptorSet BindStage(Shader& s, const StageInput& in, const u32* drv, StageResources& res);
    VkDescriptorSet AllocSet(VkDescriptorSetLayout layout);
    Pipeline* GetPipeline(Shader* vs, Shader* ps, const DrawState& m, VkPrimitiveTopology topology, bool restart, u64 vertex_key,
                          const std::vector<VkVertexInputBindingDescription>& vb,
                          const std::vector<VkVertexInputAttributeDescription>& va, u32 color_count, const VkFormat* color_formats,
                          VkFormat depth_format);

    // ---- compute and the guest memory it writes (compute_vk.cpp)
    // Guest memory compute kernels write (NVN storage buffers, image storage): buffers that stay on the GPU, so chained
    // kernels, texel-buffer reads and draws use results without a round trip through guest memory. Results are copied
    // back once a frame; CPU writes (dirty channel 1) re-upload the touched pages.
    struct GpuBuf {
        u64 addr = 0;
        u32 size = 0, capacity = 0;
        Buffer buf;
        std::vector<u8> snapshot; // guest contents as of the last sync, to write back only what kernels changed
        struct CpuRange {
            u32 off;
            u64 cpu, size;
        };
        std::vector<CpuRange> cpu_ranges;
        std::vector<std::pair<u32, u32>> cpu_pages; // (offset, size) runs the CPU wrote while results were in flight
        u32 in_flight = 0;            // queued copy-backs not yet applied to guest memory
        bool gpu_dirty = false;       // kernels wrote it since the last copy-back was queued
        u32 dirty_lo = ~0u, dirty_hi = 0; // ... within these bytes (the windows of the kernels that wrote): what is copied back
        u32 serial = 0;               // bumped by every upload from guest memory
        // Copy-backs that found nothing changed, in a row. A buffer the kernels are given to write but whose bytes
        // stay the same (most of a particle pool) is copied back every few frames only; the first change makes it
        // an every-frame buffer again. Anything that reads its guest memory on the host side still gets it at once.
        u32 unchanged_copies = 0;
        u64 stat_copies = 0, stat_pages = 0, stat_changed = 0; // (since the last log line)
        u32 gpu_writes = 0;           // bumped by every kernel that may have written it
        u64 uid = 0;                  // of this buffer object (a later one may sit at the same place in memory)
        u64 Stamp() const { return (u64(gpu_writes) << 32) | serial; }
        std::vector<u32> page_serial; // per 4 KiB page: serial of its last upload
        bool stale = false;           // an overlapping buffer was written: re-upload everything
        bool retired = false;         // lies inside a larger buffer that now serves its windows
        bool gpu_written = false;
        std::unordered_map<u64, VkBufferView> views; // typed views for texel buffers
        u64 last_use = 0;
    };
    struct Readback {
        GpuBuf* b;
        Buffer staging;
        u32 size, serial;
        u32 lo, hi; // the bytes copied (page-aligned)
        u64 batch;  // landed once this batch has run
    };
    // Index and vertex data by guest address, kept on the GPU while the game draws it frame after frame (geometry_vk.cpp).
    struct GeomBuf {
        u64 addr = 0;
        u32 size = 0;
        Buffer buf;
        std::vector<GpuBuf::CpuRange> cpu_ranges;
        u64 first_seen = ~0ull, last_use = 0;
        u32 dirty_streak = 0;
        bool streaming = false; // rewritten every frame: not kept
        u32 index_size = 0, min_v = 0, max_v = 0;
        VkIndexType index_type = VK_INDEX_TYPE_UINT16;
    };
    std::unordered_map<u64, GeomBuf> index_cache_, vertex_cache_;
    bool RefreshGeometry(GeomBuf& b, VkBufferUsageFlags usage, bool& fill);
    GeomBuf* CachedIndices(u64 addr, u32 count, u32 index_size, bool strip);
    GeomBuf* CachedVertices(u64 addr, u32 size);
    void EvictGeometry();
    void UploadTo(Buffer& dst, u64 off, u64 n, const u8* data);
    // Per frame: constant buffer contents already in the frame's uniform memory (by content), and descriptor sets
    // already written (by what they hold): most draws share scene and material constants with the one before.
    std::unordered_map<u64, std::pair<u64, u32>> cb_cache_;
    struct CbAt {
        u64 offset = 0;
        u32 size = 0;
        u64 epoch = 0;
    };
    std::unordered_map<u64, CbAt> cb_by_address_; // by guest address and size, good while the memory epoch holds
    std::unordered_map<u64, VkDescriptorSet> set_cache_;
    u64 cb_hits_ = 0, cb_misses_ = 0, set_hits_ = 0, set_misses_ = 0;
    GpuBuf* ComputeBuffer(u64 addr, u32 size);
    // The resident buffer holding [addr, addr + size), up to date with CPU writes, for drawing from directly.
    GpuBuf* ResidentBuffer(u64 addr, u64 size);
    VkBufferView ComputeBufferView(u64 gpu_va, u64 size, VkFormat format, u32 bpb);
    struct CopiedTable {
        Buffer buf;
        VkBufferView view = VK_NULL_HANDLE;
        u64 size = 0, source_uid = 0, source_stamp = 0, source_offset = 0, last_use = 0;
    };
    std::unordered_map<u64, CopiedTable> copied_tables_;
    u64 table_copies_ = 0;
    VkBufferView CopiedTableView(GpuBuf& b, u64 gpu_va, u64 size, VkFormat format, u32 bpb);
    bool MakeGpuBuf(GpuBuf& b, u32 capacity);
    void FreeGpuBuf(GpuBuf& b);
    void Reupload(GpuBuf& b, bool all, u32 from = 0);
    void FlushGpuBuf(GpuBuf& b, const char* why);
    // Waits of the GPU thread for a kernel's results (a copy-back that has to land before something reads guest
    // memory), by what needed them; and the copy-backs queued. Logged every 600 frames.
    struct WaitCost {
        u64 count = 0, ns = 0;
    };
    std::unordered_map<const char*, WaitCost> result_waits_;
    u64 copybacks_skipped_ = 0;
    u64 copybacks_queued_ = 0, copyback_bytes_ = 0, copyback_pages_ = 0, copyback_pages_changed_ = 0, copyback_bytes_written_ = 0;
    void QueueReadback(GpuBuf& b);
    void ApplyReadback(GpuBuf& b, const u8* now, u32 size, u32 serial, u32 lo, u32 hi);
    void PollReadbacks(bool wait, const GpuBuf* until = nullptr);
    // Before reading guest memory on the host: lands compute results overlapping the range.
    void SyncGuest(u64 gpu_va, u64 size, const char* why);
    void EmulateCullingGs();
    void EvictCullLists();
    // Non-indexed quads with indirect arguments (particles): a one-thread compute pass turns the arguments into those
    // of an indexed draw over a fixed quad -> triangle index list.
    // Indirect quad draws (particles): the game's {count, instances, first, base} becomes an indexed draw's
    // arguments by a one-thread kernel. Each argument block the game draws from has a slot of its own in
    // quad_args_buf_; a slot is converted again only when its source buffer's contents changed, and where possible
    // before a pass begins (ConvertStaleQuads), so the draw itself does not have to end its pass for the kernel.
    bool PrepareQuadIndirect(GpuBuf& args, u32 off, u32& slot_offset);
    bool RunQuadHelper(GpuBuf& args, u32 off, u32 slot);
    void ConvertStaleQuads();
    static constexpr u32 kQuadSlots = 1024, kQuadSlotBytes = 32;
    struct QuadSlot {
        u32 slot = 0;
        u64 buf_uid = 0;
        u64 stamp = ~0ull, last_frame = 0;
    };
    std::unordered_map<u64, QuadSlot> quad_slots_; // by the guest address of the argument block
    std::vector<u32> quad_free_;
    u32 quad_next_ = 0;
    u64 compute_epoch_ = 1, quads_checked_epoch_ = 0; // (bumped whenever a compute buffer's contents may have changed)
    u32 quad_offset_ = 0; // (of the draw being recorded)
    u64 quad_early_ = 0, quad_late_ = 0;

    VkDisplay& display_;
    VkDevice dev_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mem_props_{};
    VkPhysicalDeviceLimits limits_{};
    std::array<Frame, 2> frames_;
    u32 frame_index_ = 0;
    u64 frame_counter_ = 0;
    // Batches of commands, numbered in submission order: batch_ is the one being recorded, everything up to
    // completed_batch_ has run on the GPU.
    u64 batch_ = 1, completed_batch_ = 0;
    VkFence flush_fence_ = VK_NULL_HANDLE;
    u64 flushes_ = 0; // SubmitAndWait calls (a cost: logged)

    // the render pass in progress (dynamic rendering)
    bool in_pass_ = false;
    std::array<Surface*, 8> pass_color_{};
    Surface* pass_depth_ = nullptr;
    bool pass_depth_ro_ = false;
    u32 pass_count_ = 0;
    u64 pass_serial_ = 1; // bumped whenever a pass begins
    // the targets of the draw being prepared (SurfaceView asks), and the count of target sets seen (a new one is
    // a new pass as the game sees it, whatever the host's own passes do)
    std::array<Surface*, 9> draw_targets_{};
    u64 target_pass_ = 1;
    u64 surface_writes_ = 1;

    std::unordered_map<u64, std::unique_ptr<Surface>> surfaces_;
    std::unordered_map<u64, std::unique_ptr<Texture>> textures_;
    std::unordered_map<u64, std::unique_ptr<TexelBuffer>> texel_buffers_;
    std::unordered_map<u64, VkSampler> samplers_;
    std::unordered_map<u64, std::unique_ptr<Shader>> shaders_;      // by code hash (and variant)
    std::unordered_map<u64, std::string> shader_hlsl_;              // base shaders' text, for their variants
    std::unordered_map<u64, Shader*> shader_by_addr_;               // by address and stage
    std::unordered_map<u64, Shader*> compute_by_key_;
    std::unordered_map<u64, bool> geometry_emits_;
    std::unordered_map<u64, Pipeline> pipelines_;
    // The driver's compiled pipelines, kept on disk between runs (shader_cache/vulkan_<card>.bin): a pipeline built
    // before comes back in well under a millisecond instead of tens or hundreds.
    VkPipelineCache pipeline_cache_ = VK_NULL_HANDLE;
    fs::path pipeline_cache_path_;
    std::atomic<u64> pipelines_built_{0};
    u64 pipelines_saved_ = 0;
    // Pipelines are built by worker threads: a driver's compiler takes from milliseconds to tens of seconds (the big
    // compute kernels on a phone), and the GPU thread must not stand still that long. A draw or dispatch whose
    // pipeline is not there yet waits a little (a frame's budget, for what the disk cache answers at once) and is
    // then left out until it is. MUA3_VK_SYNC_BUILD=1: built in place, as before.
    std::vector<std::thread> builders_;
    std::deque<std::function<void()>> build_jobs_; // graphics pipelines and small kernels, in order
    // The big compute kernels, smallest first: the first worker never takes one, so tens of seconds of one kernel
    // hold up neither the graphics pipelines nor the small kernels behind it.
    std::multimap<u64, std::function<void()>> heavy_jobs_;
    bool build_inline_ = false; // the next build runs in place (a helper the caller needs now)
    std::mutex build_mutex_;
    std::condition_variable build_cv_, built_cv_;
    bool build_quit_ = false, build_sync_ = false;
    s64 build_wait_ns_ = 0;
    u64 waiting_draws_ = 0, waiting_dispatches_ = 0;
    void StartBuilders();
    void QueueBuild(std::function<void()> job, u64 cost = 0);
    // True once `state` is kReady; waits for it within this frame's budget.
    bool AwaitBuild(const std::atomic<int>& state);
    void EnsureCompiled(Shader& s);
    void QueueComputePipeline(Shader& s, u64 code_bytes);
    void SplitKernel(std::string& hlsl, u32 min_lines, u64 hash);
    // GPU time by pass and by compute kernel (MUA3_VK_GPU_TIMES=1 or the "gputimes" command; off by default): a
    // timestamp where each span of GPU work begins, read back when the frame comes round again, summed by what the
    // span was and logged every 600 frames. The spans follow one another: render pass, kernel, and what lies between.
    static constexpr u32 kGpuSpans = 4096;
    struct GpuCost {
        std::string name;
        u64 ticks = 0, spans = 0, draws = 0;
        u64 use[4]{}; // draws that test depth, write depth, test stencil, sample the depth target in place
    };
    std::unordered_map<u64, GpuCost> gpu_costs_;
    u64 gpu_cost_frames_ = 0, gpu_span_key_ = 0, gpu_time_mask_ = 0;
    bool depth_general_ = false; // MUA3_VK_DEPTH_GENERAL
    VkImageLayout view_layout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // of the view SurfaceView returned last
    u64 general_draws_ = 0;
    bool gpu_pieces_ = false; // MUA3_VK_GPU_TIMES=2: every piece of a pass listed on its own
    std::unordered_map<u64, u32> gpu_piece_count_;
    std::string gpu_mark_suffix_;
    u32 pass_use_[4]{};
    void GpuMark(u64 key, const char* kind = nullptr, const Surface* target = nullptr, VkCommandBuffer into = VK_NULL_HANDLE);
    void ReadGpuTimes(Frame& f);
    void LogGpuTimes();
    u32 res_scale3_ = 3;
    // The targets the game presents, and the depth its HUD draws into them with, keep the game's own size (or the
    // render scale, where that is larger): text and icons stay sharp under a reduced render scale. Learned as the
    // game shows them; a target made before it was known is made again at the right size.
    std::unordered_set<u64> present_vas_, hud_depth_vas_;
    u32 SurfaceScale(u64 gpu_va, u32 width, u32 height) const;
    bool res_scale_fixed_ = false; // (set by the environment)
    std::vector<VkSemaphore> rendered_; // by swapchain image: signalled by the frame's submit, waited for by its present
    // Kernels this driver version refused: remembered across starts (shader_cache/vulkan_refused_<...>.txt), so the
    // minute of compiling each one costs is paid once, not at every start.
    fs::path refused_path_;
    // Modules the generator took long over, kept on disk (shader_cache/spirv): the next start reads them back.
    fs::path spirv_dir_;
    std::unordered_set<u64> spirv_stored_; // keys with a file
    bool spirv_store_ = false;
    void OpenSpirvStore();
    bool LoadSpirv(u64 key, u64 text_size, std::vector<u32>& words, std::vector<dxbc::SpirvBinding>& bindings);
    void SaveSpirv(u64 key, u64 text_size, const std::vector<u32>& words, const std::vector<dxbc::SpirvBinding>& bindings);
    std::unordered_set<u64> refused_;
    std::mutex refused_mutex_;
    u32 split_lines_ = 0; // big kernels: blocks of this many lines and more become functions of their own (0: off)
    // Constant buffers are bound with dynamic offsets, so the draws that differ only in where their constants lie in
    // the frame's buffer (most of a scene's draws) share one descriptor set instead of each having a set made and
    // written. A pipeline may have only so many of them (the device's limit, 8 at least): this many per graphics
    // stage and per kernel, the driver's own block first; the rest are bound the plain way.
    // MUA3_VK_NO_DYNAMIC_OFFSETS=1: none. Off by default on Adreno (slower there); MUA3_VK_DYNAMIC_OFFSETS=1/0 says
    // otherwise.
    u32 dyn_budget_gfx_ = 0, dyn_budget_cs_ = 0;
    bool narrow_gmem_ = false; // compute kernels cut down to the memory windows a dispatch binds
    void LoadPipelineCache();
    void SavePipelineCache();
    struct Watched {
        u64 cpu = 0, size = 0, hash = 0;
    };
    std::unordered_map<u64, Watched> watched_; // by gpu address: shader code the address caches depend on
    u64 code_generation_ = 1;

    std::vector<std::unique_ptr<GpuBuf>> gbufs_;
    u64 gbuf_lo_ = ~0ull, gbuf_hi_ = 0; // the address range all compute buffers lie in (SyncGuest's quick answer)
    std::deque<Readback> readbacks_;
    std::vector<Buffer> staging_pool_;
    bool gpu_dirty_any_ = false;
    u64 dispatches_ = 0, readback_waits_ = 0;
    struct CullList {
        u32 count; // indices in the list
        u32 frame; // frame_counter_ when it was last written
    };
    std::unordered_map<u64, CullList> cull_lists_;
    u32 cull_swept_ = 0; // the frame of the last sweep (EvictCullLists)
    struct CullSource {
        u64 addr;       // the culling draw's own indices (the list is those, as u32)
        u32 index_size; // bytes per source index
        u32 count;
    };
    std::unordered_map<u64, CullSource> cull_src_; // culling list start -> where its indices really are
    std::unique_ptr<Shader> quad_args_cs_;
    Buffer quad_args_buf_, quad_index_buf_;
    bool quad_failed_ = false;

    Buffer zero_buffer_, default_attrib_;
    Buffer scratch_buffer_; // what a kernel's unbound memory windows write into
    std::unordered_map<int, VkBufferView> dummy_buffer_views_; // by sampled kind (float, uint, sint)
    Image dummy_1d_[3], dummy_2d_[3], dummy_3d_[3], dummy_cube_[3]; // by int kind
    std::unordered_map<u32, VkImageView> dummy_views_;
    VkSampler dummy_sampler_ = VK_NULL_HANDLE;
    // The sampler of a sampler-table entry, by the entry's address, while the memory epoch stays the same: the draws
    // between two submits read the same few entries again and again.
    std::unordered_map<u64, VkSampler> sampler_by_entry_;
    u64 sampler_epoch_ = 0;
    VkDescriptorSetLayout empty_layout_ = VK_NULL_HANDLE;
    std::unordered_map<std::string, int> logged_;
    bool Once(const std::string& what) { return logged_[what]++ == 0; }
    u64 skipped_draws_ = 0, drawn_ = 0;
    bool trace_draw_ = false; // this draw is being traced
    // Where the GPU thread's time goes, per 600 frames (the periodic log line): nanoseconds in Draw, Dispatch, Present,
    // waiting for the GPU, applying copy-backs; bytes copied back and uploaded to resident buffers.
    struct Prof {
        u64 draw = 0, dispatch = 0, present = 0, wait = 0, apply = 0, readback_bytes = 0, upload_bytes = 0;
        u64 part[9] = {}, bind[9] = {}; // Draw by section, BindStage by section (MUA3_VK_DRAW_PROF)
    } prof_;
    bool draw_prof_ = false;
    // MUA3_VK_SLOW_LOG=<ms>: one line for every frame whose draws, dispatches and present took the GPU thread longer
    // than that, saying on what (with MUA3_VK_DRAW_PROF also by section of the draws).
    struct Slow {
        u64 tex_ns = 0, tex_n = 0, tex_bytes = 0, tex_again = 0, tex_gpu = 0, tb_ns = 0, build_ns = 0, surfaces = 0;
    } slow_;
    Prof slow_prev_;
    double present_part_[11] = {}; // nanoseconds of the last present, by part (7 to 10: inside part 0)
    u32 slow_ms_ = 0;
    bool texture_gpu_copy_ = true; // (MUA3_VK_NO_TEXTURE_GPU_COPY: off, to compare)
    bool RunDeswizzle(GpuBuf& src, u32 off, u32 row_bytes, u32 rows, u32 bhl);
    std::unique_ptr<Shader> deswizzle_cs_;
    Buffer deswizzle_buf_;
    bool deswizzle_failed_ = false;
    struct OptScope { // (a ProfScope that reads the clock only when asked)
        u64* acc;
        std::chrono::steady_clock::time_point t0;
        explicit OptScope(u64* a) : acc(a) {
            if (acc)
                t0 = std::chrono::steady_clock::now();
        }
        ~OptScope() {
            if (acc)
                *acc += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        }
    };
    struct ProfScope {
        u64& acc;
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        explicit ProfScope(u64& a) : acc(a) {}
        ~ProfScope() { acc += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()); }
    };

    void DrawOverlay(VkCommandBuffer cmd, u32 image_index);
    VkPipeline overlay_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout overlay_layout_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout overlay_set_layout_ = VK_NULL_HANDLE;
    VkSampler overlay_sampler_ = VK_NULL_HANDLE;
    bool overlay_failed_ = false;
    std::mutex atlas_mutex_;
    std::vector<u8> atlas_pending_;
    u32 atlas_w_ = 0, atlas_h_ = 0;
    Image atlas_;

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
    fs::path seq_prefix_;
    int seq_left_ = 0, seq_index_ = 0;
};

// Shared by the renderer's files.
namespace vk {
VkFormat ToVk(DXGI_FORMAT f);
VkFormat AstcFormat(u32 bw, u32 bh, bool srgb);
// 0: float or normalised, 1: unsigned integers, 2: signed integers.
int IntKind(VkFormat f);
VkCompareOp CompareOp(u32 f);
VkStencilOp StencilOp(u32 o);
VkBlendFactor BlendFactor(u32 f, bool alpha);
VkBlendOp BlendOp(u32 e);
// Vertex attribute register -> format. `kind`: 0 float input, 1 uint, 2 sint (the shader's input type has to match),
// 3 / 4 the same "scaled" (converted to float in the shader), 5 = 10:10:10:2 signed normalised (unpacked in the shader).
VkFormat AttribFormat(u32 f, u32& kind);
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
// Pages of a buffer the CPU wrote since they were last tracked on `channel`, as (buffer offset, size) runs.
template <class Ranges>
void CollectCpuWrites(const Ranges& ranges, std::vector<std::pair<u32, u32>>& out, u32 channel = 1) {
    auto& mem = G().Mem();
    for (auto& r : ranges) {
        if (!mem.ConsumeDirty(r.cpu, r.size, channel))
            continue;
        for (u64 p = r.cpu & ~0xFFFull; p < r.cpu + r.size; p += 0x1000) {
            const u64 lo = std::max(p, r.cpu), hi = std::min(p + 0x1000, r.cpu + r.size);
            if (mem.ConsumeDirty(lo, hi - lo, channel))
                out.push_back({r.off + u32(lo - r.cpu), u32(hi - lo)});
        }
    }
}
constexpr u32 kDriverCb = 13;
constexpr u32 kDriverBytes = 1568; // the translator's "Driver" cbuffer (shader/translator.cpp), in u32 words:
constexpr u32 kDrvAttrib = 4, kDrvSwizzle = 196, kDrvMisc = 324, kDrvGmem = 328, kDrvImage = 360;
} // namespace vk

} // namespace gpu
