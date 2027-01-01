#pragma once
#include <atomic>
#include <deque>
#include <set>
#include <memory>
#include <mutex>
#include <unordered_map>

#include <d3d11.h>
#include <wrl/client.h>

#include "gpu/d3d11/post_aa.h"
#include "gpu/d3d11/fsr.h"
#include "gpu/d3d11/upscale_inputs.h"
#include "gpu/d3d11/dlss.h"
#include "gpu/d3d11/fsr3.h"
namespace gpu { class FrameCapture; }
#include "gpu/d3d11/gpu_passes.h"
#include "gpu/renderer.h"

namespace gpu {

using Microsoft::WRL::ComPtr;

class ShaderCache;
class TextureCache;

// Serializes use of the D3D11 immediate context between the GPU thread and the UI thread.
std::recursive_mutex& ContextMutex();
// Bumped by other users of the immediate context (the UI): invalidates the renderer's binding cache.
std::atomic<u64>& ContextEpoch();

// A render target or depth buffer living on the host GPU, keyed by its guest GPU address.
// (#8) Bytes passed to UpdateSubresource per call site, logged once a minute: the AMD driver keeps a copy of each
// call's data while the GPU is behind, and a player's RX 6800 grew to 65 GB of host memory.
enum UploadSite { kUpComputeSync, kUpComputeMerge, kUpGeometry, kUpBufferWhole, kUpTexturePartial, kUpTextureWhole,
                  kUpTextureReuse, kUpSites };
void CountUpload(UploadSite site, u64 bytes);
struct HostShader;

// Bytes a buffer or texture takes (all mips, array slices and samples; block-compressed formats by block)
u64 ResourceBytes(ID3D11Resource* r);

struct Surface {
    u64 gpu_va = 0, cpu_va = 0;
    u32 width = 0, height = 0, format = 0; // as the guest sees it
    u32 scale3 = 3;                        // render scale in thirds (3 = 1x, 4 = 4/3, 6 = 2x): host texture is
                                           // Scaled(width) x Scaled(height)
    u32 Scaled(u32 v) const { return (v * scale3 + 2) / 3; }
    bool depth = false;
    bool screen_like = false;              // scaled by the render scale (and supersampling)
    DXGI_FORMAT dxgi = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11DepthStencilView> dsv_ro; // read-only depth (and stencil): bound while a draw samples it (HazardSrv)
    bool dsv_ro_failed = false;
    ComPtr<ID3D11ShaderResourceView> srv;
    // Copy of the top-left region for textures that alias this target with a smaller size (the game may
    // render a 1x1 value into a 16x1 target): sampling the full target would read unwritten texels.
    ComPtr<ID3D11Texture2D> sub_tex;
    ComPtr<ID3D11ShaderResourceView> sub_srv;
    u32 sub_w = 0, sub_h = 0;
    u64 sub_serial = 0; // write_serial the sub copy was taken at
    // Snapshot sampled while this surface is also bound as a target of the same draw (see HazardSrv).
    ComPtr<ID3D11Texture2D> copy_tex;
    ComPtr<ID3D11ShaderResourceView> copy_srv;
    u64 copy_serial = 0;  // write_serial the copy was taken at
    u32 copy_barrier = 0; // texture barriers seen when it was taken (DrawState::texture_barriers)
    u64 copy_pass = 0;    // the render pass (target binding) it was taken in (D3D11Renderer::target_pass_)
    u64 write_serial = 1; // bumped by every draw or clear that may write the surface
    u64 last_use = 0;
    u64 last_seen = 0; // last frame it was bound or looked up (sampled): the idle eviction's clock
};

class D3D11Renderer final : public Renderer {
public:
    D3D11Renderer(ID3D11Device* dev, ID3D11DeviceContext* ctx);
    ~D3D11Renderer() override;

    void ClearColor(u32 rt, const float color[4]) override;
    void ClearDepthStencil(bool depth, bool stencil, float depth_value, u8 stencil_value) override;
    void Draw() override;
    // HUD option "character rings" off
    struct RingTable {
        ComPtr<ID3D11Buffer> buf;
        ComPtr<ID3D11ShaderResourceView> srv;
        u64 frame = 0;
    };
    std::unordered_map<u64, RingTable> ring_tables_;
    ID3D11ShaderResourceView* DecalsWithoutRings(u64 addr, ID3D11ShaderResourceView* table);
    void Dispatch(const ComputeLaunch& l) override;
    // Internal resolution multiplier for screen-sized render targets (1 = native).
    // The render scale for screen-sized targets, in thirds (3 = 1x, 4 = 4/3: native 1440p from 1080p targets, 6 = 2x);
    // supersampling (anti_aliasing 2-4) multiplies it.
    void SetResolutionScale3(u32 scale3);
    void SetResolutionScale(u32 s) { SetResolutionScale3(std::max<u32>(s, 1) * 3); }
    // Pixels high the frame is shown at (the window's output): the upscaler's target size. 0 = unknown (no upscaling).
    void SetOutputHeight(u32 h) { output_h_ = h; }
    // Wide screen: the HUD's width as a part of the frame's (16:9 over the shown shape); 0 = off.
    void SetUiSqueeze(float k) { ui_squeeze_ = k; }
    ShaderCache* Shaders() { return shaders_.get(); }
    void Present(const PresentInfo& p) override;
    void InvalidateRegion(u64 gpu_va, u64 size) override;
    bool Blit2D(const u32* regs) override;
    void FlushCommands() override;
    // At most kFramesInFlight game frames queued on the host GPU. Guest fences are host-side, so nothing else
    // stops the game from recording frames faster than the GPU runs them; the driver then keeps every renamed
    // WRITE_DISCARD buffer of every queued frame alive (8 MB chunks: up to ~20 GB of commit in gameplay).
    void ThrottleFrames() override;
    static constexpr u32 kFramesInFlight = 2;
    ComPtr<ID3D11Query> frame_queries_[kFramesInFlight + 1];
    u64 frame_query_count_ = 0;
    u64 throttle_wait_ns_ = 0, throttle_frames_ = 0;
    // (#16) copies of bound targets sampled by the same draw (HazardSrv) and of target sub-regions, since the last
    // frame-throttle line: count and bytes
    u64 hazard_copies_ = 0, hazard_bytes_ = 0, sub_copies_ = 0, sub_bytes_ = 0;
    u64 hazard_reused_ = 0, hazard_depth_ro_ = 0; // copies a stale snapshot served; of the copies, depth not written
    u64 hazard_in_place_ = 0;                     // depth sampled in place, bound read-only
    u64 target_pass_ = 1; // bumped whenever the bound targets change (a new render pass)
    u32 CullListCount(u64 index_addr) override {
        auto it = cull_lists_.find(index_addr);
        return it == cull_lists_.end() ? 0 : it->second.count;
    }
    struct CullList {
        u32 count; // indices in the list
        u32 frame; // frame_counter_ when it was last written
    };
    // culling list start -> its indices (EmulateCullingGs). Old entries go at the end of a frame (EvictCullLists): never
    // mid-frame, where a frame's earlier lists would be lost before the draws that read them (a one-frame flash, #19).
    std::unordered_map<u64, CullList> cull_lists_;
    void EvictCullLists();
    struct CullSource {
        u64 addr;       // the culling draw's own indices (the list is those, as u32)
        u32 index_size; // bytes per source index
        u32 count;
    };
    std::unordered_map<u64, CullSource> cull_src_; // culling list start -> where its indices really are
    void ReportHitch();
    s64 shader_wait_ns_ = 0; // per frame: how long draws may still wait for shaders the game just asked for
    void SyncRegion(u64 gpu_va, u64 size) override {
        std::lock_guard ctx_lock(ContextMutex());
        SyncGuest(gpu_va, size, 11);
    }

    // Latest presented frame for the window (thread-safe).
    ID3D11ShaderResourceView* LatestFrame(u32& w, u32& h);
    std::mutex& FrameMutex() { return frame_mutex_; }
    // Signalled (auto-reset Win32 event) whenever Present makes a new frame available.
    void* NewFrameEvent() const { return new_frame_event_; }

    Surface* FindSurfaceByGpu(u64 gpu_va);
    // Resolution scale a 2D texture at this address is sampled with (render targets may be stored larger).
    u32 TextureScale(u64 gpu_va, bool tex2d);
    // A texture aliasing a render/depth target bound for the current draw: D3D11 would force that shader
    // resource to null (the guest legally samples e.g. depth while stencil-testing against it), so it reads a
    // copy taken just before the draw. Returns null when the surface is not bound.
    ID3D11ShaderResourceView* HazardSrv(Surface* s);
    Surface* FindSurfaceByCpu(u64 cpu_va);
    // Texel buffer over memory a compute kernel wrote: a typed view of the resident GPU copy (null if none).
    ID3D11ShaderResourceView* ComputeBufferSrv(u64 gpu_va, u64 size, DXGI_FORMAT fmt, u32 bpb);
    // Before reading guest memory on the host: lands pending compute results overlapping the range.
    void SyncGuest(u64 gpu_va, u64 size, int site = 0); // site: which consumer asked (profile)
    int sync_site_ = 0;
    u64 sync_va_ = 0; // (profile) address of the last SyncGuest

    void DumpSurface(Surface* s, const fs::path& path);
    // Saves the next presented frame (debug / automation).
    void RequestFrameShot(const fs::path& path) {
        std::lock_guard lk(shot_mutex_);
        shot_path_ = path;
    }
    std::mutex shot_mutex_;
    fs::path shot_path_;
    std::atomic<bool> dump_surfaces_{false};
    // F4 bug capture: records the next whole frame while set (frame_capture.h); cleared by Present when written.
    std::atomic<FrameCapture*> capture_{nullptr};
    // Debug: log the raw texel at (x, y) of surface `gpu_va` at the next present (mua3_cmd "pixel").
    void ReadPixel(u64 gpu_va, u32 x, u32 y) { std::lock_guard l(pixel_mutex_); pixel_reqs_.push_back({gpu_va, x, y}); }
    std::atomic<int> trace_draws_{0}; // debug: log the next N draws into the presented surface
    std::atomic<u64> trace_rt_{0};    // ... or into this surface (gpu va) when set
    // Debug pixel history: draws of frame `pick_frame_` touching (pick_x_, pick_y_) (fractions of the target size).
    void Pick(float x, float y) { pick_x_ = x; pick_y_ = y; pick_frame_ = frame_counter_ + 2; }
    void CountSamples() { occl_frame_ = frame_counter_ + 2; }

    // Debug: recently sampled textures / render targets (for the overlay's texture viewer).
    struct RecentTexture {
        ComPtr<ID3D11ShaderResourceView> srv;
        u64 addr;
        u32 w, h, fmt;
        bool rt;
    };
    std::vector<RecentTexture> RecentTextures() {
        std::lock_guard lk(recent_mutex_);
        recent_wanted_ = frame_counter_;
        return recent_;
    }
    void NoteTexture(ID3D11ShaderResourceView* srv, u64 addr, u32 w, u32 h, u32 fmt, bool rt);

    // Device lost (platform::Display::RecoverDevice, context lock held, GPU thread between calls): ReleaseDevice drops
    // every D3D object of the renderer and its caches; RestoreDevice continues on the new device (render targets
    // start cleared, textures and buffers come back from guest memory on use, shaders from their bytecode).
    void ReleaseDevice();
    void RestoreDevice(ID3D11Device* dev, ID3D11DeviceContext* ctx);
    // True once the device reports itself removed (checked at most once per presented frame).
    bool DeviceRemoved() const { return device_removed_.load(std::memory_order_relaxed); }
    std::atomic<u64> device_resets_{0};

    // Stats
    u64 draws_ok = 0, draws_skipped = 0, clears = 0;

private:
    std::atomic<u64> pick_frame_{~0ull}, occl_frame_{~0ull};
    std::string trace_vb_;
    std::vector<u8> trace_vb_data_;
    u32 trace_vb_stride_ = 0;
    u64 skip_reason_[6]{}; // shader not ready, topology, no indices, index range, input layout, GS without output
    common::U64Map<bool> gs_emits_; // geometry program address -> has OUT instructions
    common::U64Map<HostShader*> shader_by_addr_; // code address ^ stage -> shader
    u64 code_lo_ = ~0ull, code_hi_ = 0;                   // range of code those addresses cover
    // The code behind shader_by_addr_, compute_by_key_ and gs_emits_, tracked for CPU writes (#52: a new level's programs
    // are written by the CPU where the last level's were, and its ground was drawn with the old ones).
    struct WatchedCode {
        std::vector<std::pair<u64, u64>> cpu; // (address, size)
        u64 size = 0, hash = 0;
        u32 seen = 0; // Memory::ClearSerial after its own tracking
    };
    common::U64Map<WatchedCode> watched_code_; // by GPU address
    size_t WatchCode(u64 gpu_va, size_t size, u8* out, size_t out_size);
    void ForgetCode();
    u64 code_generation_ = 1;                             // CodeGeneration(): bumped when that code is rewritten

public:
    u64 CodeGeneration() const override { return code_generation_; }
    void CheckShaderCode() override;
    // MUA3_MEM_BREAKDOWN=1 (debug): where the process's committed memory is, every 30 s (Steam Deck footprint)
    void LogMemoryBreakdown();
    // MUA3_VRAM_BREAKDOWN=1 (debug): video memory by kind (textures, render targets, buffers, shaders) every 10 s
    void LogVramBreakdown();
    // Textures and render targets unused for MUA3_EVICT_IDLE_S seconds (default 10, 0 = never) and as many as
    // 600 frames are released, so a stage left behind (or the title after QUIT GAME) gives its video memory back.
    void EvictIdle();
    u64 EvictSurfacesBefore(u64 before, u64& count); // render targets unused since frame `before`: bytes freed
    struct FrameMark {
        std::chrono::steady_clock::time_point t;
        u64 frame, tex_frame;
    };
    std::deque<FrameMark> frame_marks_; // one a second (EvictIdle)
    // A new stage (shader::StageSeq): 5 s into its loading screen, whatever was not used since it began goes
    u32 evict_stage_seq_ = 0;
    FrameMark stage_mark_{};
    bool stage_pending_ = false;

private:
    void EmulateCullingGs();
    // Guest global memory used by compute (NVN storage buffers, image storage): raw UAV buffers that stay resident
    // on the host GPU, so chained kernels and texel-buffer reads use results without a round trip through guest
    // memory. Results are copied back asynchronously; CPU writes (dirty channel 1) re-upload the touched pages.
    struct GpuBuf {
        u64 addr = 0;
        u32 size = 0, capacity = 0;
        ComPtr<ID3D11Buffer> buf;
        ComPtr<ID3D11UnorderedAccessView> uav;
        std::vector<u8> snapshot; // guest contents as of the last sync, to write back only what kernels changed
        struct CpuRange {
            u32 off;
            u64 cpu, size;
        };
        std::vector<CpuRange> cpu_ranges;
        std::vector<std::pair<u32, u32>> cpu_pages; // (offset, size) runs the CPU wrote while results were in flight
        u32 in_flight = 0;          // queued readbacks not yet applied to guest memory
        bool gpu_dirty = false;     // kernels wrote it since the last copy-back was queued
        u32 serial = 0;             // bumped by every upload from guest memory
        std::vector<u32> page_serial; // per 4 KiB page: serial of its last upload
        bool stale = false;         // an overlapping buffer was written: re-upload everything
        bool retired = false;       // lies inside a larger buffer that now serves its windows
        bool gpu_written = false;
        bool listed = false;        // in active_ (SyncGuest)
        // MUA3_RB_GPUDIFF: GPU copy of what guest memory holds (as of the last copy-back plus re-uploads), so a
        // kernel pass can flag the 4 KiB pages that changed and copy-backs compare only those on the CPU.
        ComPtr<ID3D11Buffer> prev;
        ComPtr<ID3D11ShaderResourceView> buf_srv, prev_srv; // raw views
        ID3D11Buffer* buf_srv_of = nullptr; // the buffer buf_srv views
        u32 prev_capacity = 0;
        bool diff_full = true;          // the next copy-back compares every page (prev is not in step)
        std::vector<u32> mask_acc;      // flags of superseded copy-backs, still to be compared
        bool apply_full = false;        // a superseded copy-back's flags were not available: compare everything
        common::U64Map<ComPtr<ID3D11ShaderResourceView>> srvs; // typed views for texel buffers
        u64 last_use = 0;
    };
    std::vector<std::unique_ptr<GpuBuf>> gbufs_;
    std::vector<GpuBuf*> active_; // (SyncGuest) buffers with results in flight or not copied back yet (a superset)
    bool active_stale_ = true;    // a buffer was freed: rebuild the list
    bool active_prune_ = false;   // copy-backs landed since the list was last pruned
    u64 active_lo_ = ~0ull, active_hi_ = 0; // address range the listed buffers cover (a superset)
    void MarkActive(GpuBuf& b) {  // b got results in flight or not yet copied back
        if (!b.listed) {
            b.listed = true;
            active_.push_back(&b);
        }
        active_lo_ = std::min(active_lo_, b.addr);
        active_hi_ = std::max(active_hi_, b.addr + b.size);
    }
    bool in_sync_ = false;
    struct Readback {
        GpuBuf* b;
        ComPtr<ID3D11Buffer> staging;
        u32 size;
        u32 serial; // buffer's upload serial when the copy was taken
        ComPtr<ID3D11Buffer> mask; // staging: u32 per page, nonzero = changed (MUA3_RB_GPUDIFF), null = compare all
        u32 pages = 0;
        ComPtr<ID3D11Query> done; // event after the copies: polled before trying to map (a failed Map costs a driver call)
    };
    std::vector<ComPtr<ID3D11Query>> query_pool_;
    std::vector<ComPtr<ID3D11Buffer>> mask_pool_;
    ComPtr<ID3D11ComputeShader> diff_cs_;
    ComPtr<ID3D11Buffer> diff_mask_, diff_cb_;
    ComPtr<ID3D11UnorderedAccessView> diff_mask_uav_;
    u32 diff_mask_pages_ = 0;
    // Flags the pages of `b` that differ from b.prev into a staging buffer, then brings prev up to date. Null if off.
    ComPtr<ID3D11Buffer> DiffPages(GpuBuf& b, u32& pages);
    std::deque<Readback> readbacks_;
    std::vector<ComPtr<ID3D11Buffer>> staging_pool_;
    GpuBuf* ComputeBuffer(u64 addr, u32 size);
    // The resident compute buffer holding [addr, addr + size), up to date with CPU writes, for drawing from directly.
    GpuBuf* ResidentBuffer(u64 addr, u64 size);
    // Non-indexed quads with indirect arguments (particles): a one-thread compute pass turns the arguments into
    // those of an indexed draw over a fixed quad->triangle index list, so nothing waits on the GPU.
    bool PrepareQuadIndirect(GpuBuf& args, u32 off);
    ComPtr<ID3D11ComputeShader> quad_args_cs_;
    ComPtr<ID3D11Buffer> quad_args_buf_, quad_index_buf_;
    ComPtr<ID3D11UnorderedAccessView> quad_args_uav_;
    void Reupload(GpuBuf& b, bool all, u32 from = 0); // all && from: only the new tail [from, size)
    // Applies finished readbacks in order; `wait` blocks for all of them, `until` for those of one buffer.
    void PollReadbacks(bool wait, const GpuBuf* until = nullptr);
    void ApplyReadback(GpuBuf& b, const u8* now, u32 size, u32 serial, const u32* mask = nullptr, u32 pages = 0);
    void QueueReadback(GpuBuf& b);
    void FlushGpuBuf(GpuBuf& b); // results of `b` into guest memory now (blocking)
    bool gpu_dirty_any_ = false;
    u32 draws_since_poll_ = 0;
    // Shader-stage bindings last set on the context (VS, PS), to skip redundant Set* calls.
    struct StageBinds {
        ID3D11Buffer* cb[14];
        u32 cb_first[14], cb_num[14]; // ranges of cb[0..12] when bound from the constant ring
        ID3D11ShaderResourceView* srv[48];
        ID3D11SamplerState* smp[16];
    };
    StageBinds binds_[2]{};
    u64 binds_epoch_ = ~0ull;
    // What the context's fixed-function and shader stages hold (consecutive draws mostly share it): state is
    // set only when it differs. Filled with 0xFF (matches nothing) whenever the context may have changed.
    struct PipeState {
        ID3D11BlendState* blend;
        float blend_color[4];
        ID3D11DepthStencilState* dss;
        u32 stencil_ref;
        ID3D11RasterizerState* rs;
        ID3D11InputLayout* layout;
        ID3D11VertexShader* vs;
        ID3D11PixelShader* ps;
        ID3D11GeometryShader* gs;
        D3D11_VIEWPORT vp;
        D3D11_RECT scissor;
        ID3D11Buffer* vb[32];
        UINT vb_stride[32], vb_offset[32];
        bool valid;
    };
    PipeState pipe_{};
    void InvalidatePipe() {
        std::memset(&pipe_, 0xFF, sizeof(pipe_));
        pipe_.valid = true;
    }
    ID3D11RenderTargetView* last_rtvs_[8]{};
    ID3D11DepthStencilView* last_dsv_ = nullptr;
    void InvalidateBinds() { binds_epoch_ = ~0ull; }
    // Guest index and vertex buffers kept on the host GPU between draws. Pages the CPU rewrites (dirty channel 2)
    // are re-uploaded; a buffer that is rewritten nearly every use is "streaming" and goes back to per-draw uploads.
    struct GeomBuf {
        u64 addr = 0;
        u32 size = 0;
        ComPtr<ID3D11Buffer> buf;
        std::vector<GpuBuf::CpuRange> cpu_ranges;
        u32 seen = 0;                            // Memory::ClearSerial after its own tracking
        std::vector<std::pair<u32, u64>> edges;  // (offset, content hash) of the pages it has only a part of
        u32 dirty_streak = 0;
        bool streaming = false;
        u64 last_use = 0, first_seen = ~0ull;
        DXGI_FORMAT index_format = DXGI_FORMAT_UNKNOWN; // index buffers: format and vertex range
        u32 min_v = 0, max_v = 0, index_size = 0;
    };
    common::U64Map<GeomBuf> index_cache_, vertex_cache_;
    // Last upload per (stage, constant buffer slot), to skip re-uploading identical contents.
    struct CbShadow {
        u64 addr = 0;
        std::vector<u8> data;
        ID3D11Buffer* buf = nullptr;
        ID3D11ShaderResourceView* raw = nullptr;
        u32 cb_size = 0; // bytes in `buf` (less than data.size() for a dynamically indexed buffer)
        bool by_address = false; // the raw view is DrawContext::RawByAddress's (data not kept here)
        u32 first = 0, num = 0; // range of `buf` (constant ring), 0/0 for a whole buffer
        u64 gen = 0;            // ring generation of that range
    };
    static constexpr u32 kRawByAddressMin = 16384;
    CbShadow cb_shadow_[160];
    GeomBuf* CachedIndices(u64 addr, u32 count, u32 index_size, bool strip);
    GeomBuf* CachedVertices(u64 addr, u32 size);
    // Creates/refreshes `b` from guest memory: true when usable (not streaming). `fill` re-reads all of it.
    bool RefreshGeometry(GeomBuf& b, D3D11_BIND_FLAG bind, bool& fill);
    common::U64Map<HostShader*> compute_by_key_; // program address ^ launch shape -> shader
    u64 dispatches_ = 0;
    float pick_x_ = 0, pick_y_ = 0;
    struct PixelReq {
        u64 va;
        u32 x, y;
    };
    std::mutex pixel_mutex_;
    std::vector<PixelReq> pixel_reqs_;
    Surface* GetColorSurface(u32 index);
    Surface* GetDepthSurface();
    Surface* GetSurface(u64 gpu_va, u32 width, u32 height, u32 format, bool depth, u32 tile_mode = 0);
    void BindRenderTargets(Surface** colors, u32 count, Surface* depth);

    ID3D11Device* dev_;
    ID3D11DeviceContext* ctx_;
    common::U64Map<std::unique_ptr<Surface>> surfaces_;
    u64 frame_counter_ = 0;
    Surface* bound_[9]{}; // colour targets 0-7 and depth of the draw being set up
    u64 draw_serial_ = 0;
    u64 surface_writes_ = 1;
    u32 res_scale_ = 3;  // what screen-sized targets are created at, in thirds: base_scale_ x the SSAA factor
    u32 base_scale_ = 3; // the render scale in thirds (resolution_scale / auto)
    int applied_aa_ = 0; // anti_aliasing as last applied
    u32 ScaleFor(int anti_aliasing) const;
    // The internal scale (thirds) the upscaler renders at for the output height and upscale_quality, 0 when it is off
    // or would not render below the output.
    u32 FsrScale() const;
    u32 output_h_ = 0;
    int applied_upscaler_ = 0, applied_quality_ = -1;
    bool upscaled_ = false; // the frame shown is FSR's output (fsr_out_srv_), not frame_srv_
    Fsr fsr_;
    UpscaleInputs upscale_in_; // depth, camera and motion vectors for temporal upscalers
    // HUD at the output resolution while upscaling: the presented targets (and the depth the HUD draws with) are made
    // at hud_scale_, everything else at the internal scale. The game's single composite draw from its scene target
    // (comp_src_va_) into the presented target then samples the upscaled scene instead (comp_srv_), and the HUD
    // draws after it at full resolution. 0 = off (the final frame is upscaled at present, HUD included).
    u32 HudScale() const;
    bool IsHudSurface(u64 gpu_va) const { return present_vas_.count(gpu_va) || hud_depth_vas_.count(gpu_va); }
    void UpscaleComposite(); // (at the start of a draw into a presented target)
    u32 hud_scale_ = 0;
    float ui_squeeze_ = 0;
    bool hud_dirty_ = false;
    std::set<u64> present_vas_, hud_depth_vas_;
    std::set<u64> comp_srcs_;            // scene targets seen composited (the game alternates two)
    u64 comp_src_va_ = 0, comp_serial_ = 0; // the one upscaled this frame: the most recently written
    ComPtr<ID3D11Texture2D> comp_tex_[3]; // FXAA (internal size), EASU and RCAS output (output size)
    ComPtr<ID3D11RenderTargetView> comp_rtv_[3];
    ComPtr<ID3D11ShaderResourceView> comp_srv_[3];
    u32 comp_in_w_ = 0, comp_in_h_ = 0, comp_out_w_ = 0, comp_out_h_ = 0;
    bool comp_ready_ = false; // comp_srv_[2] holds the upscaled comp_src_va_ at comp_serial_
    // DLSS (upscaler=2): the scene is drawn with a sub-pixel jitter (Halton 2,3, as a D3D11 viewport offset on the
    // draws into the scene depth), DLSS accumulates it at the composite. Off: FSR 1 there instead.
    Dlss dlss_;
    Fsr3 fsr3_; // (upscaler=3: the same inputs as DLSS)
    ComPtr<ID3D11Buffer> up_ring_; // UploadToBuffer's ring
    u32 up_off_ = 0;
    void UploadToBuffer(ID3D11Buffer* dst, const D3D11_BOX& box, const void* src, UploadSite site);
    bool fsr3_logged_ = false;
    u64 fsr3_t_ = 0; // (the last FSR 3 frame: ProfNow)
    bool Temporal() const { return temporal_; }
    bool temporal_ = false;     // this frame's scene draws are jittered for DLSS
    bool temporal_reset_ = true; // DLSS has no usable history (first frame, new sizes, a cut)
    u32 jitter_index_ = 0;
    float jitter_x_ = 0, jitter_y_ = 0; // this frame's offset, input pixels
    bool dlss_logged_ = false;
    // Per-object motion (DLSS): the scene's opaque draws use velocity shader variants that run the vertex program
    // again on last frame's vertex constants (camera and bones) and write current -> previous pixels into RT7.
    ComPtr<ID3D11Texture2D> vel_tex_; // RG16F at the scene's internal size; 65504 = no object motion here
    ComPtr<ID3D11RenderTargetView> vel_rtv_;
    ComPtr<ID3D11ShaderResourceView> vel_srv_;
    u32 vel_w_ = 0, vel_h_ = 0;
    u64 vel_cleared_frame_ = ~0ull;
    bool vel_written_ = false; // this frame drew velocity
    struct DrawCbs {           // a draw's vertex constant buffers 3..12, back to back
        u32 off[10]{}, size[10]{};
        std::vector<u8> data;
    };
    std::unordered_map<u64, DrawCbs> vel_prev_cbs_, vel_cur_cbs_; // by draw (see Draw)
    std::unordered_map<u64, u32> vel_occ_;                        // repeats of a draw key this frame
    u64 vel_draws_ = 0, vel_matched_ = 0;                         // this frame (log)
    std::set<u64> vel_diag_prev_[4], vel_diag_cur_[4];            // MUA3_VEL_KEYS: other match keys, for the log
    std::unordered_map<u64, u32> vel_diag_occ_;
    u64 vel_diag_hits_[4]{}, vel_diag_indirect_ = 0;
    ComPtr<ID3D11ShaderResourceView> frame_raw_srv_; // frame_tex_ through a non-sRGB view (FSR reads gamma-encoded values)
    ComPtr<ID3D11Texture2D> fsr_tex_[2];             // EASU output, RCAS output (the output size)
    ComPtr<ID3D11RenderTargetView> fsr_rtv_[2];
    ComPtr<ID3D11ShaderResourceView> fsr_srv_[2];
    ComPtr<ID3D11ShaderResourceView> fsr_out_srv_; // the RCAS output as the display samples it (like frame_srv_)
    u32 fsr_w_ = 0, fsr_h_ = 0;
    DXGI_FORMAT fsr_dxgi_ = DXGI_FORMAT_UNKNOWN;
    void ApplyAntiAliasing(int anti_aliasing);
    void* new_frame_event_ = nullptr;

    std::unique_ptr<ShaderCache> shaders_;
    std::unique_ptr<TextureCache> textures_;

    ComPtr<ID3D11PixelShader> debug_ps_;
    int debug_mode_ = 0;
    bool trace_draw_ = false;
    u64 last_present_cpu_ = 0;
    std::set<u64> presented_cpu_;
    std::mutex frame_mutex_;
    std::mutex recent_mutex_;
    std::atomic<u64> recent_wanted_{~0ull >> 1}; // frame the overlay last asked for RecentTextures()
    std::vector<RecentTexture> recent_;
    ComPtr<ID3D11Texture2D> frame_tex_;
    ComPtr<ID3D11ShaderResourceView> frame_srv_;
    ComPtr<ID3D11RenderTargetView> frame_rtv_;
    DXGI_FORMAT frame_dxgi_ = DXGI_FORMAT_UNKNOWN;
    PostAA post_aa_;
    GpuPasses gpu_passes_; // MUA3_GPU_PASSES: GPU time per pass
    fs::path passes_report_dir_; // F4 capture written: gpu_passes.txt goes there when the report is ready
    u32 frame_w_ = 0, frame_h_ = 0;
    std::atomic<bool> device_removed_{false};
    bool DeviceGone(); // (context lock held)
    u32 gone_tick_ = 0;
    u64 kept_tex_stats_[4]{}; // the texture cache's counters across a device reset (uploads, reuploads, unchanged, tracked)

    friend class DrawContext;
};

} // namespace gpu
