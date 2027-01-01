#include "gpu/d3d11/renderer_d3d11.h"
#include "gpu/shader/anticipate.h"
#include "core/hle/nvn/nvn_hle.h"
#include "gpu/shader/maxwell_isa.h"

#include <chrono>
#include <cstdio>
#include <sstream>
#include <thread>
#include <emmintrin.h>
#include <unordered_set>
#include <set>

#include <algorithm>

#include <windows.h>
#include <psapi.h>
#include <malloc.h>
#include <d3d11_1.h>
#include <d3d11sdklayers.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>

#include "common/crash.h"
#include "core/hle/hud.h"
#include "core/memory.h"
#include "core/system.h"
#include "core/upscalers.h"
#include "gpu/d3d11/frame_capture.h"
#include "gpu/d3d11/shader_cache.h"
#include "gpu/d3d11/texture_cache.h"
#include "gpu/formats.h"
#include "gpu/gpu.h"

namespace gpu {


namespace {

DXGI_FORMAT Typeless(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SINT: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32G8X24_TYPELESS;
    default: return f;
    }
}

DXGI_FORMAT DepthSrvFormat(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default: return f;
    }
}

D3D11_BLEND BlendFactor(u32 f) {
    if (f & 0x4000) { // GL encoding
        switch (f & 0xBFFF) {
        case 0x0000: return D3D11_BLEND_ZERO;
        case 0x0001: return D3D11_BLEND_ONE;
        case 0x0300: return D3D11_BLEND_SRC_COLOR;
        case 0x0301: return D3D11_BLEND_INV_SRC_COLOR;
        case 0x0302: return D3D11_BLEND_SRC_ALPHA;
        case 0x0303: return D3D11_BLEND_INV_SRC_ALPHA;
        case 0x0304: return D3D11_BLEND_DEST_ALPHA;
        case 0x0305: return D3D11_BLEND_INV_DEST_ALPHA;
        case 0x0306: return D3D11_BLEND_DEST_COLOR;
        case 0x0307: return D3D11_BLEND_INV_DEST_COLOR;
        case 0x0308: return D3D11_BLEND_SRC_ALPHA_SAT;
        case 0x8001: case 0x8003: return D3D11_BLEND_BLEND_FACTOR;
        case 0x8002: case 0x8004: return D3D11_BLEND_INV_BLEND_FACTOR;
        case 0x88F9: return D3D11_BLEND_SRC1_COLOR;
        case 0x88FA: return D3D11_BLEND_INV_SRC1_COLOR;
        case 0x8589: return D3D11_BLEND_SRC1_ALPHA;
        case 0x88FB: return D3D11_BLEND_INV_SRC1_ALPHA;
        }
    }
    switch (f) {
    case 0x01: return D3D11_BLEND_ZERO;
    case 0x02: return D3D11_BLEND_ONE;
    case 0x03: return D3D11_BLEND_SRC_COLOR;
    case 0x04: return D3D11_BLEND_INV_SRC_COLOR;
    case 0x05: return D3D11_BLEND_SRC_ALPHA;
    case 0x06: return D3D11_BLEND_INV_SRC_ALPHA;
    case 0x07: return D3D11_BLEND_DEST_ALPHA;
    case 0x08: return D3D11_BLEND_INV_DEST_ALPHA;
    case 0x09: return D3D11_BLEND_DEST_COLOR;
    case 0x0A: return D3D11_BLEND_INV_DEST_COLOR;
    case 0x0B: return D3D11_BLEND_SRC_ALPHA_SAT;
    case 0x0E: case 0x0F: return D3D11_BLEND_BLEND_FACTOR;
    case 0x10: return D3D11_BLEND_SRC1_COLOR;
    case 0x11: return D3D11_BLEND_INV_SRC1_COLOR;
    case 0x12: return D3D11_BLEND_SRC1_ALPHA;
    case 0x13: return D3D11_BLEND_INV_SRC1_ALPHA;
    default: return D3D11_BLEND_ONE;
    }
}

D3D11_BLEND AlphaFactor(D3D11_BLEND b) {
    switch (b) {
    case D3D11_BLEND_SRC_COLOR: return D3D11_BLEND_SRC_ALPHA;
    case D3D11_BLEND_INV_SRC_COLOR: return D3D11_BLEND_INV_SRC_ALPHA;
    case D3D11_BLEND_DEST_COLOR: return D3D11_BLEND_DEST_ALPHA;
    case D3D11_BLEND_INV_DEST_COLOR: return D3D11_BLEND_INV_DEST_ALPHA;
    case D3D11_BLEND_SRC1_COLOR: return D3D11_BLEND_SRC1_ALPHA;
    case D3D11_BLEND_INV_SRC1_COLOR: return D3D11_BLEND_INV_SRC1_ALPHA;
    default: return b;
    }
}

D3D11_BLEND_OP BlendOp(u32 e) {
    switch (e) {
    case 0x8006: case 1: return D3D11_BLEND_OP_ADD;
    case 0x800A: case 2: return D3D11_BLEND_OP_SUBTRACT;
    case 0x800B: case 3: return D3D11_BLEND_OP_REV_SUBTRACT;
    case 0x8007: case 4: return D3D11_BLEND_OP_MIN;
    case 0x8008: case 5: return D3D11_BLEND_OP_MAX;
    default: return D3D11_BLEND_OP_ADD;
    }
}

D3D11_COMPARISON_FUNC CompareFunc(u32 f) {
    if (f >= 0x200 && f <= 0x207)
        f -= 0x200;
    else if (f >= 1 && f <= 8)
        f -= 1;
    static const D3D11_COMPARISON_FUNC t[] = {D3D11_COMPARISON_NEVER, D3D11_COMPARISON_LESS,
                                              D3D11_COMPARISON_EQUAL, D3D11_COMPARISON_LESS_EQUAL,
                                              D3D11_COMPARISON_GREATER, D3D11_COMPARISON_NOT_EQUAL,
                                              D3D11_COMPARISON_GREATER_EQUAL, D3D11_COMPARISON_ALWAYS};
    return t[f & 7];
}

D3D11_STENCIL_OP StencilOp(u32 o) {
    switch (o) {
    case 0x1E00: case 1: return D3D11_STENCIL_OP_KEEP;
    case 0x0000: case 2: return D3D11_STENCIL_OP_ZERO;
    case 0x1E01: case 3: return D3D11_STENCIL_OP_REPLACE;
    case 0x1E02: case 4: return D3D11_STENCIL_OP_INCR_SAT;
    case 0x1E03: case 5: return D3D11_STENCIL_OP_DECR_SAT;
    case 0x150A: case 6: return D3D11_STENCIL_OP_INVERT;
    case 0x8507: case 7: return D3D11_STENCIL_OP_INCR;
    case 0x8508: case 8: return D3D11_STENCIL_OP_DECR;
    default: return D3D11_STENCIL_OP_KEEP;
    }
}

// Maxwell vertex attribute format register -> DXGI (size bits 21-26, type bits 27-29, BGRA bit 31).
// 1 for UINT, 2 for SINT DXGI formats, 0 otherwise.
int DxgiIntKind(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R8_UINT:
        return 1;
    case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_SINT: case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_SINT:
        return 2;
    default:
        return 0;
    }
}

DXGI_FORMAT AttribFormat(u32 f) {
    const u32 size = (f >> 21) & 0x3F, type = (f >> 27) & 7;
    const bool bgra = f >> 31;
    // type: 1 snorm, 2 unorm, 3 sint, 4 uint, 5 uscaled, 6 sscaled, 7 float
    auto pick = [&](DXGI_FORMAT fl, DXGI_FORMAT un, DXGI_FORMAT sn, DXGI_FORMAT ui, DXGI_FORMAT si) {
        switch (type) {
        case 1: return sn;
        case 2: return un;
        case 3: case 6: return si;
        case 4: case 5: return ui;
        default: return fl;
        }
    };
    constexpr auto U = DXGI_FORMAT_UNKNOWN;
    switch (size) {
    case 0x01: return pick(DXGI_FORMAT_R32G32B32A32_FLOAT, U, U, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_SINT);
    case 0x02: return pick(DXGI_FORMAT_R32G32B32_FLOAT, U, U, DXGI_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32_SINT);
    case 0x04: return pick(DXGI_FORMAT_R32G32_FLOAT, U, U, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32_SINT);
    case 0x12: return pick(DXGI_FORMAT_R32_FLOAT, U, U, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_SINT);
    case 0x03: case 0x05:
        return pick(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_SNORM,
                    DXGI_FORMAT_R16G16B16A16_UINT, DXGI_FORMAT_R16G16B16A16_SINT);
    case 0x0F: return pick(DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_SNORM,
                           DXGI_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16_SINT);
    case 0x1B: return pick(DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_SNORM, DXGI_FORMAT_R16_UINT,
                           DXGI_FORMAT_R16_SINT);
    case 0x0A: case 0x13:
        if (bgra && type == 2)
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        return pick(U, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_UINT,
                    DXGI_FORMAT_R8G8B8A8_SINT);
    case 0x18: return pick(U, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_SNORM, DXGI_FORMAT_R8G8_UINT, DXGI_FORMAT_R8G8_SINT);
    case 0x1D: return pick(U, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_SNORM, DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8_SINT);
    // D3D11 has no signed 10:10:10:2: SNORM/SINT come in as raw UINT bits (the VS variant sign-extends SNORM).
    case 0x30: return type == 2 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R10G10B10A2_UINT;
    case 0x31: return DXGI_FORMAT_R11G11B10_FLOAT;
    default: return U;
    }
}

struct DriverConstants {
    float viewport[4];
    u32 attrib[32][4];
    u32 vbuf[16][4];
    u32 swizzle[32][4];
    u32 misc[4];
    u32 gmem[8][4]; // compute global memory windows: base lo, base hi, size
    u32 image[8][4]; // compute images: base lo, base hi, width | height << 16, depth | mode << 16 | bh << 24 | bd << 28
};

// MUA3_PROFILE: time spent per Draw() section and bytes uploaded, logged every few seconds at Present.
// Section times come from one frame in MUA3_PROFILE_EVERY (default 8): timing every draw cost the GPU thread ~9%.
static const bool g_profile = std::getenv("MUA3_PROFILE") != nullptr;
static const u32 g_prof_every = [] {
    const char* e = std::getenv("MUA3_PROFILE_EVERY");
    return e ? std::max(1, std::atoi(e)) : 8;
}();
static bool g_prof_timing = false; // this frame is timed
static u32 g_prof_timed = 0;       // timed frames since the last report
enum ProfSection { kProfShaders, kProfState, kProfIndex, kProfVertex, kProfCbufs, kProfTextures, kProfResources, kProfSubmit, kProfCount };
static const char* const kProfNames[kProfCount] = {"shaders", "state", "index", "vertex", "cbufs", "textures", "other", "submit"};
static u64 g_prof_ns[kProfCount], g_prof_vb_bytes, g_prof_cb_bytes, g_prof_ib_count, g_prof_draws;
static u64 g_prof_cb_dyn_bytes, g_prof_cb_uploads, g_prof_cb_same; // constant buffers: dynamically indexed bytes, uploads, unchanged
static u64 g_prof_raw_cmp, g_prof_raw_skip; // large raw constant buffers: compared / known unchanged (same memory epoch)
static u64 g_prof_rb_waits, g_prof_rb_wait_ns, g_prof_rb_queued, g_prof_rb_bytes; // compute result copy-backs
static u64 g_prof_resident; // draws reading compute output from the resident copy
static u64 g_prof_rb_pages, g_prof_rb_changed_pages; // copy-back pages compared / found changed
static u64 g_prof_rb_not_ready; // polls that found the oldest copy-back still in flight
static u64 g_prof_track_bytes[3]; // bytes write-protected again per consumer: 0 textures, 1 compute, 2 index/vertex
static u64 g_prof_rb_site[12]; // waits by consumer: 0 compute, 1 texture, 2/3 culling-gs, 4 index, 5 vertex, 6 cbuf, 7 geometry
// The same, counted always (for the F4 capture's gpu_passes.txt): blocking copy-back waits and their CPU time by site.
static u64 g_wait_count[12], g_wait_ns[12];
// GPU-thread CPU time while the F4 report runs: 0 Draw, 1 Dispatch, 2 Present (off otherwise: no clock reads).
static bool g_cpu_on = false;
static u64 g_cpu_ns[3], g_cpu_t0, g_cpu_frame0;
struct CpuSpan {
    u64* acc;
    u64 t0;
    explicit CpuSpan(int i);
    ~CpuSpan();
};
static u64 g_prof_tex_get_ns, g_prof_tex_samp_ns, g_prof_tex_calls;
static u64 g_prof_last = 0;
static int g_prof_section = -1;
static u64 ProfNow() {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    static const u64 freq = (QueryPerformanceFrequency(&f), u64(f.QuadPart));
    return u64(c.QuadPart) * 1000000000ull / freq;
}
CpuSpan::CpuSpan(int i) : acc(g_cpu_on ? &g_cpu_ns[i] : nullptr), t0(acc ? ProfNow() : 0) {}
CpuSpan::~CpuSpan() {
    if (acc)
        *acc += ProfNow() - t0;
}
static void Prof(int section) {
    if (!g_prof_timing)
        return;
    const u64 now = ProfNow();
    if (g_prof_section >= 0)
        g_prof_ns[g_prof_section] += now - g_prof_last;
    g_prof_section = section;
    g_prof_last = now;
}

// At Present: ends this frame's timing and picks whether the next frame is timed.
static void ProfFrame(u64 frame) {
    if (!g_profile)
        return;
    if (g_prof_timing && g_prof_section >= 0)
        g_prof_ns[g_prof_section] += ProfNow() - g_prof_last;
    g_prof_section = -1;
    g_prof_timing = frame % g_prof_every == 0;
    g_prof_timed += g_prof_timing;
}

// Debug switches that change depth state per pixel shader: those draws can't reuse the last state object.
static const bool g_debug_ps_state = std::getenv("MUA3_TESTS_OFF") || std::getenv("MUA3_ZBIAS_PS");

// Direct3D state built from the DrawState, kept until its serial changes.
struct SeenState {
    u32 blend = 0, depth = 0, raster = 0;
    bool blend_vel = false; // the blend state has RT7 as the velocity target (no blending, RG)
    bool depth_on = false;
    float flip = 0;
    ID3D11BlendState* blend_obj = nullptr;
    ID3D11DepthStencilState* depth_obj = nullptr;
    ID3D11RasterizerState* raster_obj = nullptr;
    u64 attr_vs = 0;
    u32 attr_serial = 0;
    ShaderCache::VariantKey attr_key;
    u64 layout_vs = 0;
    u32 layout_serial = 0;
    ID3D11InputLayout* layout = nullptr;
    bool used_buf[16]{};
    bool need_default = false;
};
static SeenState g_seen;

} // namespace

// Per-renderer pooled GPU buffers and state objects.
u32 FormatBytes(DXGI_FORMAT f, bool& bc); // (frame_capture.cpp)

u64 ResourceBytes(ID3D11Resource* r) {
    if (!r)
        return 0;
    D3D11_RESOURCE_DIMENSION dim;
    r->GetType(&dim);
    auto texels = [](DXGI_FORMAT f, u64 w, u64 h, u64 d) -> u64 {
        bool bc = false;
        u64 bpe = FormatBytes(f, bc);
        if (!bpe)
            bpe = (f >= DXGI_FORMAT_R32G32B32_TYPELESS && f <= DXGI_FORMAT_R32G32B32_SINT) ? 12 : 4;
        return bc ? ((w + 3) / 4) * ((h + 3) / 4) * d * bpe : w * h * d * bpe;
    };
    switch (dim) {
    case D3D11_RESOURCE_DIMENSION_BUFFER: {
        D3D11_BUFFER_DESC d;
        static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
        return d.ByteWidth;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
        D3D11_TEXTURE1D_DESC d;
        static_cast<ID3D11Texture1D*>(r)->GetDesc(&d);
        u64 n = 0;
        for (u32 m = 0; m < std::max(d.MipLevels, 1u); m++)
            n += texels(d.Format, std::max(d.Width >> m, 1u), 1, 1);
        return n * d.ArraySize;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
        D3D11_TEXTURE2D_DESC d;
        static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
        u64 n = 0;
        for (u32 m = 0; m < std::max(d.MipLevels, 1u); m++)
            n += texels(d.Format, std::max(d.Width >> m, 1u), std::max(d.Height >> m, 1u), 1);
        return n * d.ArraySize * std::max(d.SampleDesc.Count, 1u);
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
        D3D11_TEXTURE3D_DESC d;
        static_cast<ID3D11Texture3D*>(r)->GetDesc(&d);
        u64 n = 0;
        for (u32 m = 0; m < std::max(d.MipLevels, 1u); m++)
            n += texels(d.Format, std::max(d.Width >> m, 1u), std::max(d.Height >> m, 1u), std::max(d.Depth >> m, 1u));
        return n;
    }
    default:
        return 0;
    }
}

// An object could not be made or mapped: the next DeviceGone asks the device whether it was removed.
static std::atomic<bool> g_object_failed{false};

class DrawContext {
public:
    explicit DrawContext(ID3D11Device* dev) : dev_(dev) {}

    ID3D11Buffer* Constant(u32 slot_key, const void* data, u32 size) {
        size = std::max<u32>(16, common::AlignUp(size, 16));
        auto& b = cbufs_[slot_key];
        if (!b.buf || b.size < size) {
            b.buf.Reset();
            b.size = std::max<u32>(size, 4096);
            D3D11_BUFFER_DESC d{b.size, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
            dev_->CreateBuffer(&d, nullptr, &b.buf);
        }
        Write(b.buf.Get(), data, size);
        return b.buf.Get();
    }
    struct Raw {
        ComPtr<ID3D11Buffer> buf;
        ComPtr<ID3D11ShaderResourceView> srv;
        u32 size = 0;
    };
    ID3D11ShaderResourceView* RawBuffer(u32 slot, const void* data, u32 size) {
        size = std::max<u32>(16, common::AlignUp(size, 16));
        auto& b = raw_[slot];
        if (!b.buf || b.size < size) {
            b.buf.Reset();
            b.srv.Reset();
            b.size = std::max<u32>(u32(common::AlignUp(size, 1 << 16)), 1 << 16);
            D3D11_BUFFER_DESC d{b.size, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE,
                                D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
            dev_->CreateBuffer(&d, nullptr, &b.buf);
            D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = DXGI_FORMAT_R32_TYPELESS;
            sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
            sv.BufferEx = {0, b.size / 4, D3D11_BUFFEREX_SRV_FLAG_RAW};
            dev_->CreateShaderResourceView(b.buf.Get(), &sv, &b.srv);
        }
        Write(b.buf.Get(), data, size);
        return b.srv.Get();
    }
    // A large dynamically indexed constant buffer's raw view, kept per guest address: `src` is uploaded only when it
    // differs from the last upload of that address (`changed`).
    // `epoch` (Gpu::MemEpoch, 0: none): when it is the one the last check of this address saw, the bytes are
    // unchanged without comparing them.
    ID3D11ShaderResourceView* RawByAddress(u64 addr, const u8* src, u32 size, u64 frame, u64 epoch, bool& changed) {
        RawCached& e = raw_by_addr_[addr];
        e.last_use = frame;
        if (epoch && e.epoch == epoch && e.raw.srv && e.data.size() == size) {
            changed = false;
            g_prof_raw_skip++;
            return e.raw.srv.Get();
        }
        g_prof_raw_cmp++;
        e.epoch = epoch;
        changed = !e.raw.srv || e.data.size() != size || std::memcmp(src, e.data.data(), size) != 0;
        if (changed) {
            const u32 n = std::max<u32>(16, common::AlignUp(size, 16));
            if (!e.raw.buf || e.raw.size < n) {
                e.raw.buf.Reset();
                e.raw.srv.Reset();
                e.raw.size = std::max<u32>(u32(common::AlignUp(n, 1 << 16)), 1 << 16);
                D3D11_BUFFER_DESC d{e.raw.size, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE,
                                    D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
                dev_->CreateBuffer(&d, nullptr, &e.raw.buf);
                D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
                sv.Format = DXGI_FORMAT_R32_TYPELESS;
                sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
                sv.BufferEx = {0, e.raw.size / 4, D3D11_BUFFEREX_SRV_FLAG_RAW};
                dev_->CreateShaderResourceView(e.raw.buf.Get(), &sv, &e.raw.srv);
            }
            e.data.assign(src, src + size);
            std::vector<u8> pad;
            if (n != size) { // (sizes are 16-byte multiples in practice)
                pad.assign(n, 0);
                std::memcpy(pad.data(), src, size);
            }
            Write(e.raw.buf.Get(), n != size ? pad.data() : src, n);
        }
        return e.raw.srv.Get();
    }
    // Drops the per-address raw buffers no draw used for `idle` frames.
    void TrimRawByAddress(u64 frame, u64 idle) {
        std::erase_if(raw_by_addr_, [&](auto& kv) { return frame - kv.second.last_use > idle; });
    }
    ID3D11Buffer* Vertex(u32 slot, const void* data, u32 size) {
        auto& b = vbufs_[slot];
        if (!b.buf || b.size < size) {
            b.buf.Reset();
            b.size = std::max<u32>(u32(common::AlignUp(size, 1 << 16)), 1 << 16);
            D3D11_BUFFER_DESC d{b.size, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
            dev_->CreateBuffer(&d, nullptr, &b.buf);
        }
        Write(b.buf.Get(), data, size);
        return b.buf.Get();
    }
    common::U64Map<ComPtr<ID3D11InputLayout>> layouts;
    ComPtr<ID3D11Buffer> default_attrib; // float4(0,0,0,1) for disabled / constant attributes
    ID3D11Buffer* Index(const void* data, u32 size) {
        if (!index_ || index_size_ < size) {
            index_.Reset();
            index_size_ = std::max<u32>(u32(common::AlignUp(size, 1 << 16)), 1 << 16);
            D3D11_BUFFER_DESC d{index_size_, D3D11_USAGE_DYNAMIC, D3D11_BIND_INDEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
            dev_->CreateBuffer(&d, nullptr, &index_);
        }
        Write(index_.Get(), data, size);
        return index_.Get();
    }
    void SetContext(ID3D11DeviceContext* c) {
        ctx_ = c;
        ctx1_.Reset();
        ring_.Reset();
        static const bool off = [] {
            const char* e = std::getenv("MUA3_CB_RING");
            return e && e[0] == '0';
        }();
        D3D11_FEATURE_DATA_D3D11_OPTIONS o{};
        if (off || FAILED(dev_->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &o, sizeof(o))) ||
            !o.ConstantBufferOffsetting || !o.MapNoOverwriteOnDynamicConstantBuffer ||
            FAILED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&ctx1_)))
            ctx1_.Reset();
        if (ctx1_) {
            D3D11_BUFFER_DESC d{kRingBytes, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
            if (FAILED(dev_->CreateBuffer(&d, nullptr, &ring_)))
                ctx1_.Reset(), ring_.Reset();
        }
        ring_off_ = 0;
        ring_discard_ = true; // the first upload starts it with a discard
        geom_.Reset();
        static const bool geom_off = [] {
            const char* e = std::getenv("MUA3_GEOM_RING");
            return e && e[0] == '0';
        }();
        if (!geom_off) {
            D3D11_BUFFER_DESC d{kGeomBytes, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER,
                                D3D11_CPU_ACCESS_WRITE, 0, 0};
            if (FAILED(dev_->CreateBuffer(&d, nullptr, &geom_)))
                geom_.Reset();
        }
        geom_off_ = 0;
        geom_discard_ = true;
        LOG_INFO("Renderer", "draw constant buffers: {}", ctx1_ ? "8 MB ring (no-overwrite maps, bound by offset)" : "one buffer per slot");
    }
    // Per-draw vertex/index data (up to kGeomMax bytes) at a byte offset of the geometry ring; nullptr when it is off
    // or the data is larger (then the per-slot buffers are used).
    static constexpr u32 kGeomMax = 512u << 10;
    ID3D11Buffer* GeomAt(const void* data, u32 size, u32& offset) {
        if (!geom_ || size > kGeomMax)
            return nullptr;
        const u32 n = common::AlignUp(std::max<u32>(size, 16), 16u);
        if (geom_off_ + n > kGeomBytes) // (GeomReserve keeps this from happening inside a draw)
            GeomReserve(kGeomBytes);
        const D3D11_MAP mode = std::exchange(geom_discard_, false) ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE;
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx_->Map(geom_.Get(), 0, mode, 0, &m)))
            return nullptr;
        std::memcpy(static_cast<u8*>(m.pData) + geom_off_, data, size);
        ctx_->Unmap(geom_.Get(), 0);
        offset = geom_off_;
        geom_off_ += n;
        return geom_.Get();
    }
    // Room for one draw's uploads (an index list and 16 vertex streams at most): the ring wraps between draws only.
    void GeomReserve(u32 bytes = 17 * kGeomMax) {
        if (geom_ && geom_off_ + bytes > kGeomBytes) {
            geom_off_ = 0;
            geom_discard_ = true;
        }
    }
    // Draw constant buffers come from the ring (true) and are bound with *SetConstantBuffers1.
    bool Ring() const { return ctx1_ != nullptr; }
    ID3D11DeviceContext1* Ctx1() const { return ctx1_.Get(); }
    // Makes room for `bytes` of uploads (one draw's): wraps the ring now, between draws, rather than in the middle of
    // a draw (that would discard ranges the draw already uses).
    void RingReserve(u32 bytes) {
        if (ctx1_ && ring_off_ + bytes > kRingBytes) {
            FlushConstants(); // (the next map discards)
            ring_off_ = 0;
            ring_gen_++;
            ring_discard_ = true;
        }
    }
    // Ring wraps so far: ranges handed out before the last one no longer hold their data.
    u64 RingGen() const { return ring_gen_; }
    // Unmaps the constant ring if ConstantAt left it mapped: before its ranges are bound or anything draws.
    void FlushConstants() {
        if (ring_ptr_) {
            ctx_->Unmap(ring_.Get(), 0);
            ring_ptr_ = nullptr;
        }
    }
    // `size` bytes as a constant buffer: from the ring (`first`/`num` constants of the returned buffer), or the
    // slot's own buffer (first = num = 0) without one.
    ID3D11Buffer* ConstantAt(u32 slot_key, const void* data, u32 size, u32& first, u32& num) {
        if (!ctx1_) {
            first = num = 0;
            return Constant(slot_key, data, size);
        }
        const u32 n = common::AlignUp(std::max<u32>(size, 16), 256u); // offsets and counts: multiples of 16 constants
        if (ring_off_ + n > kRingBytes) // (RingReserve keeps this from happening inside a draw)
            RingReserve(kRingBytes);
        // The ring stays mapped while a stage's constant buffers are written (FlushConstants unmaps it before they are
        // bound): one Map a stage, not one a buffer (~3% of the GPU thread in the driver, ST030).
        static const bool map_each = std::getenv("MUA3_CB_MAP_EACH") != nullptr; // (A/B: a Map per buffer, as before)
        if (!ring_ptr_) {
            const D3D11_MAP mode = std::exchange(ring_discard_, false) ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE;
            D3D11_MAPPED_SUBRESOURCE m;
            if (FAILED(ctx_->Map(ring_.Get(), 0, mode, 0, &m))) {
                first = num = 0;
                return Constant(slot_key, data, size);
            }
            ring_ptr_ = static_cast<u8*>(m.pData);
        }
        std::memcpy(ring_ptr_ + ring_off_, data, size);
        if (map_each)
            FlushConstants();
        first = ring_off_ / 16;
        num = n / 16;
        ring_off_ += n;
        return ring_.Get();
    }

    template <typename Desc, typename Obj, typename Create>
    Obj* Cached(common::U64Map<ComPtr<Obj>>& map, const Desc& d, Create create) {
        const u64 k = Hash64(&d, sizeof(d));
        auto it = map.find(k);
        if (it != map.end())
            return it->second.Get();
        ComPtr<Obj> o;
        create(&d, &o);
        if (o) // (a failed creation is retried next time rather than remembered)
            map[k] = o;
        return o.Get();
    }
    common::U64Map<ComPtr<ID3D11BlendState>> blend;
    common::U64Map<ComPtr<ID3D11DepthStencilState>> depth;
    common::U64Map<ComPtr<ID3D11RasterizerState>> raster;

private:
    void Write(ID3D11Buffer* b, const void* data, u32 size) {
        // (no buffer: the device was removed under this draw. Map crashed inside d3d11.dll on the null buffer,
        // GitHub #55.)
        D3D11_MAPPED_SUBRESOURCE m;
        if (b && SUCCEEDED(ctx_->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            std::memcpy(m.pData, data, size);
            ctx_->Unmap(b, 0);
        } else {
            g_object_failed = true;
        }
    }
public:
    // MUA3_VRAM_BREAKDOWN: constant buffers (per-slot and the ring), vertex/index streaming buffers, raw (SRV) buffers
    void VramBytes(u64& constant, u64& geometry, u64& raw) const {
        for (auto& [k, b] : cbufs_)
            constant += ResourceBytes(b.buf.Get());
        constant += ResourceBytes(ring_.Get());
        geometry += ResourceBytes(geom_.Get()) + ResourceBytes(index_.Get()) + ResourceBytes(default_attrib.Get());
        for (auto& [k, b] : vbufs_)
            geometry += ResourceBytes(b.buf.Get());
        for (auto& [k, b] : raw_)
            raw += ResourceBytes(b.buf.Get());
        for (auto& [k, b] : raw_by_addr_)
            raw += ResourceBytes(b.raw.buf.Get());
    }

private:
    struct Cb {
        ComPtr<ID3D11Buffer> buf;
        u32 size = 0;
    };
    ID3D11Device* dev_;
    ID3D11DeviceContext* ctx_ = nullptr;
    std::unordered_map<u32, Cb> cbufs_;
    static constexpr u32 kRingBytes = 8u << 20;
    ComPtr<ID3D11DeviceContext1> ctx1_;
    ComPtr<ID3D11Buffer> ring_;
    u32 ring_off_ = 0;
    u64 ring_gen_ = 0;
    bool ring_discard_ = true; // the next map starts a new copy of the ring
    u8* ring_ptr_ = nullptr;   // the ring while ConstantAt keeps it mapped (FlushConstants)
    // (MUA3_RING_HALF=1: 16 MB, the VRAM A/B)
    static inline const u32 kGeomBytes = std::getenv("MUA3_RING_HALF") ? 16u << 20 : 32u << 20;
    ComPtr<ID3D11Buffer> geom_;
    u32 geom_off_ = 0;
    bool geom_discard_ = true;
    std::unordered_map<u32, Raw> raw_;
    struct RawCached {
        Raw raw;
        std::vector<u8> data; // contents of the last upload
        u64 last_use = 0;
        u64 epoch = 0; // Gpu::MemEpoch of the last check
    };
    common::U64Map<RawCached> raw_by_addr_;
    std::unordered_map<u32, Cb> vbufs_;
    ComPtr<ID3D11Buffer> index_;
    u32 index_size_ = 0;
};

static std::unique_ptr<DrawContext> g_dc;
static ID3D11Buffer* g_last_drv_cb = nullptr; // Draw: the driver constants' buffer of the last upload (g_dc's)

std::recursive_mutex& ContextMutex() {
    static std::recursive_mutex m;
    return m;
}

std::atomic<u64>& ContextEpoch() {
    static std::atomic<u64> e{0};
    return e;
}

namespace {
// Sets only the changed span of a binding array (cache `cur` mirrors what the context has).
// Constant buffers bound by range: `set(start, count, buffers, firsts, nums)` for the changed span.
template <typename Set>
void BindCbRanges(ID3D11Buffer** cur, u32* cur_first, u32* cur_num, ID3D11Buffer* const* want, const u32* first,
                  const u32* num, u32 n, Set set) {
    u32 lo = n, hi = 0;
    for (u32 i = 0; i < n; i++)
        if (cur[i] != want[i] || (want[i] && (cur_first[i] != first[i] || cur_num[i] != num[i]))) {
            lo = std::min(lo, i);
            hi = i + 1;
        }
    if (lo >= hi)
        return;
    set(lo, hi - lo, want + lo, first + lo, num + lo);
    for (u32 i = lo; i < hi; i++)
        cur[i] = want[i], cur_first[i] = first[i], cur_num[i] = num[i];
}

template <typename T, typename Set>
void BindRange(T* cur, const T* want_begin, u32 base, u32 n, Set set) {
    u32 lo = n, hi = 0;
    for (u32 i = 0; i < n; i++)
        if (cur[base + i] != want_begin[i]) {
            lo = std::min(lo, i);
            hi = i + 1;
        }
    if (lo >= hi)
        return;
    set(base + lo, hi - lo, want_begin + lo);
    for (u32 i = lo; i < hi; i++)
        cur[base + i] = want_begin[i];
}
} // namespace

D3D11Renderer::D3D11Renderer(ID3D11Device* dev, ID3D11DeviceContext* ctx) : dev_(dev), ctx_(ctx) {
    new_frame_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    shaders_ = std::make_unique<ShaderCache>(dev);
    // DLSS chosen and likely to run: also prewarm the velocity variants earlier DLSS sessions drew.
    shaders_->prewarm_velocity = (core::Sys().Cfg().upscaler == 2 && Dlss::Likely(dev)) || core::Sys().Cfg().upscaler == 3;
    shaders_->Prewarm();
    textures_ = std::make_unique<TextureCache>(dev, ctx, *this);
    gpu_passes_.Init(dev, ctx);
    g_dc = std::make_unique<DrawContext>(dev);
    g_dc->SetContext(ctx);
    if (const char* t = std::getenv("MUA3_TRACE_DRAWS"))
        trace_draws_ = std::atoi(t);
    // Test aid: MUA3_AA_AT=<seconds>=<mode>,... changes anti_aliasing while the game runs (as the Graphics menu does).
    if (const char* e = std::getenv("MUA3_AA_AT"))
        std::thread([plan = std::string(e)] {
            const auto t0 = std::chrono::steady_clock::now();
            std::istringstream in(plan);
            for (std::string item; std::getline(in, item, ',');) {
                int at = 0, mode = 0;
                if (std::sscanf(item.c_str(), "%d=%d", &at, &mode) != 2)
                    continue;
                std::this_thread::sleep_until(t0 + std::chrono::seconds(at));
                LOG_INFO("Renderer", "test: anti_aliasing -> {}", mode);
                core::Sys().UpdateConfig([mode](core::Config& c, bool) { c.anti_aliasing = mode; });
            }
        }).detach();
    // For the menus: DLSS offered where mua3_dlss.dll is installed on an NVIDIA GPU (NGX's own answer corrects it).
    core::SetUpscalerAvailable(core::kUpscalerDlss, Dlss::Likely(dev_));
    core::SetUpscalerAvailable(core::kUpscalerFsr3, fsr3_.Available(dev_));
    if (const char* d = std::getenv("MUA3_DEBUG_PS")) {
        debug_mode_ = std::atoi(d);
        const char* src = "float4 main() : SV_Target0 { return float4(1, 0, 1, 1); }";
        ComPtr<ID3DBlob> code, err;
        if (SUCCEEDED(D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &code, &err)))
            dev_->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &debug_ps_);
    }
}

void D3D11Renderer::ReleaseDevice() {
    std::lock_guard ctx_lock(ContextMutex());
    up_ring_.Reset();
    LOG_INFO("Renderer", "device lost: releasing {} surfaces, {} compute buffers, {} index / {} vertex buffers",
             surfaces_.size(), gbufs_.size(), index_cache_.size(), vertex_cache_.size());
    if (FrameCapture* c = capture_.exchange(nullptr)) // (an F4 capture in progress is dropped)
        (void)c;
    if (textures_) { // (its counters carry over: the logs report deltas of them)
        kept_tex_stats_[0] = textures_->uploads, kept_tex_stats_[1] = textures_->reuploads;
        kept_tex_stats_[2] = textures_->unchanged_rewrites, kept_tex_stats_[3] = textures_->tracked_bytes;
    }
    textures_.reset(); // (joins its upload workers)
    surfaces_.clear();
    std::fill(std::begin(bound_), std::end(bound_), nullptr);
    readbacks_.clear();
    for (auto& b : gbufs_) // (results not copied back yet are lost: the guest keeps what it last saw)
        b->listed = false;
    gbufs_.clear();
    active_.clear();
    active_stale_ = true, active_prune_ = false, gpu_dirty_any_ = false;
    active_lo_ = ~0ull, active_hi_ = 0;
    query_pool_.clear();
    mask_pool_.clear();
    staging_pool_.clear();
    diff_cs_.Reset(), diff_mask_.Reset(), diff_cb_.Reset(), diff_mask_uav_.Reset();
    diff_mask_pages_ = 0;
    quad_args_cs_.Reset(), quad_args_buf_.Reset(), quad_index_buf_.Reset(), quad_args_uav_.Reset();
    index_cache_.clear();
    vertex_cache_.clear();
    for (auto& sh : cb_shadow_)
        sh = CbShadow{};
    std::memset(binds_, 0, sizeof(binds_));
    InvalidateBinds();
    InvalidatePipe();
    std::fill(std::begin(last_rtvs_), std::end(last_rtvs_), nullptr);
    last_dsv_ = nullptr;
    for (auto& q : frame_queries_)
        q.Reset();
    debug_ps_.Reset();
    {
        std::lock_guard lk(recent_mutex_);
        recent_.clear();
    }
    {
        std::lock_guard lk(frame_mutex_);
        frame_tex_.Reset(), frame_srv_.Reset(), frame_rtv_.Reset(), frame_raw_srv_.Reset();
        frame_w_ = frame_h_ = 0;
        for (int i = 0; i < 2; i++)
            fsr_tex_[i].Reset(), fsr_rtv_[i].Reset(), fsr_srv_[i].Reset();
        fsr_out_srv_.Reset();
        fsr_w_ = fsr_h_ = 0;
        upscaled_ = false;
    }
    post_aa_ = PostAA{};
    fsr_ = Fsr{};
    upscale_in_.Reset();
    dlss_.Reset();
    fsr3_.Reset();
    temporal_ = false;
    temporal_reset_ = true;
    vel_tex_.Reset(), vel_rtv_.Reset(), vel_srv_.Reset();
    vel_w_ = vel_h_ = 0;
    vel_prev_cbs_.clear(), vel_cur_cbs_.clear(), vel_occ_.clear();
    for (int i = 0; i < 3; i++)
        comp_tex_[i].Reset(), comp_rtv_[i].Reset(), comp_srv_[i].Reset();
    comp_in_w_ = comp_in_h_ = comp_out_w_ = comp_out_h_ = 0;
    comp_ready_ = false;
    gpu_passes_.ReleaseDevice();
    g_dc.reset();
    g_last_drv_cb = nullptr;
    // Everything the draw path keeps from the old device, the input layout included: a layout kept here was bound
    // again by the first draw on the new device with the same vertex program and format (an object of the old
    // device: the access violation inside the driver after a device reset, GitHub #6).
    g_seen = SeenState{};
    g_seen.blend = g_seen.depth = g_seen.raster = ~0u;
}

void D3D11Renderer::RestoreDevice(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    std::lock_guard ctx_lock(ContextMutex());
    dev_ = dev;
    ctx_ = ctx;
    shaders_->ResetDevice(dev);
    textures_ = std::make_unique<TextureCache>(dev, ctx, *this);
    textures_->uploads = kept_tex_stats_[0], textures_->reuploads = kept_tex_stats_[1];
    textures_->unchanged_rewrites = kept_tex_stats_[2], textures_->tracked_bytes = kept_tex_stats_[3];
    gpu_passes_.Init(dev, ctx);
    g_dc = std::make_unique<DrawContext>(dev);
    g_dc->SetContext(ctx);
    if (debug_mode_) {
        const char* src = "float4 main() : SV_Target0 { return float4(1, 0, 1, 1); }";
        ComPtr<ID3DBlob> code, err;
        if (SUCCEEDED(D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &code, &err)))
            dev_->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &debug_ps_);
    }
    device_removed_ = false;
    device_resets_++;
    LOG_INFO("Renderer", "device restored: caches rebuilt on the new device (textures and buffers reload from guest memory)");
}

D3D11Renderer::~D3D11Renderer() {
    if (new_frame_event_)
        CloseHandle(static_cast<HANDLE>(new_frame_event_));
}

u32 D3D11Renderer::TextureScale(u64 gpu_va, bool tex2d) {
    if (!tex2d)
        return 1;
    const Surface* s = FindSurfaceByGpu(gpu_va);
    return s && s->srv ? s->scale3 : 0;
}

static std::atomic<u64> g_upload_bytes[kUpSites]{};
// (#8) Buffer uploads through a dynamic ring (Map NO_OVERWRITE, DISCARD on wrap) and CopySubresourceRegion instead of
// UpdateSubresource, whose data the AMD driver copies per call while the GPU is behind (a player's RX 6800 grew to
// 65 GB of host memory). MUA3_UPLOAD_RING=0: UpdateSubresource as before (A/B).
void D3D11Renderer::UploadToBuffer(ID3D11Buffer* dst, const D3D11_BOX& box, const void* src, UploadSite site) {
    u32 n = box.right - box.left, dst_off = box.left;
    CountUpload(site, n);
    static const bool off = [] {
        const char* e = std::getenv("MUA3_UPLOAD_RING");
        return e && e[0] == '0';
    }();
    static const u32 kRing = std::getenv("MUA3_RING_HALF") ? 16u << 20 : 32u << 20; // (MUA3_RING_HALF=1: the VRAM A/B)
    if (!off && !up_ring_) {
        D3D11_BUFFER_DESC d{kRing, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        if (FAILED(dev_->CreateBuffer(&d, nullptr, &up_ring_)))
            up_ring_.Reset();
        up_off_ = kRing; // (the first map discards)
    }
    const u8* p = static_cast<const u8*>(src);
    while (n) {
        if (off || !up_ring_) {
            const D3D11_BOX b{dst_off, 0, 0, dst_off + n, 1, 1};
            ctx_->UpdateSubresource(dst, 0, &b, p, n, n);
            return;
        }
        const u32 chunk = std::min(n, kRing / 2);
        u32 at = u32(common::AlignUp(up_off_, 16));
        D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
        if (u64(at) + chunk > kRing)
            at = 0, mode = D3D11_MAP_WRITE_DISCARD;
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx_->Map(up_ring_.Get(), 0, mode, 0, &m))) {
            up_ring_.Reset(); // (falls back to UpdateSubresource for good)
            continue;
        }
        std::memcpy(static_cast<u8*>(m.pData) + at, p, chunk);
        ctx_->Unmap(up_ring_.Get(), 0);
        const D3D11_BOX b{at, 0, 0, at + chunk, 1, 1};
        ctx_->CopySubresourceRegion(dst, 0, dst_off, 0, 0, up_ring_.Get(), 0, &b);
        up_off_ = at + chunk;
        p += chunk, dst_off += chunk, n -= chunk;
    }
}

void CountUpload(UploadSite site, u64 bytes) { g_upload_bytes[site].fetch_add(bytes, std::memory_order_relaxed); }
// Once a minute, when anything went through UpdateSubresource: how much, by call site.
static void LogUploads() {
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(60))
        return;
    const double secs = std::chrono::duration<double>(now - last).count();
    last = now;
    u64 b[kUpSites], total = 0;
    for (int i = 0; i < kUpSites; i++)
        total += (b[i] = g_upload_bytes[i].exchange(0, std::memory_order_relaxed));
    if (!total)
        return;
    auto mb = [&](u64 v) { return double(v) / (1 << 20); };
    LOG_INFO("Renderer", "uploads (buffers through {}, textures through UpdateSubresource), last {:.0f} s: {:.1f} MB/s (compute sync {:.0f} MB, compute merge {:.0f}, "
                         "geometry {:.0f}, whole buffers {:.0f}, texture parts {:.0f}, whole textures {:.0f}, texture reuse {:.0f})",
             std::getenv("MUA3_UPLOAD_RING") && std::getenv("MUA3_UPLOAD_RING")[0] == '0' ? "UpdateSubresource" : "the upload ring",
             secs, mb(total) / secs, mb(b[kUpComputeSync]), mb(b[kUpComputeMerge]), mb(b[kUpGeometry]), mb(b[kUpBufferWhole]),
             mb(b[kUpTexturePartial]), mb(b[kUpTextureWhole]), mb(b[kUpTextureReuse]));
}

// MUA3_MEM_BREAKDOWN=1: the process's committed memory by kind (VirtualQuery over the whole address space), the largest
// private allocations outside the guest's reservation, and our own big holders (Steam Deck: ~8 GB at the title).
// MUA3_VRAM_BREAKDOWN=1: video memory by kind, every 10 s, from the descriptions of what we hold; the rest of DXGI's
// figure is the driver's and the upscalers' own (DLSS / FSR 3 internals, the swap chain, shader objects' code).
u64 D3D11Renderer::EvictSurfacesBefore(u64 before, u64& count) {
    u64 bytes = 0;
    count = 0;
    for (auto it = surfaces_.begin(); it != surfaces_.end();) {
        Surface* s = it->second.get();
        const bool kept = present_vas_.count(s->gpu_va) || hud_depth_vas_.count(s->gpu_va) || s->gpu_va == comp_src_va_;
        if (!kept && std::max(s->last_use, s->last_seen) < before) {
            bytes += ResourceBytes(s->tex.Get()) + ResourceBytes(s->sub_tex.Get()) + ResourceBytes(s->copy_tex.Get());
            count++;
            it = surfaces_.erase(it);
        } else
            ++it;
    }
    if (count) { // (binding caches compare raw pointers: forget them)
        for (auto& b : bound_)
            b = nullptr;
        for (auto& r : last_rtvs_)
            r = nullptr;
        last_dsv_ = nullptr;
        InvalidateBinds();
    }
    return bytes;
}

void D3D11Renderer::EvictIdle() {
    static const double idle_s = [] {
        const char* e = std::getenv("MUA3_EVICT_IDLE_S");
        return e ? std::atof(e) : 10.0;
    }();
    if (idle_s <= 0 || capture_)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (const u32 seq = shader::StageSeq(); seq != evict_stage_seq_) {
        evict_stage_seq_ = seq;
        stage_mark_ = {now, frame_counter_, textures_->Frame()};
        stage_pending_ = seq != 0 && stage_mark_.frame > 0;
    }
    if (frame_marks_.empty() || now - frame_marks_.back().t >= std::chrono::seconds(1))
        frame_marks_.push_back({now, frame_counter_, textures_->Frame()});
    else
        return; // (once a second)
    if (stage_pending_ && now - stage_mark_.t >= std::chrono::seconds(5)) {
        // the previous stage's set: not used since the new stage's first area file was read
        stage_pending_ = false;
        u64 tn = 0, rn = 0, rb = 0;
        const u64 tb = textures_->EvictBefore(stage_mark_.tex_frame, tn);
        rb = EvictSurfacesBefore(stage_mark_.frame, rn);
        LOG_INFO("Renderer", "new stage {}: released the previous one's {} textures ({:.1f} MB), {} render targets ({:.1f} MB)",
                 shader::CurrentStage().second, tn, tb / 1048576.0, rn, rb / 1048576.0);
    }
    // the newest mark at least idle_s old: anything not used since its frame has been idle that long
    const auto limit = now - std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(idle_s));
    const FrameMark* mark = nullptr;
    while (frame_marks_.size() >= 2 && frame_marks_[1].t <= limit)
        frame_marks_.pop_front();
    if (frame_marks_.front().t <= limit)
        mark = &frame_marks_.front();
    if (!mark)
        return;
    constexpr u64 kMinFrames = 600;
    const u64 rt_before = std::min(mark->frame, frame_counter_ > kMinFrames ? frame_counter_ - kMinFrames : 0);
    const u64 tex_now = textures_->Frame();
    const u64 tex_before = std::min(mark->tex_frame, tex_now > kMinFrames ? tex_now - kMinFrames : 0);
    u64 tex_n = 0;
    const u64 tex_bytes = tex_before ? textures_->EvictBefore(tex_before, tex_n) : 0;
    u64 rt_n = 0;
    const u64 rt_bytes = rt_before ? EvictSurfacesBefore(rt_before, rt_n) : 0;
    if (tex_n || rt_n)
        LOG_INFO("Renderer", "released after {:.0f} s unused: {} textures ({:.1f} MB), {} render targets ({:.1f} MB)", idle_s,
                 tex_n, tex_bytes / 1048576.0, rt_n, rt_bytes / 1048576.0);
}

void D3D11Renderer::LogVramBreakdown() {
    static const bool on = std::getenv("MUA3_VRAM_BREAKDOWN") != nullptr;
    if (!on)
        return;
    static auto last = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (last != std::chrono::steady_clock::time_point{} && now - last < std::chrono::seconds(10))
        return;
    last = now;
    auto mb = [](u64 v) { return double(v) / 1048576.0; };
    constexpr u64 kIdle = 600; // frames (10 s at 60 fps): what a "not used for a while" eviction could free
    // textures
    const TextureCache::VramStats tv = textures_->Vram(kIdle);
    // render targets: the guest's surfaces (with their sub-region and hazard copies), and our own full-screen targets
    u64 rt = 0, rt_idle = 0, rt_extra = 0, rt_n = 0, rt_idle_n = 0, rt_depth = 0;
    for (auto& [k, s] : surfaces_) {
        const u64 b = ResourceBytes(s->tex.Get()) + ResourceBytes(s->sub_tex.Get()) + ResourceBytes(s->copy_tex.Get());
        rt += b, rt_n++;
        if (s->depth)
            rt_depth += b;
        if (frame_counter_ - s->last_use >= kIdle)
            rt_idle += b, rt_idle_n++;
    }
    for (auto& t : comp_tex_)
        rt_extra += ResourceBytes(t.Get());
    for (auto& t : fsr_tex_)
        rt_extra += ResourceBytes(t.Get());
    rt_extra += ResourceBytes(vel_tex_.Get()) + ResourceBytes(frame_tex_.Get());
    // buffers
    u64 compute = 0, compute_prev = 0, geom_cache = 0, cb = 0, geom_stream = 0, raw = 0, staging = 0, misc = 0;
    for (auto& b : gbufs_)
        compute += ResourceBytes(b->buf.Get()), compute_prev += ResourceBytes(b->prev.Get());
    for (auto* cache : {&index_cache_, &vertex_cache_})
        for (auto& [k, g] : *cache)
            geom_cache += ResourceBytes(g.buf.Get());
    if (g_dc)
        g_dc->VramBytes(cb, geom_stream, raw);
    for (auto& b : staging_pool_)
        staging += ResourceBytes(b.Get());
    for (auto& b : mask_pool_)
        staging += ResourceBytes(b.Get());
    for (auto& r : readbacks_)
        staging += ResourceBytes(r.staging.Get()) + ResourceBytes(r.mask.Get());
    misc += ResourceBytes(up_ring_.Get()) + ResourceBytes(quad_args_buf_.Get()) + ResourceBytes(quad_index_buf_.Get()) +
            ResourceBytes(diff_mask_.Get()) + ResourceBytes(diff_cb_.Get());
    // DXGI's figure
    u64 cur = 0, budget = 0, sys = 0;
    {
        Microsoft::WRL::ComPtr<IDXGIDevice> dd;
        Microsoft::WRL::ComPtr<IDXGIAdapter> ad;
        Microsoft::WRL::ComPtr<IDXGIAdapter3> ad3;
        DXGI_QUERY_VIDEO_MEMORY_INFO vm{}, sm{};
        if (SUCCEEDED(dev_->QueryInterface(IID_PPV_ARGS(&dd))) && SUCCEEDED(dd->GetAdapter(&ad)) && SUCCEEDED(ad.As(&ad3)) &&
            SUCCEEDED(ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vm))) {
            ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &sm);
            cur = vm.CurrentUsage, budget = vm.Budget, sys = sm.CurrentUsage;
        }
    }
    const u64 bufs = compute + compute_prev + geom_cache + cb + geom_stream + raw + staging + misc;
    const u64 ours = tv.bytes + tv.staging_bytes + rt + rt_extra + bufs;
    LOG_INFO("VRAM", "frame {}: DXGI in use {:.0f} MB (budget {:.0f} MB, system-memory segment {:.0f} MB); ours {:.0f} MB, "
                     "the rest (driver, DLSS/FSR 3 internals, swap chain, shader code) {:.0f} MB",
             frame_counter_, mb(cur), mb(budget), mb(sys), mb(ours), cur > ours ? mb(cur - ours) : 0.0);
    LOG_INFO("VRAM", "  textures {:.0f} MB in {} (idle 10 s+: {:.0f} MB in {}; updatable {:.0f} MB), staging {:.0f} MB",
             mb(tv.bytes), tv.count, mb(tv.idle_bytes), tv.idle_count, mb(tv.updatable_bytes), mb(tv.staging_bytes));
    LOG_INFO("VRAM", "  render targets {:.0f} MB in {} surfaces (depth {:.0f} MB; idle 10 s+: {:.0f} MB in {}), "
                     "upscale/AA/velocity/frame {:.0f} MB",
             mb(rt), rt_n, mb(rt_depth), mb(rt_idle), rt_idle_n, mb(rt_extra));
    LOG_INFO("VRAM", "  buffers {:.0f} MB: compute {:.0f} (+{:.0f} diff copies) in {}, cached index/vertex {:.0f} in {}, "
                     "constant {:.0f}, streamed vertex/index {:.0f}, raw {:.0f}, readback staging {:.0f}, upload ring etc {:.0f}",
             mb(bufs), mb(compute), mb(compute_prev), gbufs_.size(), mb(geom_cache), index_cache_.size() + vertex_cache_.size(),
             mb(cb), mb(geom_stream), mb(raw), mb(staging), mb(misc));
    LOG_INFO("VRAM", "  shaders: {} programs, {} driver objects live", shaders_->Count(), shaders_->live_objects.load());
}

void D3D11Renderer::LogMemoryBreakdown() {
    static const bool on = std::getenv("MUA3_MEM_BREAKDOWN") != nullptr;
    if (!on)
        return;
    static auto last = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (last != std::chrono::steady_clock::time_point{} && now - last < std::chrono::seconds(30))
        return;
    last = now;
    const u8* gbase = G().Mem().Base();
    const u8* gend = gbase + core::layout::kSpaceEnd;
    u64 guest = 0, image_exe = 0, image_other = 0, mapped = 0, priv = 0, priv_small = 0, regions = 0;
    u64 res_guest = 0, res_image = 0, res_mapped = 0, res_priv = 0; // resident (in the working set)
    std::map<const void*, u64> alloc; // private allocations outside the guest space: allocation base -> committed
    std::map<const void*, std::pair<u64, u64>> maps; // mapped views: allocation base -> (committed, resident)
    // Pages in the working set, region by region (QueryWorkingSetEx, at most 64K pages a call)
    static std::vector<PSAPI_WORKING_SET_EX_INFORMATION> ws;
    auto resident = [&](const u8* b, u64 n) {
        u64 r = 0;
        for (u64 off = 0; off < n;) {
            const u64 pages = std::min<u64>((n - off) >> 12, 65536);
            if (!pages)
                break;
            ws.resize(pages);
            for (u64 i = 0; i < pages; i++)
                ws[i].VirtualAddress = const_cast<u8*>(b + off + (i << 12));
            if (QueryWorkingSetEx(GetCurrentProcess(), ws.data(), DWORD(pages * sizeof(ws[0]))))
                for (u64 i = 0; i < pages; i++)
                    r += ws[i].VirtualAttributes.Valid ? 4096 : 0;
            off += pages << 12;
        }
        return r;
    };
    HMODULE exe = GetModuleHandleW(nullptr);
    MEMORY_BASIC_INFORMATION mbi;
    for (const u8* p = nullptr; VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi);) {
        regions++;
        const u8* next = static_cast<const u8*>(mbi.BaseAddress) + mbi.RegionSize;
        if (mbi.State == MEM_COMMIT) {
            const u64 n = mbi.RegionSize;
            const u8* b = static_cast<const u8*>(mbi.BaseAddress);
            const u64 r = resident(b, n);
            if (b >= gbase && b < gend)
                guest += n, res_guest += r;
            else if (mbi.Type == MEM_IMAGE)
                (mbi.AllocationBase == exe ? image_exe : image_other) += n, res_image += r;
            else if (mbi.Type == MEM_MAPPED) {
                mapped += n, res_mapped += r;
                maps[mbi.AllocationBase].first += n;
                maps[mbi.AllocationBase].second += r;
            } else {
                priv += n, res_priv += r;
                alloc[mbi.AllocationBase] += n;
            }
        }
        if (next <= p)
            break;
        p = next;
    }
    std::vector<std::pair<u64, const void*>> big;
    for (auto& [b, n] : alloc) {
        if (n >= (16u << 20))
            big.push_back({n, b});
        else
            priv_small += n;
    }
    std::sort(big.rbegin(), big.rend());
    std::string top;
    for (size_t i = 0; i < big.size() && i < 12; i++)
        top += fmt::format(" {:p}:{}MB", big[i].second, big[i].first >> 20);
    // our own holders
    u64 snap = 0, snap_prev = 0;
    for (auto& b : gbufs_)
        snap += b->snapshot.capacity(), snap_prev += b->prev_capacity;
    u64 geom_ranges = 0;
    for (auto& [k, g] : index_cache_)
        geom_ranges += g.cpu_ranges.capacity() * sizeof(GpuBuf::CpuRange);
    for (auto& [k, g] : vertex_cache_)
        geom_ranges += g.cpu_ranges.capacity() * sizeof(GpuBuf::CpuRange);
    auto mb = [](u64 v) { return v >> 20; };
    LOG_INFO("Memory", "committed by kind: guest {} MB, mua3.exe image {} MB, other images {} MB, mapped {} MB, other private "
                       "{} MB ({} MB in allocations under 16 MB; {} regions)", mb(guest), mb(image_exe), mb(image_other),
             mb(mapped), mb(priv), mb(priv_small), regions);
    LOG_INFO("Memory", "  largest private allocations outside the guest:{}", top.empty() ? " none" : top);
    LOG_INFO("Memory", "  resident (in RAM): guest {} MB, images {} MB, mapped {} MB, other private {} MB", res_guest >> 20,
             res_image >> 20, res_mapped >> 20, res_priv >> 20);
    {
        std::vector<std::pair<u64, const void*>> mv;
        for (auto& [base, cr] : maps)
            mv.push_back({cr.first, base});
        std::sort(mv.rbegin(), mv.rend());
        std::string names;
        for (size_t i = 0; i < mv.size() && i < 8; i++) {
            wchar_t path[MAX_PATH]{};
            GetMappedFileNameW(GetCurrentProcess(), const_cast<void*>(mv[i].second), path, MAX_PATH);
            std::wstring w(path);
            const size_t slash = w.find_last_of(L"\\/");
            const std::wstring tail = slash == std::wstring::npos ? w : w.substr(slash + 1);
            names += fmt::format(" {}:{}MB({}MB resident)", std::string(tail.begin(), tail.end()).empty() ? "(anonymous)"
                                                                                                          : std::string(tail.begin(), tail.end()),
                                 mv[i].first >> 20, maps[mv[i].second].second >> 20);
        }
        LOG_INFO("Memory", "  largest mapped views:{}", names.empty() ? " none" : names);
    }
    // the process's heaps (HeapSummary): which one holds the small allocations ("other private" under 16 MB): the
    // CRT's (ours: malloc / new), the process default heap, or one a driver made
    // HeapSummary is resolved at run time, and not used under Wine / Proton: Wine exports it as a stub that aborts the
    // game when called (GetProcAddress still finds it), so there the heaps line is skipped
    using HeapSummaryFn = BOOL(WINAPI*)(HANDLE, DWORD, LPHEAP_SUMMARY);
    static const auto heap_summary = [] {
        if (GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version"))
            return HeapSummaryFn(nullptr);
        return reinterpret_cast<HeapSummaryFn>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "HeapSummary")));
    }();
    if (heap_summary) {
        HANDLE heaps[128];
        const DWORD n = std::min<DWORD>(GetProcessHeaps(128, heaps), 128);
        const HANDLE crt = reinterpret_cast<HANDLE>(_get_heap_handle()), def = GetProcessHeap();
        std::vector<std::tuple<u64, u64, HANDLE>> hv; // committed, allocated, heap
        u64 total_c = 0, total_a = 0;
        for (DWORD i = 0; i < n; i++) {
            HEAP_SUMMARY hs{};
            hs.cb = sizeof(hs);
            if (heap_summary(heaps[i], 0, &hs)) { // (BOOL: nonzero = success)
                hv.push_back({u64(hs.cbCommitted), u64(hs.cbAllocated), heaps[i]});
                total_c += hs.cbCommitted, total_a += hs.cbAllocated;
            }
        }
        std::sort(hv.rbegin(), hv.rend());
        std::string hs_txt;
        for (size_t i = 0; i < hv.size() && i < 6; i++) {
            const HANDLE h = std::get<2>(hv[i]);
            hs_txt += fmt::format(" {}{:p}:{}/{}MB", h == crt ? "CRT " : h == def ? "default " : "", (void*)h,
                                  std::get<1>(hv[i]) >> 20, std::get<0>(hv[i]) >> 20);
        }
        ULONG info = ~0u;
        HeapQueryInformation(crt, HeapCompatibilityInformation, &info, sizeof(info), nullptr);
        LOG_INFO("Memory", "  heaps: {} of them, {} MB allocated of {} MB committed; largest (allocated/committed):{}; CRT heap "
                           "type {} (0 standard, 2 low-fragmentation)", n, total_a >> 20, total_c >> 20, hs_txt, info);
        // MUA3_MEM_HISTO=1 (debug, locks the CRT heap while it walks): busy blocks by size class, count and MB
        static const bool histo = std::getenv("MUA3_MEM_HISTO") != nullptr;
        if (histo) {
            constexpr int kClasses = 12; // < 256 B, < 1 KB, < 4 KB, < 16 KB, < 64 KB, < 256 KB, < 1 MB, < 4 MB, < 16 MB, < 64 MB, more
            static const u64 bounds[kClasses - 1] = {256, 1 << 10, 4 << 10, 16 << 10, 64 << 10, 256 << 10, 1 << 20, 4 << 20,
                                                     16 << 20, 64 << 20, 256ull << 20};
            u64 cnt[kClasses]{}, bytes[kClasses]{}, free_bytes = 0;
            const auto t0 = std::chrono::steady_clock::now();
            if (HeapLock(crt)) {
                PROCESS_HEAP_ENTRY e{};
                while (HeapWalk(crt, &e)) {
                    if (e.wFlags & PROCESS_HEAP_ENTRY_BUSY) {
                        int c = 0;
                        while (c < kClasses - 1 && e.cbData >= bounds[c])
                            c++;
                        cnt[c]++, bytes[c] += e.cbData;
                    } else if (!(e.wFlags & (PROCESS_HEAP_REGION | PROCESS_HEAP_UNCOMMITTED_RANGE)))
                        free_bytes += e.cbData;
                }
                HeapUnlock(crt);
            }
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            static const char* names[kClasses] = {"<256B", "<1K", "<4K", "<16K", "<64K", "<256K", "<1M", "<4M", "<16M", "<64M", "<256M", ">=256M"};
            std::string h;
            for (int c = 0; c < kClasses; c++)
                if (cnt[c])
                    h += fmt::format(" {}:{}x/{}MB", names[c], cnt[c], bytes[c] >> 20);
            LOG_INFO("Memory", "  CRT heap blocks (count/MB):{}; free inside the heap {} MB ({:.0f} ms walk)", h, free_bytes >> 20, ms);
        }
    }
    LOG_INFO("Memory", "  ours: compute buffers {} ({} MB CPU snapshots, {} MB GPU diff copies), index/vertex caches {}/{}, "
                       "surfaces {}, shaders {}", gbufs_.size(), mb(snap), mb(snap_prev), index_cache_.size(),
             vertex_cache_.size(), surfaces_.size(), shaders_ ? shaders_->Count() : 0);
}

Surface* D3D11Renderer::FindSurfaceByGpu(u64 gpu_va) {
    auto it = surfaces_.find(gpu_va);
    if (it == surfaces_.end())
        return nullptr;
    it->second->last_seen = frame_counter_; // (sampled: not idle)
    return it->second.get();
}

Surface* D3D11Renderer::FindSurfaceByCpu(u64 cpu_va) {
    Surface* best = nullptr;
    for (auto& [k, s] : surfaces_)
        if (s->cpu_va == cpu_va && !s->depth && (!best || s->last_use > best->last_use))
            best = s.get();
    return best;
}


namespace {
// MUA3_NVN_LEARN=1: log how the emulated path resolves surfaces, texture handles and constant buffers by GPU
// address, so the NVN driver's conventions can be learned by joining with the NVN model (docs/native_renderer_plan.md).
bool LearnEnabled() { // MUA3_NVN_LEARN=1: the ~60 ms after MUA3_NVN_DUMP wrote a frame (that frame's GPU work)
    static const bool on = std::getenv("MUA3_NVN_LEARN") != nullptr;
    return on && std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now().time_since_epoch())
                         .count() < hle::nvn::g_learn_until_ms;
}
bool LearnOnce(u64 key) {
    static std::mutex m;
    static std::unordered_set<u64> seen;
    std::lock_guard lk(m);
    return seen.size() < 4000 && seen.insert(key).second;
}
} // namespace

// Supersampling (anti_aliasing 2-4: SSAA 2x/3x/4x per axis) multiplies the render scale; the frame shown is resolved
// back to the render scale (PostAA::Downsample). The product is capped (kMaxScale: VRAM), the factor dropped first.
static u32 SsaaFactor(int anti_aliasing) { return anti_aliasing >= 2 && anti_aliasing <= 4 ? u32(anti_aliasing) : 1; }
constexpr u32 kMaxScale = 12; // (in thirds: 4x)

void D3D11Renderer::SetResolutionScale3(u32 s) {
    base_scale_ = std::clamp<u32>(s, 3, kMaxScale);
    applied_aa_ = core::Sys().Cfg().anti_aliasing;
    applied_upscaler_ = core::Sys().Cfg().upscaler;
    applied_quality_ = core::Sys().Cfg().upscale_quality;
    res_scale_ = ScaleFor(applied_aa_);
    if (const u32 fs = FsrScale())
        LOG_INFO("Renderer", "{}: rendering at {:.3g}x of the guest frame, upscaled to {} px high",
                 applied_upscaler_ == 3 ? "FSR 3.1 (FSR 1 where it can't run)" : applied_upscaler_ == 2 ? "DLSS (FSR 1 where it can't run)" : "FSR 1",
                 fs / 3.0, output_h_);
}

u32 D3D11Renderer::FsrScale() const {
    const auto& cfg = core::Sys().Cfg();
    if (cfg.upscaler < 1 || !output_h_) // (FSR 1 and DLSS render at the same scales)
        return 0;
    // Ultra Quality 1.3x, Quality 1.5x, Balanced 1.7x, Performance 2.0x, to the nearest third of the guest's frame
    // (the scale unit shaders are built for; below 1x needs translator v32): at 1440p that is 1080p (Ultra Quality,
    // Quality) or 720p, at 4K 1800p, 1440p, 1440p or 1080p, at 1080p 720p (Balanced, Performance).
    static constexpr float kRatio[4] = {1.3f, 1.5f, 1.7f, 2.0f};
    const float guest = cfg.docked ? 1080.0f : 720.0f;
    const u32 s = std::clamp<u32>(u32(std::lround(float(output_h_) / kRatio[std::clamp(cfg.upscale_quality, 0, 3)] * 3.0f / guest)),
                                  2, kMaxScale);
    return float(s) * guest / 3.0f < float(output_h_) ? s : 0;
}

// A velocity variant (ShaderCache::VariantKey::velocity): it writes the draw's motion to RT7.
static bool IsVelocity(const HostShader* s) { return s && s->velocity; }

u32 D3D11Renderer::HudScale() const {
    static const bool off = [] {
        const char* e = std::getenv("MUA3_FSR_HUD");
        return e && e[0] == '0';
    }();
    const u32 fs = FsrScale();
    if (off || !fs)
        return 0;
    const float guest = core::Sys().Cfg().docked ? 1080.0f : 720.0f;
    const u32 hs = std::min<u32>(u32(std::lround(float(output_h_) * 3.0f / guest)), kMaxScale);
    return hs > fs ? hs : 0;
}

void D3D11Renderer::UpscaleComposite() {
    // This frame's scene: of the targets seen composited, the one written last.
    Surface* src = nullptr;
    for (u64 va : comp_srcs_)
        if (Surface* c = FindSurfaceByGpu(va); c && c->srv && !c->depth && c->scale3 != hud_scale_ &&
                                               (!src || c->write_serial > src->write_serial))
            src = c;
    if (!src)
        return;
    if (src->gpu_va != comp_src_va_)
        comp_src_va_ = src->gpu_va, comp_ready_ = false;
    if (comp_ready_ && comp_serial_ == src->write_serial)
        return; // (already upscaled: a later HUD draw)
    const u32 iw = src->Scaled(src->width), ih = src->Scaled(src->height);
    const u32 ow = (src->width * hud_scale_ + 2) / 3, oh = (src->height * hud_scale_ + 2) / 3;
    if (!comp_tex_[2] || comp_in_w_ != iw || comp_in_h_ != ih || comp_out_w_ != ow || comp_out_h_ != oh) {
        for (int i = 0; i < 3; i++) {
            comp_tex_[i].Reset(), comp_rtv_[i].Reset(), comp_srv_[i].Reset();
            D3D11_TEXTURE2D_DESC td{};
            td.Width = i ? ow : iw;
            td.Height = i ? oh : ih;
            td.MipLevels = td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; // (the scene target is float: R11G11B10)
            td.SampleDesc.Count = 1;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | (i == 2 ? D3D11_BIND_UNORDERED_ACCESS : 0u);
            if (FAILED(dev_->CreateTexture2D(&td, nullptr, &comp_tex_[i])) ||
                FAILED(dev_->CreateRenderTargetView(comp_tex_[i].Get(), nullptr, &comp_rtv_[i])) ||
                FAILED(dev_->CreateShaderResourceView(comp_tex_[i].Get(), nullptr, &comp_srv_[i]))) {
                comp_tex_[2].Reset();
                comp_ready_ = false;
                return;
            }
        }
        comp_in_w_ = iw, comp_in_h_ = ih, comp_out_w_ = ow, comp_out_h_ = oh;
        LOG_INFO("Renderer", "FSR 1: scene {}x{} -> {}x{}, HUD drawn at {}x{}", iw, ih, ow, oh, ow, oh);
    }
    // DLSS: the jittered scene, its depth and the camera motion vectors, accumulated at the output size.
    if (temporal_) {
        upscale_in_.Resolve();
        Surface* d = upscale_in_.Noted() ? FindSurfaceByGpu(upscale_in_.DepthVa()) : nullptr;
        if (d && d->depth && d->srv && d->Scaled(d->width) == iw && d->Scaled(d->height) == ih &&
            upscale_in_.BuildMotion(dev_, ctx_, d->srv.Get(), iw, ih,
                                    vel_written_ && vel_w_ == iw && vel_h_ == ih ? vel_srv_.Get() : nullptr)) {
            if (core::Sys().Cfg().upscaler == 3) {
                Fsr3::Frame g;
                g.color = src->srv.Get();
                g.depth = d->srv.Get();
                g.motion = upscale_in_.Motion();
                g.output = comp_tex_[2].Get();
                g.in_w = iw, g.in_h = ih, g.out_w = ow, g.out_h = oh;
                g.jitter_x = jitter_x_, g.jitter_y = jitter_y_;
                if (!upscale_in_.DepthToView(g.depth_to_view)) { // (no camera: a 60 degree view, 0.1 to 1000)
                    g.depth_to_view[0] = 1000.0f / 999.9f, g.depth_to_view[1] = -100.0f / 999.9f;
                    g.depth_to_view[2] = 0.5774f * float(iw) / float(ih), g.depth_to_view[3] = 0.5774f;
                }
                g.sharpness = float(std::clamp(core::Sys().Cfg().sharpness, 0, 100)) / 100.0f;
                const u64 now = ProfNow();
                g.frame_ms = fsr3_t_ ? float(double(now - fsr3_t_) / 1e6) : 16.7f;
                fsr3_t_ = now;
                g.reset = temporal_reset_;
                ContextEpoch()++;
                if (fsr3_.Evaluate(dev_, ctx_, g)) {
                    fsr_.CopyAlpha(dev_, ctx_, src->srv.Get(), comp_rtv_[2].Get(), ow, oh); // (the layer's alpha)
                    temporal_reset_ = false;
                    comp_ready_ = true;
                    comp_serial_ = src->write_serial;
                    return;
                }
            }
            Dlss::Frame f;
            f.color = src->tex.Get();
            f.depth = d->tex.Get();
            f.motion = upscale_in_.MotionTex();
            f.output = comp_tex_[2].Get();
            f.in_w = iw, f.in_h = ih, f.out_w = ow, f.out_h = oh;
            static const float sign = std::getenv("MUA3_DLSS_JITTER_SIGN") ? float(std::atof(std::getenv("MUA3_DLSS_JITTER_SIGN"))) : 1.0f;
            f.jitter_x = jitter_x_ * sign, f.jitter_y = jitter_y_ * sign;
            f.reset = temporal_reset_;
            f.quality = core::Sys().Cfg().upscale_quality;
            ContextEpoch()++;
            if (core::Sys().Cfg().upscaler == 2 && dlss_.Evaluate(dev_, ctx_, f)) {
                fsr_.CopyAlpha(dev_, ctx_, src->srv.Get(), comp_rtv_[2].Get(), ow, oh); // (the layer's alpha)
                temporal_reset_ = false;
                comp_ready_ = true;
                comp_serial_ = src->write_serial;
                return;
            }
        }
    }
    ID3D11ShaderResourceView* in = src->srv.Get();
    if (applied_aa_ == 1 && post_aa_.Fxaa(dev_, ctx_, in, comp_rtv_[0].Get(), iw, ih, false)) // (FXAA before EASU)
        in = comp_srv_[0].Get();
    const float stops = float(100 - std::clamp(core::Sys().Cfg().sharpness, 0, 100)) / 50.0f;
    comp_ready_ = fsr_.Run(dev_, ctx_, in, iw, ih, comp_rtv_[1].Get(), comp_srv_[1].Get(), comp_rtv_[2].Get(), ow, oh, stops);
    comp_serial_ = src->write_serial;
    ContextEpoch()++;
}

u32 D3D11Renderer::ScaleFor(int anti_aliasing) const {
    if (const u32 fs = FsrScale()) // (no supersampling while upscaling)
        return fs;
    u32 f = SsaaFactor(anti_aliasing);
    while (f > 1 && base_scale_ * f > kMaxScale)
        f--;
    return base_scale_ * f;
}

// The anti-aliasing setting changed (read at every present): a new supersampling factor drops the screen-sized
// targets, which the next frame creates again at the new scale (their contents start over from guest memory).
void D3D11Renderer::ApplyAntiAliasing(int anti_aliasing) {
    applied_aa_ = anti_aliasing;
    const u32 scale = ScaleFor(anti_aliasing);
    if (scale == res_scale_)
        return;
    const size_t before = surfaces_.size();
    std::erase_if(surfaces_, [](const auto& kv) { return kv.second->screen_like; });
    LOG_INFO("Renderer", "anti-aliasing {}: internal scale {}x -> {}x ({} screen-sized targets dropped)", anti_aliasing,
             res_scale_ / 3.0, scale / 3.0, before - surfaces_.size());
    res_scale_ = scale;
    std::fill(std::begin(bound_), std::end(bound_), nullptr);
    ContextEpoch()++;
}

Surface* D3D11Renderer::GetSurface(u64 gpu_va, u32 width, u32 height, u32 format, bool depth, u32 tile_mode) {
    if (!gpu_va || !width || !height || width > 16384 || height > 16384)
        return nullptr;
    if (LearnEnabled() && LearnOnce(gpu_va ^ (u64(format) << 48)))
        LOG_INFO("Learn", "surface {:#x} {}x{} format {:#x} depth {}", gpu_va, width, height, format, depth);
    auto it = surfaces_.find(gpu_va);
    if (it != surfaces_.end()) {
        Surface* s = it->second.get();
        if (s->width == width && s->height == height && s->format == format && s->depth == depth) {
            s->last_use = s->last_seen = frame_counter_;
            return s;
        }
        LOG_DEBUG("Renderer", "Surface {:#x} redefined: {}x{} fmt {:#x} -> {}x{} fmt {:#x} (contents dropped)", gpu_va,
                  s->width, s->height, s->format, width, height, format);
        surfaces_.erase(it);
    }
    const RtFormatInfo fi = depth ? ZetaFormat(format) : RtFormat(format);
    if (fi.dxgi == DXGI_FORMAT_UNKNOWN) {
        LOG_WARN("Renderer", "Unknown {} format {:#x}", depth ? "depth" : "color", format);
        return nullptr;
    }
    auto s = std::make_unique<Surface>();
    s->gpu_va = gpu_va;
    s->cpu_va = G().As().Translate(gpu_va);
    s->width = width;
    s->height = height;
    // Resolution scaling applies to screen-shaped targets (the frame and its half/quarter-size passes); shadow
    // maps, lookup tables and other square or tiny targets keep their size.
    const bool screen_like = width >= 240 && height >= 135 && width > height &&
                             std::abs(int(width * 9) - int(height * 16)) <= int(width * 9 / 16);
    s->scale3 = !screen_like ? 3 : hud_scale_ && IsHudSurface(gpu_va) ? hud_scale_ : res_scale_;
    s->screen_like = screen_like;
    if (screen_like) { // (the game's dynamic resolution shows up as new frame-sized targets)
        static std::set<u64> sizes;
        if (sizes.insert((u64(width) << 32) | height).second)
            LOG_INFO("Renderer", "screen-sized target {}x{} (format {:#x}{}) first seen", width, height, format, depth ? ", depth" : "");
    }
    const u32 tw = s->Scaled(width), th = s->Scaled(height);
    s->format = format;
    s->depth = depth;
    s->dxgi = fi.dxgi;
    s->last_use = frame_counter_;
    D3D11_TEXTURE2D_DESC td{tw, th, 1, 1, Typeless(fi.dxgi), {1, 0}, D3D11_USAGE_DEFAULT,
                            UINT(D3D11_BIND_SHADER_RESOURCE | (depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET)),
                            0, 0};
    // A render target is guest memory on the Switch: start from what the guest left there (e.g. values the CPU
    // seeded), deswizzled from the block-linear layout. Pitch-linear targets just start cleared.
    std::vector<u8> initial;
    D3D11_SUBRESOURCE_DATA init{};
    const bool pitch_linear = (tile_mode >> 12) & 1;
    if (!depth && !pitch_linear && s->cpu_va) {
        const u32 bh = (tile_mode >> 4) & 0xF;
        const u64 size = BlockLinearSize(width, height, 1, fi.bpp, bh, 0);
        std::vector<u8> raw(size_t(size), 0);
        if (G().ReadGpuPartial(gpu_va, raw.data(), raw.size()) == raw.size()) {
            initial.resize(size_t(width) * height * fi.bpp);
            Deswizzle(raw.data(), initial.data(), width, height, 1, fi.bpp, bh, 0, width * fi.bpp);
            if (s->scale3 != 3) { // nearest-neighbour upscale of the initial contents
                std::vector<u8> up(size_t(tw) * th * fi.bpp);
                for (u32 y = 0; y < th; y++)
                    for (u32 x = 0; x < tw; x++)
                        std::memcpy(&up[(size_t(y) * tw + x) * fi.bpp],
                                    &initial[(size_t(std::min(y * 3 / s->scale3, height - 1)) * width + std::min(x * 3 / s->scale3, width - 1)) * fi.bpp], fi.bpp);
                initial.swap(up);
            }
            init.pSysMem = initial.data();
            init.SysMemPitch = tw * fi.bpp;
        }
    }
    if (FAILED(dev_->CreateTexture2D(&td, init.pSysMem ? &init : nullptr, &s->tex))) {
        LOG_ERROR("Renderer", "Surface creation failed {}x{} fmt {:#x}", width, height, format);
        return nullptr;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    if (depth) {
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = fi.dxgi;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        dev_->CreateDepthStencilView(s->tex.Get(), &dv, &s->dsv);
        sv.Format = DepthSrvFormat(fi.dxgi);
    } else {
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = fi.dxgi;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        dev_->CreateRenderTargetView(s->tex.Get(), &rv, &s->rtv);
        sv.Format = fi.dxgi;
    }
    dev_->CreateShaderResourceView(s->tex.Get(), &sv, &s->srv);
    LOG_DEBUG("Renderer", "New {} surface {:#x} {}x{} fmt {:#x}", depth ? "depth" : "color", gpu_va, width, height, format);
    Surface* raw = s.get();
    surfaces_[gpu_va] = std::move(s);
    return raw;
}

// The draw may write its depth target: depth writes, or stencil writes (a stencil test with a write mask).
static bool WritesDepthStencil(const DrawState& m) {
    return m.depth_write || (m.stencil_test && m.stencil_write_mask);
}

ID3D11ShaderResourceView* D3D11Renderer::HazardSrv(Surface* s) {
    if (std::find(std::begin(bound_), std::end(bound_), s) == std::end(bound_))
        return nullptr;
    // (#16) The bound depth sampled by a draw that writes no depth or stencil (soft particles, every fight: 7-40
    // whole-target copies a frame, 3-5 ms of GPU time at 4K): bind it read-only and sample it in place, as the
    // Switch does. MUA3_DEPTH_RO=0: a copy, as before.
    static const bool depth_ro = [] {
        const char* e = std::getenv("MUA3_DEPTH_RO");
        return !(e && *e == '0');
    }();
    if (depth_ro && s->depth && s == bound_[8] && s->dsv && s->srv && !WritesDepthStencil(G().State()) &&
        (last_dsv_ == s->dsv.Get() || (s->dsv_ro && last_dsv_ == s->dsv_ro.Get()))) {
        if (!s->dsv_ro && !s->dsv_ro_failed) {
            D3D11_DEPTH_STENCIL_VIEW_DESC dd;
            s->dsv->GetDesc(&dd);
            dd.Flags = D3D11_DSV_READ_ONLY_DEPTH;
            if (dd.Format == DXGI_FORMAT_D24_UNORM_S8_UINT || dd.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
                dd.Flags |= D3D11_DSV_READ_ONLY_STENCIL;
            if (FAILED(dev_->CreateDepthStencilView(s->tex.Get(), &dd, &s->dsv_ro)))
                s->dsv_ro_failed = true;
        }
        if (s->dsv_ro) {
            if (last_dsv_ != s->dsv_ro.Get()) {
                last_dsv_ = s->dsv_ro.Get();
                // (the same pass: target_pass_ stays; D3D drops no SRV for a read-only depth, but start the cache over)
                for (auto& b : binds_)
                    std::fill(std::begin(b.srv), std::end(b.srv), reinterpret_cast<ID3D11ShaderResourceView*>(~uintptr_t(0)));
                ctx_->OMSetRenderTargets(8, last_rtvs_, last_dsv_);
            }
            hazard_in_place_++;
            return s->srv.Get();
        }
    }
    if (!s->copy_tex) {
        D3D11_TEXTURE2D_DESC td;
        s->tex->GetDesc(&td);
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv;
        s->srv->GetDesc(&sv);
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &s->copy_tex)) ||
            FAILED(dev_->CreateShaderResourceView(s->copy_tex.Get(), &sv, &s->copy_srv))) {
            s->copy_tex.Reset();
            return nullptr;
        }
    }
    if (s->copy_serial != s->write_serial) { // only when written since the last copy
        // (#16) On the Switch a draw sees what earlier draws rendered into a texture it samples only after a barrier
        // that invalidates the texture cache; the game puts one between passes. Within a pass with no such barrier
        // since the copy (soft particles and distortion sampling the scene they draw into: 15-40 whole-target copies
        // a frame in fights, 3-5 ms a frame of GPU time at 4K) the copy stays: it is what the game is allowed to
        // see. A new pass (other targets bound) always copies again. MUA3_HAZARD_EVERY_DRAW=1: every write, as before.
        static const bool every_draw = std::getenv("MUA3_HAZARD_EVERY_DRAW") != nullptr;
        const u32 barriers = G().State().texture_barriers;
        if (!every_draw && s->copy_serial && s->copy_barrier == barriers && s->copy_pass == target_pass_) {
            hazard_reused_++;
            return s->copy_srv.Get();
        }
        ctx_->CopyResource(s->copy_tex.Get(), s->tex.Get());
        s->copy_serial = s->write_serial;
        s->copy_barrier = barriers;
        s->copy_pass = target_pass_;
        hazard_copies_++;
        hazard_bytes_ += u64(s->Scaled(s->width)) * s->Scaled(s->height) * 4;
        if (s->depth && !G().State().depth_write && !(G().State().stencil_test && G().State().stencil_write_mask))
            hazard_depth_ro_++;
    }
    return s->copy_srv.Get();
}

Surface* D3D11Renderer::GetColorSurface(u32 i) {
    if (i >= 8)
        return nullptr;
    const auto& t = G().State().color[i];
    if (t.format == 0)
        return nullptr;
    return GetSurface(t.addr, t.width, t.height, t.format, false, t.tile);
}

Surface* D3D11Renderer::GetDepthSurface() {
    const auto& d = G().State().depth;
    if (!d.enabled)
        return nullptr;
    return GetSurface(d.addr, d.width, d.height, d.format, true);
}

void D3D11Renderer::ClearColor(u32 rt, const float color[4]) {
    std::lock_guard ctx_lock(ContextMutex());
    if (DeviceGone())
        return;
    gpu_passes_.Mark(3, [] { return std::string("clears"); });
    clears++;
    if (FrameCapture* c = capture_.load(std::memory_order_relaxed); c && c->Recording())
        c->Clear(fmt::format("\"rt\":{},\"color\":[{},{},{},{}]", rt, color[0], color[1], color[2], color[3]));
    if (Surface* s = GetColorSurface(rt)) {
        FrameCapture* c = capture_.load(std::memory_order_relaxed);
        if (c && c->Recording())
            c->GpuBegin(ctx_);
        ctx_->ClearRenderTargetView(s->rtv.Get(), color);
        if (c && c->Recording())
            c->GpuEnd(ctx_);
        s->write_serial = ++surface_writes_;
    }
}

void D3D11Renderer::ClearDepthStencil(bool depth, bool stencil, float depth_value, u8 stencil_value) {
    std::lock_guard ctx_lock(ContextMutex());
    if (DeviceGone())
        return;
    gpu_passes_.Mark(3, [] { return std::string("clears"); });
    clears++;
    if (FrameCapture* c = capture_.load(std::memory_order_relaxed); c && c->Recording())
        c->Clear(fmt::format("\"depth\":{},\"stencil\":{},\"value\":{},\"stencil_value\":{}", depth, stencil,
                             depth_value, stencil_value));
    if (Surface* s = GetDepthSurface()) {
        const UINT flags = (depth ? D3D11_CLEAR_DEPTH : 0) | (stencil ? D3D11_CLEAR_STENCIL : 0);
        FrameCapture* c = capture_.load(std::memory_order_relaxed);
        if (c && c->Recording())
            c->GpuBegin(ctx_);
        ctx_->ClearDepthStencilView(s->dsv.Get(), flags, depth_value, stencil_value);
        if (c && c->Recording())
            c->GpuEnd(ctx_);
        s->write_serial = ++surface_writes_;
    }
}

// Pages of a buffer the CPU wrote since they were last tracked on `channel`, as (buffer offset, size) runs.
template <class Ranges>
static void CollectCpuWrites(const Ranges& ranges, std::vector<std::pair<u32, u32>>& out, u32 channel = 1, u32 seen = ~0u) {
    auto& mem = G().Mem();
    for (auto& r : ranges) {
        if (!mem.ConsumeDirty(r.cpu, r.size, channel, seen))
            continue;
        for (u64 p = r.cpu & ~0xFFFull; p < r.cpu + r.size; p += 0x1000) {
            const u64 lo = std::max(p, r.cpu), hi = std::min(p + 0x1000, r.cpu + r.size);
            if (mem.ConsumeDirty(lo, hi - lo, channel, seen))
                out.push_back({r.off + u32(lo - r.cpu), u32(hi - lo)});
        }
    }
}

void D3D11Renderer::Reupload(GpuBuf& b, bool all, u32 from) {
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
    // Readbacks issued before this upload must not write their (older) GPU data over these pages.
    b.serial++;
    for (auto [off, n] : runs) {
        n = std::min(n, b.size - off);
        g.ReadGpuPartial(b.addr + off, b.snapshot.data() + off, n);
        const D3D11_BOX box{off, 0, 0, off + n, 1, 1};
        UploadToBuffer(b.buf.Get(), box, b.snapshot.data() + off, kUpComputeSync);
        if (b.prev && off + n <= b.prev_capacity) // (prev follows guest memory)
            ctx_->UpdateSubresource(b.prev.Get(), 0, &box, b.snapshot.data() + off, n, n);
        else
            b.diff_full = true;
        for (u32 p = off >> 12; p <= (off + n - 1) >> 12 && p < b.page_serial.size(); p++)
            b.page_serial[p] = b.serial;
    }
    for (auto& r : b.cpu_ranges)
        g.Mem().TrackWrites(r.cpu, r.size, 1), g_prof_track_bytes[1] += r.size;
    b.stale = false;
}

void D3D11Renderer::FlushGpuBuf(GpuBuf& b) {
    if (b.gpu_dirty)
        QueueReadback(b);
    if (b.in_flight) { // blocks until the GPU has run everything queued before the copy
        const u64 t0 = ProfNow();
        if (g_profile && sync_site_ == 1) { // which textures make the GPU thread wait (first few per buffer)
            static common::U64Map<int> logged;
            if (logged[b.addr]++ < 3)
                LOG_INFO("Profile", "texture lookup waits on compute buffer {:#x}+{:#x} (texture at {:#x})", b.addr, b.size,
                         sync_va_);
        }
        PollReadbacks(true, &b);
        if (sync_site_ < 12)
            g_wait_count[sync_site_]++, g_wait_ns[sync_site_] += ProfNow() - t0;
        if (g_profile)
            g_prof_rb_waits++, g_prof_rb_wait_ns += ProfNow() - t0, g_prof_rb_site[sync_site_]++;
    }
}

D3D11Renderer::GpuBuf* D3D11Renderer::ComputeBuffer(u64 addr, u32 size) {
    GpuBuf* e = nullptr;
    for (auto& b : gbufs_)
        if (b->addr == addr && !b->retired)
            e = b.get();
    // A window inside a larger resident buffer is served by that buffer (the caller binds it with the buffer's own
    // base and size, and the kernel's address lookup lands in the right place). Overlapping windows used to land each
    // other's results on the CPU at every switch: tens of blocking copy-backs per frame in effect-heavy fights.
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
    // nothing waits. (Landing each overlapping buffer's results on the CPU first was a blocking wait per dispatch:
    // ~150 a frame in the Sandman fight.) MUA3_GMEM_MERGE=0: the old way below.
    static const bool merge = [] {
        const char* v = std::getenv("MUA3_GMEM_MERGE");
        return !(v && *v == '0');
    }();
    if (merge && !(e && e->addr <= addr && addr + size <= e->addr + e->size)) {
        u64 lo = addr, hi = addr + u64(size);
        std::vector<GpuBuf*> parts;
        for (bool grew = true; grew;) { // (the union can reach further buffers)
            grew = false;
            for (auto& b : gbufs_) {
                if (b->retired || b->addr >= hi || lo >= b->addr + b->size ||
                    std::find(parts.begin(), parts.end(), b.get()) != parts.end())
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
            nb->capacity = u32(common::AlignUp(nb->size, 1u << 16));
            D3D11_BUFFER_DESC bd{nb->capacity, D3D11_USAGE_DEFAULT,
                                 D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER,
                                 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0};
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R32_TYPELESS;
            ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            ud.Buffer = {0, nb->capacity / 4, D3D11_BUFFER_UAV_FLAG_RAW};
            if (SUCCEEDED(dev_->CreateBuffer(&bd, nullptr, &nb->buf)) &&
                SUCCEEDED(dev_->CreateUnorderedAccessView(nb->buf.Get(), &ud, &nb->uav))) {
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
                for (GpuBuf* b : parts) {
                    if (b->gpu_dirty || b->in_flight) { // results not in guest memory yet: they come from the GPU
                        const D3D11_BOX box{0, 0, 0, b->size, 1, 1};
                        ctx_->CopySubresourceRegion(nb->buf.Get(), 0, u32(b->addr - lo), 0, 0, b->buf.Get(), 0, &box);
                        nb->gpu_dirty = true; // (the merged buffer copies them back; in-flight copy-backs still land)
                    }
                    nb->gpu_written = nb->gpu_written || b->gpu_written;
                    b->gpu_dirty = false;
                    b->retired = true;
                }
                for (auto [o, n] : cpu_runs) {
                    n = std::min(n, nb->size - std::min(o, nb->size));
                    if (!n)
                        continue;
                    const D3D11_BOX box{o, 0, 0, o + n, 1, 1};
                    UploadToBuffer(nb->buf.Get(), box, nb->snapshot.data() + o, kUpComputeMerge);
                }
                if (nb->gpu_dirty) {
                    gpu_dirty_any_ = true;
                    MarkActive(*nb);
                }
                active_stale_ = true;
                nb->last_use = frame_counter_;
                static u64 merges = 0;
                if (++merges <= 8 || (merges & (merges - 1)) == 0)
                    LOG_INFO("Renderer", "compute windows merged ({} so far): {} buffers -> {:#x}+{:#x}", merges, parts.size(), lo,
                             hi - lo);
                GpuBuf* m = nb.get();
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
        static bool warned = false;
        if (!warned) {
            warned = true;
            LOG_WARN("Renderer", "compute buffers overlap: {:#x}+{:#x} and {:#x}+{:#x}", addr, size, b->addr, b->size);
        }
        sync_site_ = 8;
        FlushGpuBuf(*b);
        sync_site_ = 0;
        b->stale = true;
        if (e)
            e->stale = true;
    }
    if (e && size > e->capacity) { // grow on the GPU: the old contents move by a copy, nothing waits
        const u32 capacity = u32(common::AlignUp(size, 1u << 16));
        D3D11_BUFFER_DESC bd{capacity, D3D11_USAGE_DEFAULT,
                             D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER,
                             0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0};
        ComPtr<ID3D11Buffer> nb;
        ComPtr<ID3D11UnorderedAccessView> uav;
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer = {0, capacity / 4, D3D11_BUFFER_UAV_FLAG_RAW};
        if (SUCCEEDED(dev_->CreateBuffer(&bd, nullptr, &nb)) && SUCCEEDED(dev_->CreateUnorderedAccessView(nb.Get(), &ud, &uav))) {
            const D3D11_BOX box{0, 0, 0, e->size, 1, 1};
            ctx_->CopySubresourceRegion(nb.Get(), 0, 0, 0, 0, e->buf.Get(), 0, &box);
            e->buf = nb;
            e->uav = uav;
            e->capacity = capacity;
            e->srvs.clear();
        } else {
            sync_site_ = 10;
            FlushGpuBuf(*e);
            sync_site_ = 0;
            std::erase_if(gbufs_, [&](auto& b) { return b.get() == e; });
            active_stale_ = true;
            e = nullptr;
        }
    }
    if (!e) {
        auto nb = std::make_unique<GpuBuf>();
        nb->addr = addr;
        nb->capacity = u32(common::AlignUp(size, 1u << 16));
        // also a vertex/index buffer: draws read compute results (skinning, particles) straight from here
        D3D11_BUFFER_DESC bd{nb->capacity, D3D11_USAGE_DEFAULT,
                             D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER,
                             0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0};
        if (FAILED(dev_->CreateBuffer(&bd, nullptr, &nb->buf)))
            return nullptr;
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer = {0, nb->capacity / 4, D3D11_BUFFER_UAV_FLAG_RAW};
        dev_->CreateUnorderedAccessView(nb->buf.Get(), &ud, &nb->uav);
        nb->stale = true;
        e = nb.get();
        gbufs_.push_back(std::move(nb));
        // (not active until a kernel writes it)
    }
    e->last_use = frame_counter_;
    if (size > e->size) {
        // Bound larger than before: only the new tail comes from guest memory (the rest holds the kernels'
        // results; re-uploading it all would first have to wait for them to copy back).
        const u32 old = e->size;
        e->size = size;
        if (!e->stale)
            Reupload(*e, true, old);
    }
    if (e->stale) { // full re-upload: the GPU's results have to reach guest memory first
        sync_site_ = 9;
        FlushGpuBuf(*e);
        sync_site_ = 0;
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

// Copy-backs compare on the CPU only the pages a kernel pass flagged as changed since the last copy-back (ST010
// copies back ~12 MB a frame of which ~20 KB change; comparing all of it with the snapshot was ~8% of the GPU
// thread). MUA3_RB_GPUDIFF=0 compares everything as before.
static const bool g_rb_gpudiff = [] {
    const char* e = std::getenv("MUA3_RB_GPUDIFF");
    return !(e && *e == '0');
}();

ComPtr<ID3D11Buffer> D3D11Renderer::DiffPages(GpuBuf& b, u32& pages) {
    pages = (b.size + 0xFFF) >> 12;
    if (!g_rb_gpudiff || b.size < (64u << 10))
        return nullptr;
    auto raw_srv = [&](ID3D11Buffer* buf, u32 bytes, ComPtr<ID3D11ShaderResourceView>& out) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_TYPELESS;
        sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        sv.BufferEx = {0, bytes / 4, D3D11_BUFFEREX_SRV_FLAG_RAW};
        out.Reset();
        return SUCCEEDED(dev_->CreateShaderResourceView(buf, &sv, &out));
    };
    if (!diff_cs_) {
        // One group per page: 256 threads compare 16 bytes each.
        static const char* src =
            "ByteAddressBuffer a : register(t0); ByteAddressBuffer b : register(t1); RWByteAddressBuffer m : register(u0);"
            "cbuffer c : register(b0) { uint pages; uint per_row; uint size; uint pad; };"
            "groupshared uint changed;"
            "[numthreads(256,1,1)] void main(uint3 g : SV_GroupID, uint t : SV_GroupIndex) {"
            "  uint page = g.y * per_row + g.x; if (t == 0) changed = 0; GroupMemoryBarrierWithGroupSync();"
            "  uint off = page * 4096 + t * 16;"
            "  if (page < pages && off < size) { uint4 x = a.Load4(off), y = b.Load4(off); if (any(x != y)) InterlockedOr(changed, 1); }"
            "  GroupMemoryBarrierWithGroupSync(); if (t == 0 && page < pages) m.Store(page * 4, changed); }";
        ComPtr<ID3DBlob> code, err;
        if (FAILED(D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &err)) ||
            FAILED(dev_->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &diff_cs_))) {
            static bool warned = false;
            if (!warned)
                LOG_WARN("Renderer", "copy-back diff shader failed: {}", err ? static_cast<const char*>(err->GetBufferPointer()) : "");
            warned = true;
            return nullptr;
        }
        D3D11_BUFFER_DESC cd{16, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        if (FAILED(dev_->CreateBuffer(&cd, nullptr, &diff_cb_))) {
            diff_cs_.Reset();
            return nullptr;
        }
    }
    // prev: same capacity as the buffer (a new or grown buffer starts over with a full compare)
    if (!b.prev || b.prev_capacity != b.capacity) {
        D3D11_BUFFER_DESC bd{b.capacity, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0,
                             D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
        b.prev.Reset();
        b.prev_capacity = 0;
        if (FAILED(dev_->CreateBuffer(&bd, nullptr, &b.prev)) || !raw_srv(b.prev.Get(), b.capacity, b.prev_srv)) {
            b.prev.Reset();
            return nullptr;
        }
        b.prev_capacity = b.capacity;
        b.diff_full = true;
    }
    if (b.buf_srv_of != b.buf.Get()) { // (the buffer object changes when it grows)
        if (!raw_srv(b.buf.Get(), b.capacity, b.buf_srv))
            return nullptr;
        b.buf_srv_of = b.buf.Get();
    }
    ComPtr<ID3D11Buffer> staging;
    if (!b.diff_full) {
        if (diff_mask_pages_ < pages) {
            const u32 want = std::max<u32>(pages, 4096);
            D3D11_BUFFER_DESC md{want * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
                                 D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
            diff_mask_.Reset();
            diff_mask_uav_.Reset();
            diff_mask_pages_ = 0;
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R32_TYPELESS;
            ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            ud.Buffer = {0, want, D3D11_BUFFER_UAV_FLAG_RAW};
            if (FAILED(dev_->CreateBuffer(&md, nullptr, &diff_mask_)) ||
                FAILED(dev_->CreateUnorderedAccessView(diff_mask_.Get(), &ud, &diff_mask_uav_))) {
                b.diff_full = true; // (prev was not brought up to date)
                return nullptr;
            }
            diff_mask_pages_ = want;
        }
        for (size_t k = 0; k < mask_pool_.size(); k++) {
            D3D11_BUFFER_DESC d;
            mask_pool_[k]->GetDesc(&d);
            if (d.ByteWidth >= pages * 4) {
                staging = std::move(mask_pool_[k]);
                mask_pool_.erase(mask_pool_.begin() + k);
                break;
            }
        }
        if (!staging) {
            D3D11_BUFFER_DESC sd{std::max<u32>(pages, 1024) * 4, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
            if (FAILED(dev_->CreateBuffer(&sd, nullptr, &staging)))
                staging.Reset();
        }
        if (staging) {
            const u32 per_row = std::min<u32>(pages, 65535), rows = (pages + per_row - 1) / per_row;
            D3D11_MAPPED_SUBRESOURCE mp;
            if (SUCCEEDED(ctx_->Map(diff_cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
                const u32 c[4] = {pages, per_row, b.size, 0};
                std::memcpy(mp.pData, c, sizeof(c));
                ctx_->Unmap(diff_cb_.Get(), 0);
            }
            ID3D11UnorderedAccessView* no_uav[shader::kGmemWindows]{};
            ctx_->CSSetUnorderedAccessViews(0, shader::kGmemWindows, no_uav, nullptr);
            ID3D11ShaderResourceView* srvs[2] = {b.buf_srv.Get(), b.prev_srv.Get()};
            ctx_->CSSetShader(diff_cs_.Get(), nullptr, 0);
            ctx_->CSSetShaderResources(0, 2, srvs);
            ctx_->CSSetUnorderedAccessViews(0, 1, diff_mask_uav_.GetAddressOf(), nullptr);
            ctx_->CSSetConstantBuffers(0, 1, diff_cb_.GetAddressOf());
            ctx_->Dispatch(per_row, rows, 1);
            ID3D11ShaderResourceView* no_srv[2]{};
            ctx_->CSSetShaderResources(0, 2, no_srv);
            ctx_->CSSetUnorderedAccessViews(0, 1, no_uav, nullptr);
            const D3D11_BOX mbox{0, 0, 0, pages * 4, 1, 1};
            ctx_->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, diff_mask_.Get(), 0, &mbox);
        }
    }
    // prev = what guest memory holds once this copy-back is applied (a copy-back without flags compares everything,
    // so prev is in step again after it)
    const D3D11_BOX box{0, 0, 0, b.size, 1, 1};
    ctx_->CopySubresourceRegion(b.prev.Get(), 0, 0, 0, 0, b.buf.Get(), 0, &box);
    b.diff_full = false;
    return staging;
}

void D3D11Renderer::QueueReadback(GpuBuf& b) {
    Readback rb{&b, nullptr, b.size, b.serial};
    for (size_t k = 0; k < staging_pool_.size(); k++) {
        D3D11_BUFFER_DESC d;
        staging_pool_[k]->GetDesc(&d);
        if (d.ByteWidth >= b.size) {
            rb.staging = std::move(staging_pool_[k]);
            staging_pool_.erase(staging_pool_.begin() + k);
            break;
        }
    }
    if (!rb.staging) {
        D3D11_BUFFER_DESC sd{b.capacity, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        if (FAILED(dev_->CreateBuffer(&sd, nullptr, &rb.staging)))
            return;
    }
    // (the page flags are copied first: when the data copy has landed, they have too)
    rb.mask = DiffPages(b, rb.pages);
    const D3D11_BOX box{0, 0, 0, b.size, 1, 1};
    ctx_->CopySubresourceRegion(rb.staging.Get(), 0, 0, 0, 0, b.buf.Get(), 0, &box);
    if (!query_pool_.empty()) {
        rb.done = std::move(query_pool_.back());
        query_pool_.pop_back();
    } else {
        const D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        dev_->CreateQuery(&qd, &rb.done);
    }
    if (rb.done)
        ctx_->End(rb.done.Get());
    b.in_flight++;
    b.gpu_dirty = false;
    MarkActive(b);
    g_prof_rb_queued++, g_prof_rb_bytes += b.size;
    readbacks_.push_back(std::move(rb));
}

void D3D11Renderer::ApplyReadback(GpuBuf& b, const u8* now, u32 size, u32 serial, const u32* mask, u32 pages) {
    auto& g = G();
    size = std::min<u32>(size, u32(b.snapshot.size()));
    if (b.apply_full)
        mask = nullptr;
    // CPU writes made meanwhile survive (only words the kernels changed are written); those pages re-upload later.
    CollectCpuWrites(b.cpu_ranges, b.cpu_pages);
    u8* old = b.snapshot.data();
    u32 lo = ~0u, hi = 0;
    // Runs of changed 32-bit words are written back; words are compared four at a time (SSE2), and unchanged pages
    // are skipped with one memcmp. (A memcmp call per word cost the GPU thread ~10% in fights.)
    u32 run = ~0u;
    auto flush = [&](u32 end) {
        g.WriteGpu(b.addr + run, now + run, end - run);
        std::memcpy(old + run, now + run, end - run);
        lo = std::min(lo, run);
        hi = std::max(hi, end);
        run = ~0u;
    };
    auto word = [&](u32 off, bool same) {
        if (!same) {
            if (run == ~0u)
                run = off;
        } else if (run != ~0u) {
            flush(off);
        }
    };
    for (u32 page = 0; page * 0x1000u < size; page++) {
        const u32 pbeg = page * 0x1000u, pend = std::min(size, pbeg + 0x1000u);
        if (page < b.page_serial.size() && b.page_serial[page] > serial)
            continue; // re-uploaded from guest memory after this copy was taken: guest data is newer
        if (mask && page < pages && !mask[page] && (page >= b.mask_acc.size() || !b.mask_acc[page]))
            continue; // the kernels left it as it was at the last copy-back
        if (g_profile)
            g_prof_rb_pages++;
        if (std::memcmp(now + pbeg, old + pbeg, pend - pbeg) == 0)
            continue;
        if (g_profile)
            g_prof_rb_changed_pages++;
        u32 off = pbeg;
        for (; off + 16 <= pend; off += 16) {
            const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i*>(now + off));
            const __m128i y = _mm_loadu_si128(reinterpret_cast<const __m128i*>(old + off));
            const int eq = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(x, y))); // bit i: word i unchanged
            if (eq == 0xF && run == ~0u)
                continue;
            for (int w = 0; w < 4; w++)
                word(off + 4u * w, (eq >> w) & 1);
        }
        for (; off + 4 <= pend; off += 4) {
            u32 p, q;
            std::memcpy(&p, now + off, 4);
            std::memcpy(&q, old + off, 4);
            word(off, p == q);
        }
        if (run != ~0u) // (runs end at page boundaries, as before)
            flush(off);
    }
    b.mask_acc.clear();
    b.apply_full = false;
    if (lo < hi) {
        textures_->Invalidate(b.addr + lo, hi - lo);
        for (auto& r : b.cpu_ranges) // our own writes dirtied the pages
            g.Mem().TrackWrites(r.cpu, r.size, 1), g_prof_track_bytes[1] += r.size;
    }
}

void D3D11Renderer::PollReadbacks(bool wait, const GpuBuf* until) {
    size_t need = wait ? readbacks_.size() : 0;
    if (until)
        for (size_t i = 0; i < readbacks_.size(); i++)
            if (readbacks_[i].b == until)
                need = std::max(need, i + 1);
    while (!readbacks_.empty()) {
        Readback& rb = readbacks_.front();
        // A newer copy of the same buffer supersedes this one (it contains every change made since).
        bool superseded = false;
        for (size_t i = 1; i < readbacks_.size() && !superseded; i++)
            superseded = readbacks_[i].b == rb.b;
        if (superseded) {
            // its changed pages still have to be compared when the newer copy is applied
            D3D11_MAPPED_SUBRESOURCE mm;
            if (!rb.mask || rb.b->apply_full)
                rb.b->apply_full = true;
            else if (SUCCEEDED(ctx_->Map(rb.mask.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mm))) {
                auto& acc = rb.b->mask_acc;
                if (acc.size() < rb.pages)
                    acc.resize(rb.pages, 0);
                const u32* f = static_cast<const u32*>(mm.pData);
                for (u32 p = 0; p < rb.pages; p++)
                    acc[p] |= f[p];
                ctx_->Unmap(rb.mask.Get(), 0);
            } else
                rb.b->apply_full = true;
        } else {
            // Not landed yet and nothing waits for it: ask the event (cheap) instead of trying to map (a driver call).
            if (!need && rb.done) {
                BOOL landed = FALSE;
                if (ctx_->GetData(rb.done.Get(), &landed, sizeof(landed), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_FALSE) {
                    if (g_profile)
                        g_prof_rb_not_ready++;
                    break;
                }
            }
            D3D11_MAPPED_SUBRESOURCE mp, mm;
            const HRESULT hr = ctx_->Map(rb.staging.Get(), 0, D3D11_MAP_READ, need ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &mp);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
                break;
            if (SUCCEEDED(hr)) {
                // (the flags were copied before the data: ready; without them every page is compared)
                const bool masked = rb.mask && SUCCEEDED(ctx_->Map(rb.mask.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mm));
                ApplyReadback(*rb.b, static_cast<const u8*>(mp.pData), rb.size, rb.serial,
                              masked ? static_cast<const u32*>(mm.pData) : nullptr, rb.pages);
                if (masked)
                    ctx_->Unmap(rb.mask.Get(), 0);
                ctx_->Unmap(rb.staging.Get(), 0);
            } else
                rb.b->apply_full = true; // (lost: prev already moved past it)
        }
        if (rb.mask)
            mask_pool_.push_back(std::move(rb.mask));
        if (rb.done)
            query_pool_.push_back(std::move(rb.done));
        rb.b->in_flight--;
        active_prune_ = true; // (finished buffers leave the active list at the next SyncGuest)
        staging_pool_.push_back(std::move(rb.staging));
        readbacks_.pop_front();
        if (need)
            need--;
    }
}

void D3D11Renderer::SyncGuest(u64 gpu_va, u64 size, int site) {
    if (!gpu_dirty_any_ && readbacks_.empty())
        return;
    sync_site_ = site;
    sync_va_ = gpu_va;
    // Only buffers with results in flight or not yet copied can need landing: a list of those, rebuilt when that
    // changes, instead of every resident buffer on each texture / constant / index lookup.
    if (active_stale_) { // a buffer was freed: list the active ones again
        active_.clear();
        for (auto& b : gbufs_) {
            b->listed = b->in_flight || b->gpu_dirty;
            if (b->listed)
                active_.push_back(b.get());
        }
        active_stale_ = false;
        active_prune_ = true; // (recomputes the bounds below)
    }
    if (active_prune_ && !in_sync_) { // copy-backs landed: drop the finished buffers, recompute the bounds
        size_t n = 0;
        active_lo_ = ~0ull, active_hi_ = 0;
        for (GpuBuf* b : active_) {
            if (b->in_flight || b->gpu_dirty) {
                active_[n++] = b;
                active_lo_ = std::min(active_lo_, b->addr);
                active_hi_ = std::max(active_hi_, b->addr + b->size);
            } else
                b->listed = false;
        }
        active_.resize(n);
        active_prune_ = false;
    }
    if (gpu_va >= active_hi_ || gpu_va + size <= active_lo_) { // (most lookups: nowhere near a compute buffer)
        sync_site_ = 0;
        return;
    }
    if (in_sync_) { // (re-entered: use a list of its own)
        const std::vector<GpuBuf*> list = active_;
        for (GpuBuf* b : list)
            if ((b->in_flight || b->gpu_dirty) && gpu_va < b->addr + b->size && b->addr < gpu_va + size)
                FlushGpuBuf(*b);
    } else {
        in_sync_ = true;
        for (size_t i = 0; i < active_.size(); i++) { // (FlushGpuBuf only marks the list stale, never rebuilds it)
            GpuBuf* b = active_[i];
            if ((b->in_flight || b->gpu_dirty) && gpu_va < b->addr + b->size && b->addr < gpu_va + size)
                FlushGpuBuf(*b);
        }
        in_sync_ = false;
    }
    sync_site_ = 0;
}

D3D11Renderer::GpuBuf* D3D11Renderer::ResidentBuffer(u64 addr, u64 size) {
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

bool D3D11Renderer::PrepareQuadIndirect(GpuBuf& args, u32 off) {
    if (!quad_args_cs_) {
        static const char* src =
            "ByteAddressBuffer a : register(t0); RWByteAddressBuffer o : register(u0); "
            "[numthreads(1,1,1)] void main() { uint4 v = a.Load4(0); o.Store4(0, uint4(v.x / 4 * 6, v.y, 0, v.z)); o.Store(16, v.w); }";
        ComPtr<ID3DBlob> code, err;
        if (FAILED(D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &err)) ||
            FAILED(dev_->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &quad_args_cs_)))
            return false;
        D3D11_BUFFER_DESC bd{32, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
                             D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
        if (FAILED(dev_->CreateBuffer(&bd, nullptr, &quad_args_buf_)))
            return false;
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer = {0, 8, D3D11_BUFFER_UAV_FLAG_RAW};
        if (FAILED(dev_->CreateUnorderedAccessView(quad_args_buf_.Get(), &ud, &quad_args_uav_)))
            return false;
        constexpr u32 kQuads = 1u << 17;
        std::vector<u32> idx;
        idx.reserve(size_t(kQuads) * 6);
        for (u32 q = 0; q < kQuads; q++) {
            const u32 b = q * 4;
            idx.insert(idx.end(), {b, b + 1, b + 2, b, b + 2, b + 3});
        }
        D3D11_BUFFER_DESC id{u32(idx.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA sd{idx.data(), 0, 0};
        if (FAILED(dev_->CreateBuffer(&id, &sd, &quad_index_buf_)))
            return false;
    }
    auto& srv = args.srvs[u64(off) | (1ull << 63)]; // raw view of the 16 argument bytes
    if (!srv) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_TYPELESS;
        sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        sv.BufferEx = {off / 4, 4, D3D11_BUFFEREX_SRV_FLAG_RAW};
        if (FAILED(dev_->CreateShaderResourceView(args.buf.Get(), &sv, &srv)))
            return false;
    }
    ID3D11ShaderResourceView* s = srv.Get();
    ID3D11UnorderedAccessView* u = quad_args_uav_.Get();
    ctx_->CSSetShader(quad_args_cs_.Get(), nullptr, 0);
    ctx_->CSSetShaderResources(0, 1, &s);
    ctx_->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
    ctx_->Dispatch(1, 1, 1);
    ID3D11ShaderResourceView* ns = nullptr;
    ID3D11UnorderedAccessView* nu = nullptr;
    ctx_->CSSetShaderResources(0, 1, &ns);
    ctx_->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
    return true;
}

ID3D11ShaderResourceView* D3D11Renderer::ComputeBufferSrv(u64 gpu_va, u64 size, DXGI_FORMAT fmt, u32 bpb) {
    if (!bpb || !size || fmt == DXGI_FORMAT_UNKNOWN)
        return nullptr;
    auto view = [&](GpuBuf& b) -> ID3D11ShaderResourceView* {
        const u64 off = gpu_va - b.addr;
        if (off % bpb)
            return nullptr;
        const u64 key = off | (size << 27) | (u64(fmt) << 56);
        auto& srv = b.srvs[key];
        if (!srv) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = fmt;
            sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            sv.Buffer.FirstElement = u32(off / bpb);
            sv.Buffer.NumElements = u32(size / bpb);
            if (FAILED(dev_->CreateShaderResourceView(b.buf.Get(), &sv, &srv)))
                return nullptr;
        }
        return srv.Get();
    };
    bool overlaps = false;
    for (auto& bp : gbufs_) {
        GpuBuf& b = *bp;
        if (b.retired || !b.gpu_written || gpu_va >= b.addr + b.size || b.addr >= gpu_va + size)
            continue;
        overlaps = true;
        if (gpu_va < b.addr || gpu_va + size > b.addr + b.size)
            continue;
        if ((gpu_va - b.addr) % bpb)
            return nullptr;
        if (ComputeBuffer(b.addr, b.size) != &b) // picks up CPU writes; never reallocates (size fits)
            return nullptr;
        return view(b);
    }
    // A texel buffer that straddles compute buffers (particle pools: 0x6990-byte views across two of them at the
    // Raft): one resident buffer over the range, merged on the GPU, instead of landing the compute results on the
    // CPU for a texture upload (a blocking wait).
    if (overlaps && size <= (64u << 20))
        if (GpuBuf* m = ComputeBuffer(gpu_va, u32(size)); m && m->addr <= gpu_va && gpu_va + size <= m->addr + m->size) {
            m->gpu_written = true; // (its contents are now what the texture reads)
            return view(*m);
        }
    return nullptr;
}

bool D3D11Renderer::RefreshGeometry(GeomBuf& b, D3D11_BIND_FLAG bind, bool& fill) {
    auto& g = G();
    b.last_use = frame_counter_;
    if (b.streaming)
        return false;
    if (!b.buf) { // only cache data drawn again in a later frame (not one-off ring-buffer contents)
        if (b.first_seen == ~0ull || b.first_seen == frame_counter_) {
            b.first_seen = frame_counter_;
            return false;
        }
    }
    SyncGuest(b.addr, b.size, 7);
    fill = !b.buf;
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
            g.Mem().TrackWrites(r.cpu, r.size, 2), g_prof_track_bytes[2] += r.size;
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
        if (++b.dirty_streak >= 8) { // rewritten every frame: stop tracking it
            b.streaming = true;
            b.buf.Reset();
            return false;
        }
        if (bind == D3D11_BIND_INDEX_BUFFER)
            fill = true; // small, and the vertex range has to be recomputed anyway
    } else {
        D3D11_BUFFER_DESC bd{b.size, D3D11_USAGE_DEFAULT, UINT(bind), 0, 0, 0};
        if (FAILED(dev_->CreateBuffer(&bd, nullptr, &b.buf)))
            return false;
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
            g.Mem().TrackWrites(r.cpu, r.size, 2), g_prof_track_bytes[2] += r.size;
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
            n = std::min(n, b.size - off);
            tmp.resize(n);
            g.ReadGpu(b.addr + off, tmp.data(), n);
            const D3D11_BOX box{off, 0, 0, off + n, 1, 1};
            UploadToBuffer(b.buf.Get(), box, tmp.data(), kUpGeometry);
        }
    }
    return true;
}

D3D11Renderer::GeomBuf* D3D11Renderer::CachedIndices(u64 addr, u32 count, u32 index_size, bool strip) {
    if (!count || count > (16u << 20))
        return nullptr;
    const u64 key = addr ^ (u64(count) << 34) ^ (u64(index_size) << 61) ^ (strip ? 1ull << 63 : 0);
    GeomBuf& b = index_cache_[key];
    const u32 size = u32(common::AlignUp(count * std::max<u32>(index_size, 2), 4));
    if (b.addr != addr || b.size != size || b.index_size != index_size) { // new, or a key collision
        b = {};
        b.addr = addr;
        b.size = size;
        b.index_size = index_size;
    }
    bool fill = false;
    if (!RefreshGeometry(b, D3D11_BIND_INDEX_BUFFER, fill))
        return nullptr;
    if (fill) {
        std::vector<u8> raw(size_t(count) * index_size);
        G().ReadGpu(addr, raw.data(), raw.size());
        std::vector<u8> data(b.size, 0);
        u32 lo = ~0u, hi = 0;
        const u32 restart = index_size == 4 ? ~0u : 0xFFFF;
        for (u32 i = 0; i < count; i++) {
            const u32 v = index_size == 1 ? raw[i] : index_size == 2 ? common::Read<u16>(&raw[i * 2]) : common::Read<u32>(&raw[i * 4]);
            if (index_size == 1)
                { const u16 v16 = u16(v); std::memcpy(&data[i * 2], &v16, 2); }
            if (strip && v == restart && index_size != 1)
                continue; // D3D cuts strips at all-ones indices, like Maxwell's primitive restart
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        if (index_size != 1)
            std::memcpy(data.data(), raw.data(), raw.size());
        b.index_format = index_size == 4 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
        b.min_v = lo == ~0u ? 0 : lo;
        b.max_v = lo == ~0u ? 0 : hi;
        const D3D11_BOX box{0, 0, 0, b.size, 1, 1};
        UploadToBuffer(b.buf.Get(), box, data.data(), kUpBufferWhole);
    }
    return &b;
}

D3D11Renderer::GeomBuf* D3D11Renderer::CachedVertices(u64 addr, u32 size) {
    GeomBuf& b = vertex_cache_[addr];
    if (b.size < size) { // new or grew: start over
        const u64 seen = b.first_seen;
        b = {};
        b.first_seen = seen;
        b.addr = addr;
        b.size = u32(common::AlignUp(size, 16));
    }
    bool fill = false;
    if (!RefreshGeometry(b, D3D11_BIND_VERTEX_BUFFER, fill))
        return nullptr;
    if (fill) {
        std::vector<u8> data(b.size, 0);
        G().ReadGpuPartial(addr, data.data(), std::min(size, b.size));
        const D3D11_BOX box{0, 0, 0, b.size, 1, 1};
        UploadToBuffer(b.buf.Get(), box, data.data(), kUpBufferWhole);
    }
    return &b;
}

// Synchronous copy of a GPU buffer's first `size` bytes (debug paths only).
static std::vector<u8> ReadBufferNow(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Buffer* buf, u32 size) {
    std::vector<u8> out;
    D3D11_BUFFER_DESC sd{size, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    ComPtr<ID3D11Buffer> st;
    if (FAILED(dev->CreateBuffer(&sd, nullptr, &st)))
        return out;
    const D3D11_BOX box{0, 0, 0, size, 1, 1};
    ctx->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, buf, 0, &box);
    D3D11_MAPPED_SUBRESOURCE mp;
    if (SUCCEEDED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &mp))) {
        out.assign(static_cast<const u8*>(mp.pData), static_cast<const u8*>(mp.pData) + size);
        ctx->Unmap(st.Get(), 0);
    }
    return out;
}

// MUA3's culling geometry program: for each visible triangle it atomically reserves three slots in an index list
// (counter address at GS c0[0x410], list base at c0[0x420]) and stores the vertex ids as v1, v0, v2. Later draws
// index that list. We keep every triangle (culling is only an optimisation).

// The device was removed (a driver reset, the card taken away): until the UI thread has made a new one
// (platform::Display::RecoverDevice), nothing draws. Creations fail on a removed device, and the calls that followed
// with the missing objects crashed (GitHub #55, report 20261224-003626-b01c3a).
bool D3D11Renderer::DeviceGone() {
    if (device_removed_.load(std::memory_order_relaxed))
        return true;
    if ((++gone_tick_ & 31) && !g_object_failed.load(std::memory_order_relaxed))
        return false;
    g_object_failed = false;
    if (dev_->GetDeviceRemovedReason() == S_OK)
        return false;
    device_removed_ = true;
    return true;
}

void D3D11Renderer::Dispatch(const ComputeLaunch& l) {
    std::lock_guard ctx_lock(ContextMutex());
    if (DeviceGone())
        return;
    const CpuSpan cpu_span(1);
    // (MUA3_GPU_PASSES=2: one pass per compute program and grid instead of one for all dispatches)
    if (gpu_passes_.PerProgram())
        gpu_passes_.Mark((0xC5ull << 56) | (u64(l.program_offset) << 24) ^ (u64(l.grid[0]) << 16) ^ (u64(l.grid[1]) << 8) ^ l.grid[2], [&] {
            return fmt::format("compute {:#x} grid {}x{}x{} block {}x{}x{}", l.program_offset, l.grid[0], l.grid[1], l.grid[2],
                               l.block[0], l.block[1], l.block[2]);
        });
    else
        gpu_passes_.Mark(1, [] { return std::string("compute dispatches"); });
    if (FrameCapture* c = capture_.load(std::memory_order_relaxed); c && c->Recording())
        c->Dispatch(l);
    auto& g = G();
    auto& dc = *g_dc;
    // ---- program and launch shape
    const u64 prog = l.program;
    shader::TranslateOptions opt;
    opt.block[0] = l.block[0];
    opt.block[1] = l.block[1];
    opt.block[2] = l.block[2];
    opt.shared_bytes = l.shared_bytes;
    const u32* const grid = l.grid;
    if (!grid[0] || !grid[1] || !grid[2])
        return;
    // Debug: MUA3_SKIP_CS=<offset hex>,... drops those compute programs.
    static const std::string skip_cs = [] {
        const char* e = std::getenv("MUA3_SKIP_CS");
        return std::string(e ? e : "");
    }();
    if (!skip_cs.empty() && skip_cs.find(fmt::format("{:x}", l.program_offset)) != std::string::npos)
        return;
    const u64 key = prog ^ (u64(opt.block[0]) << 40) ^ (u64(opt.block[1]) << 50) ^ (u64(opt.block[2]) << 56) ^
                    (u64(opt.shared_bytes) << 20);
    HostShader* cs;
    if (auto it = compute_by_key_.find(key); it != compute_by_key_.end()) {
        cs = it->second;
    } else {
        // Compute programs have no SPH: put them behind a zeroed one like the graphics stages expect.
        std::vector<u8> buf(0x50 + 0x40000, 0);
        size_t got = g.ReadGpuPartial(prog, buf.data() + 0x50, 0x40000);
        if (got < 0x10)
            return;
        const size_t whole = shader::ProgramSize(buf.data(), 0x50 + got); // (with the header in front)
        got = WatchCode(prog, whole > 0x50 ? whole - 0x50 : got, buf.data() + 0x50, 0x40000);
        std::vector<u8> cb1;
        if (l.cb_size[1]) { // jump tables for BRX
            cb1.assign(l.cb_size[1], 0);
            g.ReadGpuPartial(l.cb_addr[1], cb1.data(), cb1.size());
            opt.cbuf1 = cb1.data();
            opt.cbuf1_size = u32(cb1.size());
        }
        cs = shaders_->Get(shader::Stage::Compute, buf.data(), 0x50 + got, &opt);
        opt.cbuf1 = nullptr;
        opt.cbuf1_size = 0;
        compute_by_key_[key] = cs;
        code_lo_ = std::min(code_lo_, prog);
        code_hi_ = std::max(code_hi_, prog + got);
    }
    if (cs->state != HostShader::Ready)
        return;
    // ---- constant buffers (QMD slots)
    const u64* const cb_addr = l.cb_addr;
    const u32* const cb_size = l.cb_size;
    // Integer-typed textures need a shader variant, as for draws.
    const u64 tic_base = l.tic_base, tsc_base = l.tsc_base;
    const u32 tex_cb = kTextureHandleCb;
    auto handle_of = [&](const shader::TextureUse& t) {
        u32 h = 0;
        g.ReadGpu(cb_addr[tex_cb] + t.cbuf_offset, &h, 4);
        return h;
    };
    {
        ShaderCache::VariantKey vk;
        for (auto& t : cs->info.textures) {
            if (t.slot >= 32)
                continue;
            TicEntry tic;
            g.ReadGpu(tic_base + u64(handle_of(t) & 0xFFFFF) * 32, tic.w.data(), 32);
            // (#8) only where TextureCache::Get serves the render target itself (plain 2D): a texel buffer at an old
            // surface's address still gets its integer view, so it keeps its integer variant
            if (t.dim == shader::TexDim::Tex2D && !t.array && FindSurfaceByGpu(tic.Address()))
                continue;
            switch (DxgiIntKind(TicFormat(tic.Format(), tic.RType(), tic.Srgb()).dxgi)) {
            case 1: vk.tex_uint |= 1u << t.slot; break;
            case 2: vk.tex_sint |= 1u << t.slot; break;
            default: break;
            }
        }
        // (#8) the global memory helpers over the windows this dispatch binds (the table below), not all 8: a kernel's
        // shape is then far smaller for the driver's compiler. Not with images, which take the windows after these.
        // On AMD GPUs only by default: elsewhere each narrowed kernel's first driver compile is a stall of seconds in
        // the first fights (the variants are new bytecode); AMD's compiler never finished the 8-window kernel at all.
        // [debug] gmem_narrow=0/1 or MUA3_GMEM_NARROW=0/1 overrides (testing).
        static const bool narrow = [&] {
            int mode = core::Sys().Cfg().gmem_narrow;
            if (const char* e = std::getenv("MUA3_GMEM_NARROW"))
                mode = std::atoi(e) ? 1 : 0;
            u32 vendor = 0;
            Microsoft::WRL::ComPtr<IDXGIDevice> dd;
            Microsoft::WRL::ComPtr<IDXGIAdapter> ad;
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(dev_->QueryInterface(IID_PPV_ARGS(&dd))) && SUCCEEDED(dd->GetAdapter(&ad)) && SUCCEEDED(ad->GetDesc(&desc)))
                vendor = desc.VendorId;
            const bool on = mode == 1 || (mode == -1 && vendor == 0x1002);
            LOG_INFO("Renderer", "compute global memory helpers {} (gmem_narrow {}, GPU vendor {:#06x})",
                     on ? "narrowed to the bound windows" : "over all windows", mode, vendor);
            return on;
        }();
        if (narrow && cs->info.uses_gmem && cs->info.images.empty() && cb_size[0] >= 0x310 + 16 * shader::kGmemWindows) {
            u32 table[shader::kGmemWindows][4];
            g.ReadGpu(cb_addr[0] + 0x310, table, sizeof(table));
            for (u32 i = 0; i < shader::kGmemWindows; i++) {
                const u64 a = (u64(table[i][1]) << 32) | table[i][0];
                const u32 size = u32(common::AlignUp(table[i][2], 4));
                if (a && size && size <= (64u << 20))
                    vk.gmem_windows = i + 1;
            }
        }
        cs = shaders_->GetVariant(cs, vk);
        if (cs->state != HostShader::Ready)
            return;
    }
    // [debug] skip_cs=<hash>,... (or MUA3_SKIP_CS_HASH): compute shaders never dispatched, by the hash the dispatch lines
    // show (a base program's hash covers its variants). #8: an AMD driver whose shader compiler never finishes one held
    // the D3D11 device lock for good. Logged once per hash, with the memory windows it would have written.
    static const std::unordered_set<u64> skip_hashes = [] {
        std::unordered_set<u64> set;
        std::string list = core::Sys().Cfg().skip_cs;
        if (const char* e = std::getenv("MUA3_SKIP_CS_HASH"))
            list += std::string(",") + e;
        for (const char* p = list.c_str(); *p;) {
            char* end = nullptr;
            const u64 h = std::strtoull(p, &end, 16);
            if (end == p) {
                p++;
                continue;
            }
            set.insert(h);
            p = end;
        }
        if (!set.empty())
            LOG_WARN("Renderer", "{} compute shader(s) will not run (skip_cs): what they draw or compute is missing", set.size());
        return set;
    }();
    if (!skip_hashes.empty() && (skip_hashes.count(cs->hash) || (cs->base && skip_hashes.count(cs->base->hash)))) {
        static std::unordered_set<u64> told;
        if (told.insert(cs->hash).second) {
            std::string wins;
            if (cs->info.uses_gmem && cb_size[0] >= 0x310 + 16 * shader::kGmemWindows) {
                u32 table[shader::kGmemWindows][4];
                g.ReadGpu(cb_addr[0] + 0x310, table, sizeof(table));
                for (u32 i = 0; i < shader::kGmemWindows; i++)
                    if (const u64 a = (u64(table[i][1]) << 32) | table[i][0]; a && table[i][2])
                        wins += fmt::format(" window {} {:#x}+{:#x};", i, a, table[i][2]);
            }
            LOG_WARN("Renderer", "skipped compute shader {:016x} (skip_cs): program {:#x} grid {}x{}x{} block {}x{}x{}, {} texture(s), "
                                 "writes{}", cs->hash, prog, grid[0], grid[1], grid[2], opt.block[0], opt.block[1], opt.block[2],
                     cs->info.textures.size(), wins.empty() ? " no memory windows" : wins);
        }
        return;
    }
    static common::U64Map<int> logged;
    const int nth = logged[key]++;
    if (!cs->dispatched) { // (some drivers compile it only now)
        cs->dispatched = true;
        common::NoteFirstDispatch(cs->hash);
    }
    const bool log = nth < 2; // (every 600th as well wrote ~10 lines a second from this thread)
    if (log)
        LOG_INFO("Renderer", "dispatch {:#x} cs {:016x} grid {}x{}x{} block {}x{}x{} shared {:#x}", prog, cs->hash, grid[0], grid[1],
                 grid[2], opt.block[0], opt.block[1], opt.block[2], opt.shared_bytes);
    ID3D11Buffer* cbs[13]{};
    ID3D11ShaderResourceView* srvs[48]{};
    for (u32 i = 0; i < 8; i++) {
        if (!(cs->info.cbuf_mask & (1u << i)) || !cb_size[i])
            continue;
        static thread_local std::vector<u8> tmp;
        const bool dyn = (cs->info.cbuf_dyn_mask >> i) & 1;
        const u32 need = dyn ? 65536u : cs->info.cbuf_rows[i] * 16u;
        const u32 size = u32(common::AlignUp(std::max<u32>(std::min<u32>({cb_size[i], 65536u, need}), 16u), 16));
        tmp.assign(size, 0);
        g.ReadGpu(cb_addr[i], tmp.data(), std::min<u32>(size, cb_size[i]));
        cbs[i] = dc.Constant(5 * 32 + i, tmp.data(), size);
        if (dyn)
            srvs[32 + i] = dc.RawBuffer(5 * 32 + i, tmp.data(), size);
    }
    // ---- textures
    DriverConstants drv{};
    ID3D11SamplerState* smps[16]{};
    for (auto& t : cs->info.textures) {
        if (t.slot >= 32)
            continue;
        const u32 h = handle_of(t);
        TicEntry tic;
        g.ReadGpu(tic_base + u64(h & 0xFFFFF) * 32, tic.w.data(), 32);
        u32 tsc[8];
        g.ReadGpu(tsc_base + u64((h >> 20) & 0xFFF) * 32, tsc, 32);
        u32 swz = 0xB1A;
        srvs[t.slot] = textures_->Get(tic, t, swz);
        // F4 capture: a dispatch's textures too (texel buffers as the GPU has them), so a kernel replays from its inputs
        if (FrameCapture* c = capture_.load(std::memory_order_relaxed); c && c->Recording())
            c->Texture(false, t.slot, h, tic, srvs[t.slot], FindSurfaceByGpu(tic.Address()) != nullptr);
        drv.swizzle[t.slot][0] = swz;
        drv.swizzle[t.slot][1] = TextureScale(tic.Address(), t.dim == shader::TexDim::Tex2D && !t.array);
        if (t.sampler < 16)
            smps[t.sampler] = textures_->GetSampler(tsc, t.shadow);
    }
    // ---- global memory windows: NVN's storage buffer table in c0 at 0x310 ({address lo, hi, size, -} each)
    PollReadbacks(false);
    ID3D11UnorderedAccessView* uavs[shader::kGmemWindows]{};
    GpuBuf* win[shader::kGmemWindows]{};
    u32 win_size[shader::kGmemWindows]{};
    if (cs->info.uses_gmem && cb_size[0] >= 0x310 + 16 * shader::kGmemWindows) {
        u32 table[shader::kGmemWindows][4];
        g.ReadGpu(cb_addr[0] + 0x310, table, sizeof(table));
        for (u32 i = 0; i < shader::kGmemWindows; i++) {
            const u64 a = (u64(table[i][1]) << 32) | table[i][0];
            const u32 size = u32(common::AlignUp(table[i][2], 4));
            if (!a || !size || size > (64u << 20))
                continue;
            GpuBuf* w = ComputeBuffer(a, size);
            if (!w)
                continue;
            uavs[i] = w->uav.Get();
            win[i] = w;
            win_size[i] = w->size; // (the buffer may be a larger one containing this window: its own range)
            drv.gmem[i][0] = u32(w->addr);
            drv.gmem[i][1] = u32(w->addr >> 32);
            drv.gmem[i][2] = w->size;
            if (log)
                LOG_INFO("Renderer", "  gmem window {}: {:#x} size {:#x}", i, a, size);
        }
    }
    // ---- images (SUST): mapped as extra global memory windows over their guest storage
    u32 next_window = 0;
    while (next_window < shader::kGmemWindows && win_size[next_window])
        next_window++;
    for (u32 k = 0; k < cs->info.images.size() && k < 8; k++) {
        u32 h = 0;
        g.ReadGpu(cb_addr[tex_cb] + cs->info.images[k], &h, 4);
        TicEntry tic;
        g.ReadGpu(tic_base + u64(h & 0xFFFFF) * 32, tic.w.data(), 32);
        const u32 fmt = tic.Format(), rt = tic.RType();
        const u32 mode = fmt == 0x03 ? 1u : fmt == 0x01 ? 2u : (fmt == 0x08 && rt == 2) ? 3u : fmt == 0x0F ? 4u
                       : fmt == 0x0C && rt == 7 ? 5u : fmt == 0x04 ? 6u : fmt == 0x21 ? 7u : 0u;
        const u32 bpb = mode == 2 ? 16 : (mode == 1 || mode == 6) ? 8 : 4;
        const u32 w = tic.Width(), hgt = tic.Type() == 0 ? 1 : tic.Height(), dep = tic.Type() == 2 ? tic.Depth() : 1;
        // Same small-image block shrinking as the texture cache's level 0.
        u32 bh = tic.BlockHeight(), bd = tic.BlockDepth();
        while (bh > 0 && (8u << (bh - 1)) >= hgt)
            bh--;
        while (bd > 0 && (1u << (bd - 1)) >= dep)
            bd--;
        const u64 size = BlockLinearSize(w, hgt, dep, bpb, bh, bd);
        if (!mode || next_window >= shader::kGmemWindows || size > (64u << 20)) {
            static std::set<u32> warned;
            if (warned.insert(fmt | (rt << 8)).second)
                LOG_WARN("Renderer", "compute image store: unsupported format {:#x}/{} or no free window", fmt, rt);
            continue;
        }
        const u64 a = tic.Address();
        GpuBuf* gw = ComputeBuffer(a, u32(size));
        if (!gw)
            continue;
        const u32 i = next_window++;
        uavs[i] = gw->uav.Get();
        win[i] = gw;
        win_size[i] = gw->size;
        drv.gmem[i][0] = u32(gw->addr);
        drv.gmem[i][1] = u32(gw->addr >> 32);
        drv.gmem[i][2] = gw->size;
        drv.image[k][0] = u32(a);
        drv.image[k][1] = u32(a >> 32);
        drv.image[k][2] = w | (hgt << 16);
        drv.image[k][3] = dep | (mode << 16) | (bh << 24) | (bd << 28);
    }
    // (#8) Two windows served by one buffer (adjacent guest ranges that ComputeBuffer merged) would bind the same UAV
    // in two slots, which D3D11 does not allow (the debug layer's "UAV at slot 0 overlaps with slot 1"; AMD may drop
    // one or hang). Both describe the same range, and GmemWindow takes the first window that contains an address, so
    // the later slot was never used: unbind it and give it no range.
    for (u32 i = 1; i < shader::kGmemWindows; i++)
        for (u32 j = 0; j < i && uavs[i]; j++)
            if (win[j] == win[i]) {
                uavs[i] = nullptr;
                drv.gmem[i][2] = 0;
            }
    // Debug: MUA3_CAPTURE=<program offset hex> saves one dispatch's inputs for `shadertool --replay`.
    static const u32 capture_off = [] {
        const char* e = std::getenv("MUA3_CAPTURE");
        return e ? u32(std::strtoul(e, nullptr, 16)) : ~0u;
    }();
    static bool captured = false;
    if (!captured && l.program_offset == capture_off) {
        captured = true;
        std::vector<u32> f;
        auto put_bytes = [&](const void* p, u32 n) {
            f.push_back(n);
            const u32 words = (n + 3) / 4;
            const size_t at = f.size();
            f.resize(at + words, 0);
            std::memcpy(&f[at], p, n);
        };
        f.push_back(0x5041434D); // "MCAP"
        put_bytes(cs->info.hlsl.data(), u32(cs->info.hlsl.size()));
        f.insert(f.end(), {opt.block[0], opt.block[1], opt.block[2], grid[0], grid[1], grid[2]});
        std::vector<u32> cbl;
        for (u32 i = 0; i < 8; i++)
            if (cb_size[i])
                cbl.push_back(i);
        f.push_back(u32(cbl.size()));
        for (u32 i : cbl) {
            std::vector<u8> d(std::min<u32>(cb_size[i], 65536u), 0);
            g.ReadGpuPartial(cb_addr[i], d.data(), d.size());
            f.push_back(i);
            put_bytes(d.data(), u32(d.size()));
        }
        std::vector<std::pair<u32, std::vector<u8>>> texs;
        std::vector<u32> tex_fmt;
        for (auto& t : cs->info.textures) {
            if (t.dim != shader::TexDim::Buffer)
                continue;
            TicEntry tic;
            g.ReadGpu(tic_base + u64(handle_of(t) & 0xFFFFF) * 32, tic.w.data(), 32);
            const TexFormatInfo fi = TicFormat(tic.Format(), tic.RType(), tic.Srgb());
            std::vector<u8> d(size_t(tic.Width()) * fi.bytes_per_block, 0);
            g.ReadGpuPartial(tic.Address(), d.data(), d.size());
            texs.push_back({t.slot, std::move(d)});
            tex_fmt.push_back(u32(fi.dxgi) | (fi.bytes_per_block << 16));
        }
        f.push_back(u32(texs.size()));
        for (size_t k = 0; k < texs.size(); k++) {
            f.push_back(texs[k].first);
            f.push_back(tex_fmt[k]);
            put_bytes(texs[k].second.data(), u32(texs[k].second.size()));
        }
        u32 nwin = 0;
        for (u32 i = 0; i < shader::kGmemWindows; i++)
            nwin += win_size[i] != 0;
        f.push_back(nwin);
        for (u32 i = 0; i < shader::kGmemWindows; i++)
            if (win_size[i]) {
                f.push_back(i);
                const auto d = ReadBufferNow(dev_, ctx_, win[i]->buf.Get(), win_size[i]);
                put_bytes(d.data(), u32(d.size()));
            }
        put_bytes(&drv, sizeof(drv));
        const fs::path out = fmt::format("shader_dump/capture_{:x}.bin", l.program_offset);
        common::WriteFile(out, std::span(reinterpret_cast<const u8*>(f.data()), f.size() * 4));
        LOG_INFO("Renderer", "captured dispatch {:#x} to {}", prog, out.string());
    }
    if (!cs->cs) { // (as in Draw: no object while the device is lost)
        g_object_failed = true;
        return;
    }
    ID3D11Buffer* drv_cb = dc.Constant(1001, &drv, sizeof(drv));
    // Render targets may be sampled by the kernel: unbind them from the output stage.
    ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    std::memset(last_rtvs_, 0xFF, sizeof(last_rtvs_)); // the next draw binds its targets again
    last_dsv_ = reinterpret_cast<ID3D11DepthStencilView*>(~uintptr_t(0));
    InvalidateBinds(); // UAVs bound below unbind VS/PS views of the same resources
    ctx_->CSSetShader(cs->cs.Get(), nullptr, 0);
    ctx_->CSSetConstantBuffers(0, 13, cbs);
    ctx_->CSSetConstantBuffers(13, 1, &drv_cb);
    ctx_->CSSetShaderResources(0, 48, srvs);
    ctx_->CSSetSamplers(0, 16, smps);
    ctx_->CSSetUnorderedAccessViews(0, shader::kGmemWindows, uavs, nullptr);
    // MUA3_DXBC_VERIFY: run the FXC build first on the same inputs, keep its results, restore the inputs, then run
    // the direct-DXBC build; the write-back below compares the two.
    std::vector<std::vector<u8>> reference(shader::kGmemWindows);
    const bool verify = cs->cs_ref != nullptr;
    if (verify) {
        std::vector<std::vector<u8>> before(shader::kGmemWindows);
        for (u32 i = 0; i < shader::kGmemWindows; i++)
            if (win[i])
                before[i] = ReadBufferNow(dev_, ctx_, win[i]->buf.Get(), win_size[i]);
        ctx_->CSSetShader(cs->cs_ref.Get(), nullptr, 0);
        ctx_->Dispatch(grid[0], grid[1], grid[2]);
        for (u32 i = 0; i < shader::kGmemWindows; i++) {
            if (!win[i] || before[i].size() != win_size[i])
                continue;
            reference[i] = ReadBufferNow(dev_, ctx_, win[i]->buf.Get(), win_size[i]);
            const D3D11_BOX box{0, 0, 0, win_size[i], 1, 1};
            ctx_->UpdateSubresource(win[i]->buf.Get(), 0, &box, before[i].data(), win_size[i], win_size[i]);
        }
        ctx_->CSSetShader(cs->cs.Get(), nullptr, 0);
    }
    // F4 bug capture: the host shader and each global memory window before and after (synchronous reads, only
    // while a frame is being recorded)
    FrameCapture* const dcap = [&] {
        FrameCapture* c = capture_.load(std::memory_order_relaxed);
        return c && c->Recording() ? c : nullptr;
    }();
    std::vector<std::vector<u8>> cap_before;
    if (dcap) {
        dcap->ComputeShader(cs->hash);
        cap_before.resize(shader::kGmemWindows);
        for (u32 i = 0; i < shader::kGmemWindows; i++)
            if (win[i])
                cap_before[i] = ReadBufferNow(dev_, ctx_, win[i]->buf.Get(), win_size[i]);
    }
    if (dcap)
        dcap->GpuBegin(ctx_);
    ctx_->Dispatch(grid[0], grid[1], grid[2]);
    if (dcap)
        dcap->GpuEnd(ctx_);
    if (dcap)
        for (u32 i = 0; i < shader::kGmemWindows; i++)
            if (win[i])
                dcap->Gmem(i, win[i]->addr, cap_before[i], ReadBufferNow(dev_, ctx_, win[i]->buf.Get(), win_size[i]));
    ID3D11UnorderedAccessView* no_uav[shader::kGmemWindows]{};
    ctx_->CSSetUnorderedAccessViews(0, shader::kGmemWindows, no_uav, nullptr);
    ID3D11ShaderResourceView* no_srv[48]{};
    ctx_->CSSetShaderResources(0, 48, no_srv);
    dispatches_++;
    // ---- results stay on the GPU (the CPU and host-side reads see them after the copy-back, see Present/SyncGuest)
    for (u32 i = 0; i < shader::kGmemWindows && cs->info.writes_gmem; i++) {
        GpuBuf* w = win[i];
        if (!w || std::find(win, win + i, w) != win + i)
            continue;
        if (verify && reference[i].size() == win_size[i]) {
            const auto now = ReadBufferNow(dev_, ctx_, w->buf.Get(), win_size[i]);
            u32 diff = 0, first = ~0u;
            for (u32 off = 0; off + 4 <= now.size(); off += 4)
                if (std::memcmp(&now[off], &reference[i][off], 4) != 0) {
                    diff++;
                    if (first == ~0u)
                        first = off;
                }
            static std::map<u64, u32> reported;
            if (diff && reported[key ^ i]++ < 3) {
                u32 a4 = 0, b4 = 0;
                std::memcpy(&a4, &now[first], 4);
                std::memcpy(&b4, &reference[i][first], 4);
                LOG_WARN("Renderer", "DXBC verify {:#x} window {}: {} words differ (first +{:#x}: dxbc {:08x} fxc {:08x})", prog, i,
                         diff, first, a4, b4);
            } else if (!diff && reported[key ^ i] == 0) {
                reported[key ^ i] = 100;
                LOG_INFO("Renderer", "DXBC verify {:#x} window {}: identical", prog, i);
            }
        }
        // Results stay on the GPU; Present copies dirty buffers back to guest memory once per frame.
        w->gpu_written = true;
        w->gpu_dirty = true;
        gpu_dirty_any_ = true;
        MarkActive(*w);
    }
}

void D3D11Renderer::EmulateCullingGs() {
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
    const size_t bytes = size_t(tris) * 12;
    // The emulated program keeps every triangle, so the list is the draw's own indices (as u32). Indexed draws only
    // remember where those indices are: the draw that consumes the list reads them from there (copying and comparing
    // every list cost the GPU thread ~7% in fights). MUA3_CULL_COPY=1 writes the lists as before.
    static const bool copy_lists = std::getenv("MUA3_CULL_COPY") != nullptr;
    if (dr.indexed && !copy_lists && trace_draws_ <= 0) {
        const u32 fmt = m.index_format;
        const u32 isz = fmt == 0 ? 1 : fmt == 1 ? 2 : 4;
        u32 counter = 0;
        SyncGuest(counter_va, 4, 3);
        g.ReadGpu(counter_va, &counter, 4);
        const u64 list = list_va + u64(counter) * 4;
        cull_lists_[list] = {tris * 3, u32(frame_counter_)};
        cull_src_[list] = {m.index_addr + u64(dr.first) * isz, isz, tris * 3};
        counter += tris * 3;
        g.WriteGpu(counter_va, &counter, 4);
        return;
    }
    static thread_local std::vector<u32> out;
    const u8* src = nullptr;
    if (dr.indexed) {
        const u32 fmt = m.index_format;
        const u32 isz = fmt == 0 ? 1 : fmt == 1 ? 2 : 4;
        const u64 ia = m.index_addr + u64(dr.first) * isz;
        SyncGuest(ia, size_t(tris) * 3 * isz, 2);
        if (isz == 4)
            src = g.GpuPtr(ia, bytes);
        if (!src) {
            static thread_local std::vector<u8> raw;
            raw.resize(size_t(tris) * 3 * isz);
            g.ReadGpu(ia, raw.data(), raw.size());
            out.resize(size_t(tris) * 3);
            for (u32 i = 0; i < tris * 3; i++)
                out[i] = isz == 1 ? raw[i] : isz == 2 ? common::Read<u16>(&raw[i * 2]) : common::Read<u32>(&raw[i * 4]);
            src = reinterpret_cast<const u8*>(out.data());
        }
    } else {
        out.resize(size_t(tris) * 3);
        for (u32 i = 0; i < tris * 3; i++)
            out[i] = dr.first + i;
        src = reinterpret_cast<const u8*>(out.data());
    }
    u32 counter = 0;
    SyncGuest(counter_va, 4, 3);
    g.ReadGpu(counter_va, &counter, 4);
    if (trace_draws_ > 0)
        LOG_INFO("Renderer", "TRACE culling-gs: counter {:#x} = {} list {:#x} +{} tris", counter_va, counter, list_va, tris);
    // Usually the same list as last frame: leave identical data alone so cached index buffers over it stay valid.
    const u8* cur = g.GpuPtr(list_va + u64(counter) * 4, bytes);
    if (!cur || std::memcmp(cur, src, bytes) != 0)
        g.WriteGpu(list_va + u64(counter) * 4, src, bytes);
    cull_lists_[list_va + u64(counter) * 4] = {tris * 3, u32(frame_counter_)};
    cull_src_.erase(list_va + u64(counter) * 4);
    counter += tris * 3;
    g.WriteGpu(counter_va, &counter, 4);
}

// A copy of the decal table at `addr` with the characters' rings transparent (once a frame each: the game fills two or
// three in turn). The table itself stays as the game wrote it.
ID3D11ShaderResourceView* D3D11Renderer::DecalsWithoutRings(u64 addr, ID3D11ShaderResourceView* table) {
    RingTable& r = ring_tables_[addr];
    if (r.srv && r.frame == frame_counter_)
        return r.srv.Get();
    constexpr u32 kFloats = hle::hud::kDecals * hle::hud::kDecalRows * 4;
    static std::vector<float> data(kFloats);
    G().ReadGpuPartial(addr, data.data(), kFloats * 4);
    if (hle::hud::HideRings(data.data()) == 0)
        return table;
    if (!r.srv) {
        if (ring_tables_.size() > 16) { // (tables of earlier stages)
            ring_tables_.clear();
            return DecalsWithoutRings(addr, table);
        }
        D3D11_BUFFER_DESC bd{kFloats * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0, 0};
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = kFloats / 4;
        if (FAILED(dev_->CreateBuffer(&bd, nullptr, &r.buf)) || FAILED(dev_->CreateShaderResourceView(r.buf.Get(), &sd, &r.srv))) {
            r = {};
            return table;
        }
    }
    ctx_->UpdateSubresource(r.buf.Get(), 0, nullptr, data.data(), 0, 0);
    r.frame = frame_counter_;
    return r.srv.Get();
}

void D3D11Renderer::Draw() {
    std::lock_guard ctx_lock(ContextMutex());
    if (DeviceGone())
        return;
    const CpuSpan cpu_span(0);
    auto& g = G();
    const auto& m = g.State();
    auto& dc = *g_dc;
    // A draw into a presented target while the HUD gets its own resolution: upscale the scene it composites first
    // (before the state caches are checked: the passes change the context's state).
    if (hud_scale_ && m.color[0].format && present_vas_.count(m.color[0].addr))
        UpscaleComposite();
    // Someone else used the context (UI) or a dispatch rebound resources: forget what is bound.
    if (const u64 epoch = ContextEpoch().load(); epoch != binds_epoch_) {
        binds_epoch_ = epoch;
        InvalidatePipe();
        for (auto& b : binds_)
            std::memset(&b, 0xFF, sizeof(b));
        std::fill(std::begin(last_rtvs_), std::end(last_rtvs_), reinterpret_cast<ID3D11RenderTargetView*>(~uintptr_t(0)));
        last_dsv_ = reinterpret_cast<ID3D11DepthStencilView*>(~uintptr_t(0));
    }
    FrameCapture* const cap = [&] { // F4 bug capture (null unless a frame is being recorded)
        FrameCapture* c = capture_.load(std::memory_order_relaxed);
        return c && c->Recording() ? c : nullptr;
    }();
    if (cap)
        cap->BeginDraw(m);
    if (!readbacks_.empty() && ++draws_since_poll_ >= 32) {
        draws_since_poll_ = 0;
        PollReadbacks(false);
    }
    struct ProfEnd {
        ~ProfEnd() { Prof(-1); }
    } prof_end;
    Prof(kProfShaders);
    if (g_profile)
        g_prof_draws++;

    // ---- shaders
    auto load_shader = [&](u64 addr, shader::Stage stage) -> HostShader* {
        if (!addr)
            return nullptr;
        // Shader lookups are cached by code address; GPU writes to the code region flush the cache.
        const u64 key = addr ^ (u64(stage) << 60);
        if (auto cached = shader_by_addr_.find(key); cached != shader_by_addr_.end())
            return cached->second;
        static thread_local std::vector<u8> buf;
        buf.assign(0x10000, 0);
        size_t got = g.ReadGpuPartial(addr, buf.data(), buf.size());
        if (got < 0x60)
            return nullptr;
        got = WatchCode(addr, shader::ProgramSize(buf.data(), got), buf.data(), buf.size());
        // An indirect branch (BRX) finds its jump table in the stage's constant buffer 1 (the program's constants).
        shader::TranslateOptions opt;
        static thread_local std::vector<u8> cb1;
        if (shader::UsesBrx(buf.data(), shader::ProgramSize(buf.data(), got))) {
            const ConstBufferBinding& c1 = m.cb[stage == shader::Stage::Vertex ? kCbVertex : kCbFragment][1];
            if (c1.enabled && c1.size) {
                cb1.assign(std::min<u32>(c1.size, 0x10000), 0);
                g.ReadGpuPartial(c1.address, cb1.data(), cb1.size());
                opt.cbuf1 = cb1.data();
                opt.cbuf1_size = u32(cb1.size());
            }
        }
        HostShader* sh = shaders_->Get(stage, buf.data(), got, opt.cbuf1 ? &opt : nullptr);
        shader_by_addr_[key] = sh;
        code_lo_ = std::min(code_lo_, addr);
        code_hi_ = std::max(code_hi_, addr + shader::ProgramSize(buf.data(), got));
        return sh;
    };
    HostShader* vs = load_shader(m.program[kStageVertex], shader::Stage::Vertex);
    HostShader* ps = load_shader(m.program[kStageFragment], shader::Stage::Fragment);
    HostShader* const vs_base = vs;
    HostShader* const ps_base = ps;
    ShaderCache::VariantKey vs_key, ps_key; // (the integer-type variant keys; the velocity bit is added below)
    // A geometry program without any OUT (emit) instruction rasterizes nothing: MUA3 uses one to cull triangles
    // into a buffer ahead of its real draws. Drawing such a pass would leave depth the game never wrote.
    if (const u64 addr = m.program[kStageGeometry]) {
        auto it = gs_emits_.find(addr);
        if (it == gs_emits_.end()) {
            std::vector<u8> buf(0x10000, 0);
            size_t got = g.ReadGpuPartial(addr, buf.data(), buf.size());
            got = WatchCode(addr, shader::ProgramSize(buf.data(), got), buf.data(), buf.size());
            const size_t size = shader::ProgramSize(buf.data(), got);
            code_lo_ = std::min(code_lo_, addr);
            code_hi_ = std::max(code_hi_, addr + size);
            bool emits = false;
            for (size_t off = 0x50 + 8; off + 8 <= size; off += 8) {
                if (((off - 0x50) % 32) == 0)
                    continue; // scheduling control word
                u64 insn;
                std::memcpy(&insn, &buf[off], 8);
                const shader::Op op = shader::Decode(insn);
                emits |= op == shader::Op::OUT_reg || op == shader::Op::OUT_cbuf || op == shader::Op::OUT_imm;
            }
            it = gs_emits_.emplace(addr, emits).first;
            LOG_INFO("Renderer", "geometry program at {:#x}: {}", addr, emits ? "emits primitives (not emulated)" : "emits nothing");
        }
        if (!it->second) {
            EmulateCullingGs();
            draws_skipped++, skip_reason_[5]++;
            return;
        }
    }
    // Geometry/tessellation programs are not run yet: dump them once so they can be inspected.
    for (u32 prog : {u32(kStageTessControl), u32(kStageTessEval), u32(kStageGeometry)}) {
        const u64 addr = m.program[prog];
        if (!addr)
            continue;
        static std::set<u64> dumped;
        if (!dumped.insert(addr).second)
            continue;
        std::vector<u8> buf(0x10000, 0);
        const size_t got = g.ReadGpuPartial(addr, buf.data(), buf.size());
        buf.resize(shader::ProgramSize(buf.data(), got));
        common::WriteFile(fmt::format("shader_dump/{:016x}.stage{}.bin", Hash64(buf.data(), buf.size()), prog), buf);
        LOG_INFO("Renderer", "stage {} program enabled (not run), dumped {} bytes", prog, buf.size());
    }
    // Integer vertex attributes and integer textures need integer-typed shader declarations (a float4
    // declaration would receive converted values): pick the matching shader variant.
    // This draw's texture handles and descriptors per stage (0 vertex, 1 fragment), read once. The game rebuilds its
    // handles every frame, so they can't identify a texture from one draw or frame to the next.
    struct StageTexture {
        u32 handle;
        TicEntry tic;
    };
    static thread_local StageTexture stage_textures[2][32];
    bool stage_read[2] = {false, false};
    auto read_stage_textures = [&](HostShader* sh, u32 stage_index) {
        const u32 st = stage_index == kCbVertex ? 0 : 1;
        if (stage_read[st])
            return;
        stage_read[st] = true;
        const auto& tcb = m.cb[stage_index][kTextureHandleCb];
        for (auto& t : sh->info.textures) {
            if (t.slot >= 32)
                continue;
            StageTexture& e = stage_textures[st][t.slot];
            e.handle = 0;
            g.ReadGpu(tcb.address + t.cbuf_offset, &e.handle, 4);
            g.ReadGpu(m.tic_base + u64(e.handle & 0xFFFFF) * 32, e.tic.w.data(), 32);
        }
    };
    auto int_textures = [&](HostShader* sh, u32 stage_index, ShaderCache::VariantKey& key) {
        read_stage_textures(sh, stage_index);
        const u32 st = stage_index == kCbVertex ? 0 : 1;
        for (auto& t : sh->info.textures) {
            if (t.slot >= 32)
                continue;
            const TicEntry& tic = stage_textures[st][t.slot].tic;
            if (t.dim == shader::TexDim::Tex2D && !t.array && FindSurfaceByGpu(tic.Address()))
                continue; // render targets are float/unorm surfaces (served only to plain 2D uses: TextureCache::Get)
            switch (DxgiIntKind(TicFormat(tic.Format(), tic.RType(), tic.Srgb()).dxgi)) {
            case 1: key.tex_uint |= 1u << t.slot; break;
            case 2: key.tex_sint |= 1u << t.slot; break;
            default: break;
            }
        }
    };
    if (vs && vs->state == HostShader::Ready) {
        if (g_seen.attr_vs != vs->hash || g_seen.attr_serial != m.vertex_format_serial) {
            ShaderCache::VariantKey key;
            for (u32 i = 0; i < 32; i++) {
                if (!(vs->info.attrib_in_mask & (1u << i)))
                    continue;
                const u32 f = m.attrib[i];
                const u32 b = f & 0x1F;
                if ((f & 0x40) || b >= 16 || !m.streams[b].enabled || AttribFormat(f) == DXGI_FORMAT_UNKNOWN)
                    continue; // fed from the float default slot
                if (((f >> 21) & 0x3F) == 0x30 && ((f >> 27) & 7) == 1) {
                    key.attr_snorm10 |= 1u << i;
                    continue;
                }
                switch ((f >> 27) & 7) {
                case 3: key.attr_sint |= 1u << i; break;
                case 4: key.attr_uint |= 1u << i; break;
                case 5: key.attr_uint |= 1u << i; key.attr_scaled |= 1u << i; break;
                case 6: key.attr_sint |= 1u << i; key.attr_scaled |= 1u << i; break;
                default: break;
                }
            }
            g_seen.attr_vs = vs->hash;
            g_seen.attr_serial = m.vertex_format_serial;
            g_seen.attr_key = key;
        }
        ShaderCache::VariantKey key = g_seen.attr_key;
        int_textures(vs, 0, key);
        vs_key = key;
        vs = shaders_->GetVariant(vs, key);
    }
    if (ps && ps->state == HostShader::Ready) {
        ShaderCache::VariantKey key;
        int_textures(ps, 4, key);
        ps_key = key;
        ps = shaders_->GetVariant(ps, key);
    }
    // DLSS per-object motion: the scene's opaque draws (into the scene depth, writing it) take the velocity variants
    // of both programs. One not compiled yet (or none: a pixel program that already writes RT7) leaves the draw as
    // it is, with camera motion only; a velocity pixel program never pairs with a plain vertex program.
    // A draw is matched to last frame's by its vertex program, vertex buffer and range and how many times that
    // repeated before it this frame (not the index buffer: the game writes index data to a new place every frame;
    // MUA3_VEL_KEYS logs how other keys would match). Only a matched draw takes the variants: an unmatched one (a new
    // object) leaves RT7 at "none", so it gets camera motion.
    const bool vel_candidate = temporal_ && m.depth.enabled && m.depth.addr == upscale_in_.DepthVa() && m.depth_write &&
                               m.depth_test;
    u64 vel_key = 0;
    bool vel_matched = false;
    if (vel_candidate) {
        vel_key = m.program[kStageVertex] * 0x9E3779B97F4A7C15ull ^ m.streams[0].addr * 31 ^
                  ((u64(m.draw.first) << 32) | m.draw.count) ^ u64(u32(m.base_vertex)) * 0x2545F4914F6CDD1Dull ^
                  u64(m.draw.indexed) << 63;
        vel_key ^= u64(vel_occ_[vel_key]++) * 0xD6E8FEB86659FD93ull;
        vel_matched = vel_prev_cbs_.count(vel_key) != 0;
        // Diagnostics (MUA3_VEL_KEYS): how many draws other keys would match.
        static const bool diag = std::getenv("MUA3_VEL_KEYS") != nullptr;
        if (diag) {
            const u64 prog = m.program[kStageVertex] * 0x9E3779B97F4A7C15ull;
            const u64 alt[4] = {prog, prog ^ ((u64(m.draw.first) << 32) | m.draw.count), prog ^ m.index_addr * 131,
                                prog ^ m.streams[0].addr * 31};
            for (int a = 0; a < 4; a++) {
                u64 k = alt[a] ^ u64(a) << 60;
                k ^= u64(vel_diag_occ_[k]++) * 0xD6E8FEB86659FD93ull;
                vel_diag_cur_[a].insert(k);
                vel_diag_hits_[a] += vel_diag_prev_[a].count(k);
            }
            if (m.draw.indirect_args)
                vel_diag_indirect_++;
        }
    }
    bool vel = false;
    if (vel_matched && vs_base && ps_base && vs && ps && vs->state == HostShader::Ready && ps->state == HostShader::Ready) {
        vs_key.velocity = ps_key.velocity = 1;
        HostShader* vvs = shaders_->GetVariant(vs_base, vs_key);
        HostShader* vps = vvs && vvs->state == HostShader::Ready && IsVelocity(vvs) ? shaders_->GetVariant(ps_base, ps_key) : nullptr;
        if (vps && vps->state == HostShader::Ready && IsVelocity(vps)) {
            vs = vvs, ps = vps;
            vel = true;
        }
    }
    if (ps_base && ps_base->hash == hle::hud::kOutlinePs && hle::hud::Off(hle::hud::kOutlines)) {
        // c3[0] is the colour: the player's in co-op, white for the game's highlights (those stay)
        float c[3] = {1, 1, 1};
        G().ReadGpu(m.cb[4][3].address, c, sizeof(c));
        if (c[0] != c[1] || c[1] != c[2])
            return;
    }
    // Debug: MUA3_SKIP_PS=<hash>,<hash>... drops every draw using one of those pixel shaders.
    static const std::string skip_ps = [] {
        const char* e = std::getenv("MUA3_SKIP_PS");
        return std::string(e ? e : "");
    }();
    if (ps && !skip_ps.empty() && skip_ps.find(fmt::format("{:016x}", ps->hash)) != std::string::npos)
        return;
    // A shader the game just asked for is at the front of the compile queue: wait a moment for it (from the
    // bytecode cache that is milliseconds) rather than leave the draw out of the frame.
    for (HostShader* sh : {vs, ps})
        if (sh && sh->state == HostShader::Pending && shader_wait_ns_ > 0) {
            const auto t0 = std::chrono::steady_clock::now();
            shaders_->WaitReady(sh, std::chrono::nanoseconds(shader_wait_ns_));
            shader_wait_ns_ -= s64((std::chrono::steady_clock::now() - t0).count());
        }
    for (HostShader* sh : {vs, ps}) // the driver object is made at first use and dropped again when unused
        if (sh) {
            sh->last_used = shaders_->frame;
            if (sh->state == HostShader::Ready && !sh->created.load(std::memory_order_acquire))
                shaders_->Realize(sh);
        }
    // (ready, but no object: the device was lost while it was made; it is made again on the new one)
    if (vs && vs->state == HostShader::Ready && (!ps || ps->state == HostShader::Ready) && (!vs->vs || (ps && !ps->ps))) {
        g_object_failed = true;
        draws_skipped++, skip_reason_[0]++;
        return;
    }
    if (!vs || vs->state != HostShader::Ready || (ps && ps->state != HostShader::Ready)) {
        draws_skipped++, skip_reason_[0]++;
        static std::set<u64> pending_logged;
        for (HostShader* sh : {vs, ps})
            if (sh && sh->state == HostShader::Pending && pending_logged.size() < 64 && pending_logged.insert(sh->hash).second)
                LOG_INFO("Renderer", "draw waiting on {} {:016x}{}", sh->stage == shader::Stage::Vertex ? "vs" : "ps",
                         sh->hash, sh->is_variant ? " (integer-type variant)" : "");
        static int logged = 0;
        if ((!vs || vs->state == HostShader::Failed) && logged < 3) {
            logged++;
            LOG_WARN("Renderer", "Draw skipped: vs {} ps {}; programs:", (void*)vs, (void*)ps);
            for (u32 i = 0; i < kNumGraphicsStages; i++)
                LOG_WARN("Renderer", "  stage {}: {:#x}", i, m.program[i]);
        }
        return;
    }

    // ---- render targets
    Prof(kProfState);
    Surface* colors[8]{};
    const u32 count = m.rt_count;
    for (u32 i = 0; i < count; i++)
        colors[i] = GetColorSurface(i);
    Surface* depth = GetDepthSurface();
    ID3D11RenderTargetView* rtvs[8]{};
    for (u32 i = 0; i < count; i++)
        rtvs[i] = colors[i] ? colors[i]->rtv.Get() : nullptr;
    ID3D11DepthStencilView* dsv = depth ? depth->dsv.Get() : nullptr;
    // A velocity draw also writes RT7: the motion target, at the scene depth's size, cleared once a frame.
    if (vel && depth) {
        const u32 w = depth->Scaled(depth->width), h = depth->Scaled(depth->height);
        if (!vel_tex_ || vel_w_ != w || vel_h_ != h) {
            vel_tex_.Reset(), vel_rtv_.Reset(), vel_srv_.Reset();
            D3D11_TEXTURE2D_DESC td{w, h, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0};
            if (SUCCEEDED(dev_->CreateTexture2D(&td, nullptr, &vel_tex_)))
                dev_->CreateRenderTargetView(vel_tex_.Get(), nullptr, &vel_rtv_), dev_->CreateShaderResourceView(vel_tex_.Get(), nullptr, &vel_srv_);
            vel_w_ = w, vel_h_ = h;
            vel_cleared_frame_ = ~0ull;
            LOG_INFO("Renderer", "object motion target {}x{}", w, h);
        }
        if (vel_rtv_) {
            if (vel_cleared_frame_ != frame_counter_) {
                static const float none[4] = {65504.0f, 65504.0f, 0, 0};
                ctx_->ClearRenderTargetView(vel_rtv_.Get(), none);
                vel_cleared_frame_ = frame_counter_;
            }
            rtvs[7] = vel_rtv_.Get();
            vel_written_ = true;
        }
    }
    // The depth the HUD draws into the presented target with (it follows that target's scale; see HudScale).
    if (depth && colors[0] && present_vas_.count(colors[0]->gpu_va) && hud_depth_vas_.insert(depth->gpu_va).second) {
        LOG_INFO("Renderer", "HUD depth {:#x} (presented target {:#x})", depth->gpu_va, colors[0]->gpu_va);
        hud_dirty_ = true;
    }
    if (hud_scale_ && depth && colors[0] && depth->scale3 != colors[0]->scale3) {
        static int logged = 0;
        if (logged < 4 && ++logged)
            LOG_WARN("Renderer", "draw with target {:#x} at scale {} and depth {:#x} at scale {}: depth left out",
                     colors[0]->gpu_va, colors[0]->scale3, depth->gpu_va, depth->scale3);
        dsv = nullptr;
    }
    // (#16) The depth is bound read-only (HazardSrv) and this draw writes no depth or stencil either: it stays
    // read-only, so a run of soft particles sampling the depth keeps one binding.
    if (depth && dsv == depth->dsv.Get() && depth->dsv_ro && last_dsv_ == depth->dsv_ro.Get() && !WritesDepthStencil(m))
        dsv = depth->dsv_ro.Get();
    // Binding outputs makes D3D silently unbind those resources' SRVs: start the SRV cache over then.
    if (std::memcmp(last_rtvs_, rtvs, sizeof(rtvs)) != 0 || last_dsv_ != dsv) {
        std::memcpy(last_rtvs_, rtvs, sizeof(rtvs));
        last_dsv_ = dsv;
        target_pass_++;
        for (auto& b : binds_)
            std::fill(std::begin(b.srv), std::end(b.srv), reinterpret_cast<ID3D11ShaderResourceView*>(~uintptr_t(0)));
        ctx_->OMSetRenderTargets(8, rtvs, dsv);
    }
    if (!pipe_.valid || debug_mode_ >= 1)
        InvalidatePipe();
    draw_serial_++;
    for (u32 i = 0; i < 8; i++)
        bound_[i] = i < count ? colors[i] : nullptr;
    bound_[8] = depth;
    if (gpu_passes_.On()) {
        gpu_passes_.Mark((colors[0] ? colors[0]->gpu_va : 0) * 31 ^ (depth ? depth->gpu_va : 0) ^ count, [&] {
            const Surface* c = colors[0] ? colors[0] : depth;
            return c ? fmt::format("draws: rt0 {:#x} {}x{} fmt {:#x} x{} scale {} depth {}", c->gpu_va, c->width, c->height,
                                   c->format, count, c->scale3 / 3.0, depth ? "yes" : "no")
                     : std::string("draws: no target");
        });
        gpu_passes_.CountDraw();
    }

    // ---- viewport
    const float sx = m.vp_scale[0], sy = m.vp_scale[1], sz = m.vp_scale[2];
    const float tx = m.vp_translate[0], ty = m.vp_translate[1], tz = m.vp_translate[2];
    // Targets stored at a higher resolution scale the viewport and scissor with them.
    u32 rscale = 3; // (thirds)
    for (Surface* b : bound_)
        if (b) {
            rscale = b->scale3;
            break;
        }
    const float fs = float(rscale) / 3.0f;
    D3D11_VIEWPORT vp{(tx - std::abs(sx)) * fs, (ty - std::abs(sy)) * fs, 2 * std::abs(sx) * fs, 2 * std::abs(sy) * fs,
                      0.0f, 1.0f};
    // DLSS: the scene's draws (those into the scene depth) move by this frame's sub-pixel jitter.
    const bool jittered = temporal_ && depth && depth->gpu_va == upscale_in_.DepthVa() && rscale == res_scale_;
    if (jittered) {
        vp.TopLeftX += jitter_x_;
        vp.TopLeftY += jitter_y_;
    }
    if (std::memcmp(&pipe_.vp, &vp, sizeof(vp)) != 0) {
        pipe_.vp = vp;
        ctx_->RSSetViewports(1, &vp);
    }
    const float flip = sy > 0 ? -1.0f : 1.0f;
    // Temporal upscaler inputs (DLSS on, or their debug view): draws into a frame-sized depth vote for the camera
    // (the first 64 bytes of their vertex constant buffer 3; see UpscaleInputs::Vote).
    static const bool inputs_debug = UpscaleInputs::DebugMode() != 0;
    // Programs keep the camera at different rows of their buffer: each 64-byte window of the first 10 rows votes.
    if ((inputs_debug || temporal_) && depth && depth->screen_like && depth->width >= 1280) {
        const ConstBufferBinding& c3 = m.cb[kCbVertex][3];
        upscale_in_.stat_draws++;
        float rows[40];
        const u32 n = c3.enabled ? std::min<u32>(c3.size, sizeof(rows)) / 16 : 0;
        if (n >= 4 && g.ReadGpu(c3.address, rows, n * 16)) {
            upscale_in_.stat_read++;
            for (u32 r = 0; r + 4 <= n; r++)
                upscale_in_.Vote(depth->gpu_va, rows + r * 4, flip, sz, tz);
        }
    }

    // ---- scissor
    D3D11_RECT sr{0, 0, 16384, 16384};
    if (m.scissor_enable)
        sr = {LONG(m.scissor[0] * rscale / 3), LONG(m.scissor[1] * rscale / 3), LONG((m.scissor[2] * rscale + 2) / 3),
              LONG((m.scissor[3] * rscale + 2) / 3)};
    // Pixel history (debug "pick x y"): restrict every draw of one frame to that pixel and count samples.
    const bool counting = occl_frame_ == frame_counter_; // debug "occl": samples written by every draw
    const bool picking = (pick_frame_ == frame_counter_ && colors[0] && colors[0]->width >= 1280 / 2) || counting;
    if (picking && !counting) {
        const u32 px = u32(pick_x_ * colors[0]->width * fs), py = u32(pick_y_ * colors[0]->height * fs);
        sr = {std::max<LONG>(sr.left, LONG(px)), std::max<LONG>(sr.top, LONG(py)), std::min<LONG>(sr.right, LONG(px + 1)),
              std::min<LONG>(sr.bottom, LONG(py + 1))};
    }
    if (std::memcmp(&pipe_.scissor, &sr, sizeof(sr)) != 0) {
        pipe_.scissor = sr;
        ctx_->RSSetScissorRects(1, &sr);
    }

    // ---- blend
    if (g_seen.blend != m.blend_serial || g_seen.blend_vel != vel) {
        g_seen.blend = m.blend_serial;
        g_seen.blend_vel = vel;
        D3D11_BLEND_DESC bd{};
        bd.IndependentBlendEnable = TRUE;
        for (u32 i = 0; i < 8; i++) {
            auto& t = bd.RenderTarget[i];
            const auto& b = m.blend[i];
            t.BlendEnable = m.blend_enable[i];
            t.BlendOp = BlendOp(b.eq_rgb);
            t.SrcBlend = BlendFactor(b.src_rgb);
            t.DestBlend = BlendFactor(b.dst_rgb);
            t.BlendOpAlpha = BlendOp(b.eq_a);
            t.SrcBlendAlpha = AlphaFactor(BlendFactor(b.src_a));
            t.DestBlendAlpha = AlphaFactor(BlendFactor(b.dst_a));
            t.RenderTargetWriteMask = u8(m.color_mask[i]);
        }
        if (vel) { // RT7: the velocity variant's motion, written as is
            auto& t = bd.RenderTarget[7];
            t = D3D11_RENDER_TARGET_BLEND_DESC{};
            t.SrcBlend = t.SrcBlendAlpha = D3D11_BLEND_ONE;
            t.DestBlend = t.DestBlendAlpha = D3D11_BLEND_ZERO;
            t.BlendOp = t.BlendOpAlpha = D3D11_BLEND_OP_ADD;
            t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN;
        }
        g_seen.blend_obj = dc.Cached(dc.blend, bd, [&](const D3D11_BLEND_DESC* d, ID3D11BlendState** o) {
            dev_->CreateBlendState(d, o);
        });
    }
    ID3D11BlendState* const blend = g_seen.blend_obj;
    const float* const bc = m.blend_color;
    if (pipe_.blend != blend || std::memcmp(pipe_.blend_color, bc, sizeof(pipe_.blend_color)) != 0) {
        pipe_.blend = blend;
        std::memcpy(pipe_.blend_color, bc, sizeof(pipe_.blend_color));
        ctx_->OMSetBlendState(blend, bc, 0xFFFFFFFF);
    }

    // ---- depth / stencil
    if (g_debug_ps_state || g_seen.depth != m.depth_serial || g_seen.depth_on != (depth != nullptr)) {
        g_seen.depth = m.depth_serial;
        g_seen.depth_on = depth != nullptr;
        D3D11_DEPTH_STENCIL_DESC dd{};
        dd.DepthEnable = depth && m.depth_test;
        dd.DepthWriteMask = m.depth_write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        dd.DepthFunc = CompareFunc(m.depth_func);
        dd.StencilEnable = depth && m.stencil_test;
        dd.StencilReadMask = u8(m.stencil_read_mask);
        dd.StencilWriteMask = u8(m.stencil_write_mask);
        dd.FrontFace = {StencilOp(m.stencil_front.op_fail), StencilOp(m.stencil_front.op_zfail),
                        StencilOp(m.stencil_front.op_zpass), CompareFunc(m.stencil_front.func)};
        dd.BackFace = {StencilOp(m.stencil_back.op_fail), StencilOp(m.stencil_back.op_zfail),
                       StencilOp(m.stencil_back.op_zpass), CompareFunc(m.stencil_back.func)};
        // Debug: MUA3_TESTS_OFF=<ps hash>:<z|s|zs> disables the depth and/or stencil test for one pixel shader.
        static const std::pair<u64, std::string> tests_off = [] {
            const char* e = std::getenv("MUA3_TESTS_OFF");
            if (!e)
                return std::pair<u64, std::string>{0, ""};
            const std::string v = e;
            const size_t c = v.find(':');
            return std::pair<u64, std::string>{std::strtoull(v.substr(0, c).c_str(), nullptr, 16),
                                               c == std::string::npos ? "zs" : v.substr(c + 1)};
        }();
        if (ps && tests_off.first == ps->hash) {
            if (tests_off.second.find('z') != std::string::npos)
                dd.DepthEnable = FALSE;
            if (tests_off.second.find('s') != std::string::npos)
                dd.StencilEnable = FALSE;
        }
        g_seen.depth_obj = dc.Cached(dc.depth, dd, [&](const D3D11_DEPTH_STENCIL_DESC* d, ID3D11DepthStencilState** o) {
            dev_->CreateDepthStencilState(d, o);
        });
    }
    ID3D11DepthStencilState* const dss = g_seen.depth_obj;
    if (const u32 sref = m.stencil_ref & 0xFF; pipe_.dss != dss || pipe_.stencil_ref != sref) {
        pipe_.dss = dss;
        pipe_.stencil_ref = sref;
        ctx_->OMSetDepthStencilState(dss, sref);
    }

    // ---- rasterizer
    if (g_debug_ps_state || g_seen.raster != m.raster_serial || g_seen.flip != flip) {
        g_seen.raster = m.raster_serial;
        g_seen.flip = flip;
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        if (m.cull_enable) {
            const u32 cf = m.cull_face;
            rd.CullMode = cf == 0x404 ? D3D11_CULL_FRONT : cf == 0x405 ? D3D11_CULL_BACK : D3D11_CULL_NONE;
        }
        bool ccw = m.front_ccw;
        if (flip < 0)
            ccw = !ccw;
        rd.FrontCounterClockwise = ccw;
        rd.DepthClipEnable = TRUE;
        // Polygon offset (shadow casters).
        if (m.polygon_offset) {
            // Rounded: ultimates animate the offset (the constant part between about 12,000 and 32,000 units in the
            // Elektra fight), and each new exact value made a new rasterizer state (about one a second, toward
            // D3D11's 4,096 limit; #16). The constant part keeps 5 significant bits (within 1.6 %), slope and clamp 8.
            auto q = [](float v, float steps) {
                if (!std::isfinite(v) || v == 0.0f)
                    return v;
                int e;
                const float f = std::frexp(v, &e); // v = f * 2^e, 0.5 <= |f| < 1
                return std::ldexp(std::round(f * steps) / steps, e);
            };
            const long bias = std::lround(m.depth_bias);
            rd.DepthBias = INT(std::labs(bias) > 32 ? std::lround(q(float(bias), 32.0f)) : bias);
            rd.SlopeScaledDepthBias = q(m.slope_scale_depth_bias, 256.0f);
            rd.DepthBiasClamp = q(m.depth_bias_clamp, 256.0f);
        }
        // Debug: MUA3_ZBIAS_PS=<ps hash>:<depth bias units> biases one pixel shader's depth.
        static const std::pair<u64, int> zbias = [] {
            const char* e = std::getenv("MUA3_ZBIAS_PS");
            if (!e)
                return std::pair<u64, int>{0, 0};
            const std::string v = e;
            const size_t c = v.find(':');
            return std::pair<u64, int>{std::strtoull(v.substr(0, c).c_str(), nullptr, 16),
                                       c == std::string::npos ? 0 : std::atoi(v.c_str() + c + 1)};
        }();
        if (ps && zbias.first == ps->hash)
            rd.DepthBias = zbias.second;
        rd.ScissorEnable = TRUE;
        g_seen.raster_obj = dc.Cached(dc.raster, rd, [&](const D3D11_RASTERIZER_DESC* d, ID3D11RasterizerState** o) {
            dev_->CreateRasterizerState(d, o);
            static int logged = 0; // (which fields keep making new states, if any still do)
            if (dc.raster.size() > 64 && logged < 12) {
                logged++;
                LOG_INFO("Renderer", "rasterizer state {}: cull {} ccw {} bias {} slope {} clamp {}", dc.raster.size(),
                         int(d->CullMode), d->FrontCounterClockwise, d->DepthBias, d->SlopeScaledDepthBias,
                         d->DepthBiasClamp);
            }
        });
    }
    ID3D11RasterizerState* const rs = g_seen.raster_obj;
    if (pipe_.rs != rs) {
        pipe_.rs = rs;
        ctx_->RSSetState(rs);
    }

    // ---- topology / indices
    Prof(kProfIndex);
    auto dr = m.draw;
    std::vector<u32> converted;
    u32 index_size = 0;
    u32 min_v = 0, max_v = 0;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    std::vector<u32> indices;
    u32 index_count = 0;
    bool direct = false; // non-indexed list/strip: Draw() straight from the vertex buffers
    bool whole_vb = false; // the vertex range is unknown (indices stay on the GPU): bind whole vertex buffers
    const bool native_topology = dr.topology == 0 || dr.topology == 1 || dr.topology == 3 || dr.topology == 4 || dr.topology == 5;
    // Indirect arguments: drawn from the resident compute copy when they are one (the vertex range is then
    // unknown, so whole vertex buffers are bound); otherwise read, waiting for the GPU to produce them.
    GpuBuf* indirect = nullptr;
    bool indirect_quads = false;
    if (dr.indirect_args) {
        if ((native_topology || dr.topology == 7) && !dr.indexed && trace_draws_ <= 0 && !trace_draw_)
            indirect = ResidentBuffer(dr.indirect_args, 16);
        if (indirect && dr.topology == 7 && !PrepareQuadIndirect(*indirect, u32(dr.indirect_args - indirect->addr)))
            indirect = nullptr;
        if (indirect) {
            dr.first = 0;
            dr.count = 1;
            whole_vb = true;
            indirect_quads = dr.topology == 7;
            g_prof_resident++;
        } else {
            u32 a[4]{}; // count, instances, first, base instance
            SyncGuest(dr.indirect_args, sizeof(a), 11);
            g.ReadGpu(dr.indirect_args, a, sizeof(a));
            if (!a[0] || !a[1])
                return;
            dr.first = a[2];
            dr.count = a[0];
        }
    }
    dc.GeomReserve(); // this draw's index and vertex uploads stay in one copy of the geometry ring
    if (indirect_quads) { // the fixed quad index list; the GPU converted the arguments
        topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        ctx_->IASetPrimitiveTopology(topo);
        ctx_->IASetIndexBuffer(quad_index_buf_.Get(), DXGI_FORMAT_R32_UINT, 0);
        index_count = 1;
    } else if (native_topology && dr.count && trace_draws_ <= 0 && !trace_draw_) {
        static const D3D11_PRIMITIVE_TOPOLOGY kTopology[6] = {
            D3D11_PRIMITIVE_TOPOLOGY_POINTLIST, D3D11_PRIMITIVE_TOPOLOGY_LINELIST, D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED,
            D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP};
        topo = kTopology[dr.topology];
        if (!dr.indexed) {
            direct = true;
            index_count = dr.count;
            min_v = dr.first;
            max_v = dr.first + dr.count - 1;
        } else {
            const u32 fmt = m.index_format;
            index_size = fmt == 0 ? 1 : fmt == 1 ? 2 : 4;
            const bool strip = dr.topology == 3 || dr.topology == 5;
            u64 ia = m.index_addr + u64(dr.first) * index_size;
            if (index_size == 4 && !cull_src_.empty()) // a culling list (EmulateCullingGs): its source indices
                if (auto cs = cull_src_.find(ia); cs != cull_src_.end() && cs->second.count == dr.count) {
                    ia = cs->second.addr;
                    index_size = cs->second.index_size;
                }
            GpuBuf* gb = index_size > 1 && !strip ? ResidentBuffer(ia, u64(dr.count) * index_size) : nullptr;
            if (gb && (ia - gb->addr) % index_size == 0) {
                // compute-written indices (the culling list): drawn from the resident copy; the vertex range is
                // unknown on the host, so per-draw vertex uploads take whole buffers
                ctx_->IASetIndexBuffer(gb->buf.Get(), index_size == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT, u32(ia - gb->addr));
                index_count = dr.count;
                whole_vb = true;
                g_prof_resident++;
            } else if (GeomBuf* ib = CachedIndices(ia, dr.count, index_size, strip)) {
                ctx_->IASetIndexBuffer(ib->buf.Get(), ib->index_format, 0);
                index_count = dr.count;
                min_v = ib->min_v;
                max_v = ib->max_v;
            }
        }
        if (index_count)
            ctx_->IASetPrimitiveTopology(topo);
    }
    if (index_count) {
        if (max_v - min_v > 4000000) {
            draws_skipped++, skip_reason_[3]++;
            return;
        }
    } else {
        if (dr.indexed) {
            const u32 fmt = m.index_format;
            index_size = fmt == 0 ? 1 : fmt == 1 ? 2 : 4;
            u64 ia = m.index_addr + u64(dr.first) * index_size;
            if (index_size == 4 && !cull_src_.empty()) // a culling list: its source indices (as above)
                if (auto cs = cull_src_.find(ia); cs != cull_src_.end() && cs->second.count == dr.count) {
                    ia = cs->second.addr;
                    index_size = cs->second.index_size;
                }
            std::vector<u8> raw(size_t(dr.count) * index_size);
            SyncGuest(ia, raw.size(), 4);
            g.ReadGpu(ia, raw.data(), raw.size());
            indices.resize(dr.count);
            for (u32 i = 0; i < dr.count; i++)
                indices[i] = index_size == 1 ? raw[i] : index_size == 2 ? common::Read<u16>(&raw[i * 2])
                                                                       : common::Read<u32>(&raw[i * 4]);
        } else {
            indices.resize(dr.count);
            for (u32 i = 0; i < dr.count; i++)
                indices[i] = dr.first + i;
        }
        switch (dr.topology) {
        case 0: topo = D3D11_PRIMITIVE_TOPOLOGY_POINTLIST; break;
        case 1: topo = D3D11_PRIMITIVE_TOPOLOGY_LINELIST; break;
        case 3: topo = D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP; break;
        case 4: topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST; break;
        case 5: topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; break;
        case 6: case 9: { // fan / polygon -> list
            std::vector<u32> t;
            for (u32 i = 2; i < indices.size(); i++)
                t.insert(t.end(), {indices[0], indices[i - 1], indices[i]});
            indices.swap(t);
            break;
        }
        case 7: { // quads
            std::vector<u32> t;
            for (u32 i = 0; i + 3 < indices.size(); i += 4)
                t.insert(t.end(), {indices[i], indices[i + 1], indices[i + 2], indices[i], indices[i + 2], indices[i + 3]});
            indices.swap(t);
            break;
        }
        case 8: { // quad strip
            std::vector<u32> t;
            for (u32 i = 0; i + 3 < indices.size(); i += 2)
                t.insert(t.end(), {indices[i], indices[i + 1], indices[i + 3], indices[i], indices[i + 3], indices[i + 2]});
            indices.swap(t);
            break;
        }
        case 2: // line loop
            if (!indices.empty())
                indices.push_back(indices[0]);
            topo = D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP;
            break;
        default:
            draws_skipped++, skip_reason_[1]++;
            return;
        }
        if (indices.empty()) {
            draws_skipped++, skip_reason_[2]++;
            return;
        }
        min_v = *std::min_element(indices.begin(), indices.end());
        max_v = *std::max_element(indices.begin(), indices.end());
        if (max_v - min_v > 4000000) {
            draws_skipped++, skip_reason_[3]++;
            return;
        }
        ctx_->IASetPrimitiveTopology(topo);
        u32 ib_off = 0;
        ID3D11Buffer* ib = dc.GeomAt(indices.data(), u32(indices.size() * 4), ib_off);
        ctx_->IASetIndexBuffer(ib ? ib : dc.Index(indices.data(), u32(indices.size() * 4)), DXGI_FORMAT_R32_UINT, ib_off);
        index_count = u32(indices.size());
    }
    g_prof_ib_count += index_count;

    // ---- driver constants + vertex buffers
    Prof(kProfVertex);
    DriverConstants drv{};
    drv.viewport[0] = flip;
    drv.viewport[1] = sz;
    drv.viewport[2] = tz;
    drv.viewport[3] = fs;
    for (u32 i = 0; i < 32; i++)
        drv.attrib[i][0] = m.attrib[i];
    // ---- vertex input: Maxwell attribute formats -> D3D11 input layout
    if (g_seen.layout_vs != vs->hash || g_seen.layout_serial != m.vertex_format_serial) {
        static thread_local std::vector<D3D11_INPUT_ELEMENT_DESC> elems;
        elems.clear();
        bool used_buf[16]{};
        bool need_default = false;
        for (u32 i = 0; i < 32; i++) {
            if (!(vs->info.attrib_in_mask & (1u << i)))
                continue;
            const u32 f = m.attrib[i];
            const u32 b = f & 0x1F;
            const bool constant = f & 0x40;
            const DXGI_FORMAT fmt = AttribFormat(f);
            const bool stream_on = b < 16 && m.streams[b].enabled;
            D3D11_INPUT_ELEMENT_DESC e{"ATTR", i, fmt, b, (f >> 7) & 0x3FFF, D3D11_INPUT_PER_VERTEX_DATA, 0};
            if (constant || fmt == DXGI_FORMAT_UNKNOWN || !stream_on) {
                e = {"ATTR", i, DXGI_FORMAT_R32G32B32A32_FLOAT, 31, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
                need_default = true;
            } else {
                const u32 divisor = m.streams[b].divisor;
                if (divisor) {
                    // Maxwell issues one draw per instance; the buffer is uploaded starting at this
                    // instance's element, so every draw reads element 0.
                    e.InputSlotClass = D3D11_INPUT_PER_INSTANCE_DATA;
                    e.InstanceDataStepRate = 1;
                }
                used_buf[b] = true;
            }
            elems.push_back(e);
        }
        ID3D11InputLayout* layout = nullptr;
        if (!elems.empty()) {
            u64 key = vs->hash;
            for (auto& e : elems)
                key = key * 31 + Hash64(&e.SemanticIndex, sizeof(e) - offsetof(D3D11_INPUT_ELEMENT_DESC, SemanticIndex));
            auto it = dc.layouts.find(key);
            if (it == dc.layouts.end()) {
                ComPtr<ID3D11InputLayout> l;
                const HRESULT hr = dev_->CreateInputLayout(elems.data(), UINT(elems.size()), vs->dxbc.data(), vs->dxbc.size(), &l);
                if (FAILED(hr))
                    LOG_WARN("Renderer", "CreateInputLayout failed {:#x} (vs {:016x})", u32(hr), vs->hash);
                it = dc.layouts.emplace(key, l).first;
            }
            layout = it->second.Get();
            if (!layout) {
                draws_skipped++, skip_reason_[4]++;
                return;
            }
        }
        g_seen.layout_vs = vs->hash;
        g_seen.layout_serial = m.vertex_format_serial;
        g_seen.layout = layout;
        std::memcpy(g_seen.used_buf, used_buf, sizeof(used_buf));
        g_seen.need_default = need_default;
    }
    ID3D11InputLayout* const layout = g_seen.layout;
    const bool* const used_buf = g_seen.used_buf;
    const bool need_default = g_seen.need_default;
    if (pipe_.layout != layout) {
        pipe_.layout = layout;
        ctx_->IASetInputLayout(layout);
    }
    ID3D11Buffer* vbufs[32]{};
    UINT strides[32]{}, offsets[32]{};
    s32 base_vertex = 0;
    // Per-vertex buffers come from the geometry cache as whole guest buffers, indexed with absolute vertex numbers;
    // if any of them is not cached, all are uploaded per draw from the drawn vertex range instead.
    GeomBuf* cached_vb[16]{};
    GpuBuf* resident_vb[16]{};
    bool cache_vbs = trace_draws_ <= 0;
    for (u32 b = 0; b < 16 && cache_vbs; b++) {
        if (!used_buf[b] || m.streams[b].divisor)
            continue;
        const u64 addr = m.streams[b].addr;
        const u64 limit = m.streams[b].limit;
        if (limit < addr || limit + 1 - addr > (32u << 20))
            cache_vbs = false;
        else if ((resident_vb[b] = ResidentBuffer(addr, 16))) // compute output (skinning, particles): drawn from the GPU copy
            g_prof_resident++;
        else if (!(cached_vb[b] = CachedVertices(addr, u32(limit + 1 - addr))))
            cache_vbs = false;
    }
    for (u32 b = 0; b < 16; b++) {
        if (!used_buf[b])
            continue;
        const u32 stride = m.streams[b].stride;
        const u32 divisor = m.streams[b].divisor;
        const u64 addr = m.streams[b].addr;
        const u64 limit = m.streams[b].limit;
        if (cache_vbs && !divisor) {
            if (resident_vb[b]) {
                vbufs[b] = resident_vb[b]->buf.Get();
                offsets[b] = u32(addr - resident_vb[b]->addr);
            } else
                vbufs[b] = cached_vb[b]->buf.Get();
            strides[b] = stride;
            continue;
        }
        u64 begin, end;
        if (divisor) {
            begin = addr + u64(stride) * (dr.instance / divisor);
            end = std::min<u64>(limit + 1, begin + stride + 64);
        } else {
            begin = addr + u64(min_v) * stride;
            end = std::min<u64>(limit + 1, addr + u64(max_v + 1) * stride + 64);
            base_vertex = -s32(min_v);
            if (whole_vb) {
                begin = addr;
                end = limit + 1;
                base_vertex = 0;
            }
        }
        if (end <= begin)
            end = begin + 16;
        const u32 size = u32(std::min<u64>(end - begin, 64ull << 20));
        if (GpuBuf* gb = ResidentBuffer(begin, size)) { // compute output: drawn straight from the resident copy
            vbufs[b] = gb->buf.Get();
            offsets[b] = u32(begin - gb->addr);
            strides[b] = stride;
            g_prof_resident++;
            continue;
        }
        static thread_local std::vector<u8> tmp;
        tmp.assign(size_t(size) + 64, 0);
        SyncGuest(begin, size, 5);
        g.ReadGpu(begin, tmp.data(), size);
        u32 vb_off = 0;
        if ((vbufs[b] = dc.GeomAt(tmp.data(), u32(tmp.size()), vb_off)))
            offsets[b] = vb_off;
        else
            vbufs[b] = dc.Vertex(b, tmp.data(), u32(tmp.size()));
        g_prof_vb_bytes += size;
        strides[b] = stride;
        if (trace_draws_ > 0 && b == 0) {
            trace_vb_data_.assign(tmp.begin(), tmp.begin() + size);
            trace_vb_stride_ = stride;
        }
        if (trace_draws_ > 0 && b == 0) { // raw bytes of the first two vertices, for the draw trace
            trace_vb_ = fmt::format("b0 stride {} div {} first {} min_v {} max_v {} limit {:#x} need {:#x}:", stride, divisor,
                                    begin - addr, min_v, max_v, limit + 1 - addr, u64(max_v + 1) * stride);
            for (u32 i = 0; i < std::min<u32>(size, stride * 2); i++)
                trace_vb_ += fmt::format("{}{:02x}", i % 4 ? "" : " ", tmp[i]);
        }
    }
    if (need_default) {
        if (!dc.default_attrib) {
            const float v[4] = {0, 0, 0, 1};
            D3D11_BUFFER_DESC d{16, D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
            D3D11_SUBRESOURCE_DATA sd{v, 0, 0};
            dev_->CreateBuffer(&d, &sd, &dc.default_attrib);
        }
        vbufs[31] = dc.default_attrib.Get();
        strides[31] = 0;
    }
    { // only the slots that changed
        u32 lo = 32, hi = 0;
        for (u32 i = 0; i < 32; i++)
            if (pipe_.vb[i] != vbufs[i] || pipe_.vb_stride[i] != strides[i] || pipe_.vb_offset[i] != offsets[i]) {
                lo = std::min(lo, i);
                hi = i + 1;
            }
        if (lo < hi) {
            ctx_->IASetVertexBuffers(lo, hi - lo, vbufs + lo, strides + lo, offsets + lo);
            std::memcpy(pipe_.vb, vbufs, sizeof(vbufs));
            std::memcpy(pipe_.vb_stride, strides, sizeof(strides));
            std::memcpy(pipe_.vb_offset, offsets, sizeof(offsets));
        }
    }
    drv.misc[0] = dr.instance; // added to SV_InstanceID (always 0: each Maxwell draw is one instance)
    drv.misc[1] = m.alpha_func;
    drv.misc[2] = m.alpha_ref;
    drv.misc[3] = m.alpha_test;

    // Trace every draw into the presented surface once (debug aid, MUA3_TRACE_DRAWS).
    // With trace_rt_ set, trace draws that write that surface (any MRT slot) instead.
    trace_draw_ = false;
    if (trace_draws_ > 0) {
        const u64 want = trace_rt_;
        if (want == ~0ull) // "all": every draw
            trace_draw_ = true;
        for (u32 i = 0; i < count && !trace_draw_; i++)
            trace_draw_ = colors[i] && (want ? colors[i]->gpu_va == want : presented_cpu_.count(colors[i]->cpu_va) != 0);
    }
    if (trace_draw_) {
        trace_draws_--;
        std::string rts;
        for (u32 i = 0; i < count; i++)
            rts += colors[i] ? fmt::format(" {:#x}/{:#x}", colors[i]->gpu_va, colors[i]->format) : " -";
        std::string attrs;
        for (u32 i = 0; i < 32; i++)
            if (vs->info.attrib_in_mask & (1u << i)) {
                const u32 f = m.attrib[i];
                attrs += fmt::format(" {}:b{}+{}/s{:x}t{}{}", i, f & 0x1F, (f >> 7) & 0x3FFF, (f >> 21) & 0x3F, (f >> 27) & 7,
                                     (f & 0x40) ? "c" : "");
            }
        std::string cbs;
        for (u32 i = 0; i < 18; i++)
            if (vs->info.cbuf_mask & (1u << i))
                cbs += fmt::format(" c{}={:#x}@{:#x}", i, m.cb[0][i].size, m.cb[0][i].address);
        std::string progs;
        for (u32 pidx = 0; pidx < kNumGraphicsStages; pidx++)
            progs += fmt::format(" s{}={:#x}", pidx, m.program[pidx]);
        LOG_INFO("Renderer", "TRACE attrs{} | {} | vs cbufs{} | progs{} topo {} | base vertex {:#x} base instance {:#x} idxfmt {} first {}",
                 attrs, trace_vb_, cbs, progs, dr.topology, m.base_vertex, m.base_instance, m.index_format, dr.first);
        // CPU check of the first triangle: attribute-5 positions through bone 0 (c3[14..16]) and c3[10..13].
        if ((vs->info.cbuf_mask & 8) && trace_vb_stride_ && indices.size() >= 3) {
            float c[20][4]{};
            g.ReadGpu(m.cb[0][3].address, c, std::min<size_t>(sizeof(c), m.cb[0][3].size));
            const u32 f5 = m.attrib[5], off5 = (f5 >> 7) & 0x3FFF;
            std::string tri;
            for (u32 k = 0; k < 3; k++) {
                const size_t at = size_t(indices[k] - min_v) * trace_vb_stride_ + off5;
                if (at + 12 > trace_vb_data_.size())
                    break;
                float p[4] = {0, 0, 0, 1};
                std::memcpy(p, &trace_vb_data_[at], 12);
                float w[4] = {0, 0, 0, 1};
                for (int r = 0; r < 3; r++)
                    w[r] = p[0] * c[14 + r][0] + p[1] * c[14 + r][1] + p[2] * c[14 + r][2] + c[14 + r][3];
                float clip[4];
                for (int col = 0; col < 4; col++)
                    clip[col] = w[0] * c[10][col] + w[1] * c[11][col] + w[2] * c[12][col] + c[13][col];
                tri += fmt::format(" v{}=({:g},{:g},{:g}) ndc=({:.3f},{:.3f},{:.4f})", indices[k], p[0], p[1], p[2],
                                   clip[0] / clip[3], clip[1] / clip[3], clip[2] / clip[3]);
            }
            u32 behind = 0, far_off = 0, total = 0;
            float min_w = 1e30f;
            for (size_t k = 0; k + 2 < indices.size(); k += 3) {
                bool b = false, f = false;
                for (int e = 0; e < 3; e++) {
                    const size_t at = size_t(indices[k + e] - min_v) * trace_vb_stride_ + off5;
                    if (at + 12 > trace_vb_data_.size())
                        continue;
                    float p[3];
                    std::memcpy(p, &trace_vb_data_[at], 12);
                    float w[3];
                    for (int r = 0; r < 3; r++)
                        w[r] = p[0] * c[14 + r][0] + p[1] * c[14 + r][1] + p[2] * c[14 + r][2] + c[14 + r][3];
                    float clip[4];
                    for (int col = 0; col < 4; col++)
                        clip[col] = w[0] * c[10][col] + w[1] * c[11][col] + w[2] * c[12][col] + c[13][col];
                    min_w = std::min(min_w, clip[3]);
                    b |= clip[3] <= 0;
                    f |= std::abs(clip[0] / clip[3]) > 4 || std::abs(clip[1] / clip[3]) > 4;
                }
                total++, behind += b, far_off += f;
            }
            LOG_INFO("Renderer", "TRACE tri{} | tris {} behind-camera {} far {} min_w {:g}", tri, total, behind, far_off, min_w);
        }
        if (ps) {
            for (u32 cb : {1u, 3u}) {
                if (!(ps->info.cbuf_mask & (1u << cb)))
                    continue;
                float rows[176][4]{};
                g.ReadGpu(m.cb[4][cb].address, rows, std::min<size_t>(sizeof(rows), m.cb[4][cb].size));
                const u32 n = std::min<u32>(176, m.cb[4][cb].size / 16);
                for (u32 base = 0; base < n; base += 16) {
                    std::string r;
                    for (u32 k = base; k < std::min(n, base + 16); k++)
                        r += fmt::format(" [{}]({:g},{:g},{:g},{:g})", k, rows[k][0], rows[k][1], rows[k][2], rows[k][3]);
                    LOG_INFO("Renderer", "TRACE ps c{} size {:#x}:{}", cb, m.cb[4][cb].size, r);
                }
            }
        }
        if (vs->info.cbuf_mask & 8) {
            float rows[20][4]{};
            g.ReadGpu(m.cb[0][3].address, rows, std::min<size_t>(sizeof(rows), m.cb[0][3].size));
            std::string r;
            for (auto& row : rows)
                r += fmt::format(" ({:g},{:g},{:g},{:g})", row[0], row[1], row[2], row[3]);
            LOG_INFO("Renderer", "TRACE c3[0..19]{}", r);
        }
        LOG_INFO("Renderer", "TRACE ib {:#x} first {} count {} indexed {}", m.index_addr, dr.first, dr.count, dr.indexed);
        LOG_INFO("Renderer", "TRACE vp sz {:g} tz {:g} sy {:g} near {:g} far {:g}", sz, tz, sy, m.depth_near, m.depth_far);
        LOG_INFO("Renderer", "TRACE draw vs {:016x} ps {:016x} n {} rts{} blend0 {} cmask {:#x} depth {} ztest {} zwrite {} zfunc {:#x}",
                 vs->hash, ps ? ps->hash : 0, indices.size(), rts, m.blend_enable[0], m.color_mask[0],
                 depth ? fmt::format("{:#x}/{:#x}", depth->gpu_va, depth->format) : "-", m.depth_test,
                 m.depth_write, m.depth_func);
        LOG_INFO("Renderer", "TRACE blend0 eq {:#x}/{:#x} rgb {:#x} {:#x} alpha {:#x} {:#x} color ({:g},{:g},{:g},{:g})",
                 m.blend[0].eq_rgb, m.blend[0].eq_a, m.blend[0].src_rgb, m.blend[0].dst_rgb, m.blend[0].src_a,
                 m.blend[0].dst_a, m.blend_color[0], m.blend_color[1], m.blend_color[2], m.blend_color[3]);
        LOG_INFO("Renderer", "TRACE stencil en {} func {:#x} ref {:#x} fmask {:#x} wmask {:#x} ops {:#x}/{:#x}/{:#x} back func {:#x} ops {:#x}/{:#x}/{:#x} cull {} {:#x} front ccw {}",
                 m.stencil_test, m.stencil_front.func, m.stencil_ref, m.stencil_read_mask, m.stencil_write_mask,
                 m.stencil_front.op_fail, m.stencil_front.op_zfail, m.stencil_front.op_zpass, m.stencil_back.func,
                 m.stencil_back.op_fail, m.stencil_back.op_zfail, m.stencil_back.op_zpass, m.cull_enable, m.cull_face, m.front_ccw);
    }
    // ---- per stage resources
    Prof(kProfResources);
    bool samples_screen = false; // (wide screen: this draw's pixel shader samples a screen-sized render target)
    auto bind_stage = [&](HostShader* s, u32 stage_index, bool is_vs) {
        // constant buffers
        Prof(kProfCbufs);
        ID3D11Buffer* cbs[13]{};
        u32 cb_first[13]{}, cb_num[13]{}; // ring ranges (constants)
        const bool ring = dc.Ring();
        const u64 ring_gen = dc.RingGen();
        ID3D11ShaderResourceView* raws[13]{}; // dynamically indexed constant buffers as raw views (t32+)
        for (u32 i = 0; i < 13; i++) {
            if (!(s->info.cbuf_mask & (1u << i)))
                continue;
            const auto& b = m.cb[stage_index][i];
            if (!b.enabled || !b.size)
                continue;
            if (LearnEnabled() && LearnOnce(b.address ^ (u64(stage_index * 32 + i) << 56) ^ 0x5A5A))
                LOG_INFO("Learn", "cbuf stage {} slot {} address {:#x} size {:#x}", stage_index, i, b.address, b.size);
            static thread_local std::vector<u8> tmp;
            // Upload only what the shader can read: its highest static row, or everything for dynamic indexing.
            const bool dyn = s->info.cbuf_dyn_mask & (1u << i);
            const u32 need = dyn ? 65536u : s->info.cbuf_rows[i] * 16u;
            const u32 size = u32(common::AlignUp(std::max<u32>(std::min<u32>({b.size, 65536u, need}), 16u), 16));
            SyncGuest(b.address, size, 6);
            // Same bytes as this slot's last upload: keep the buffer (most draws share material/scene constants).
            CbShadow& sh = cb_shadow_[stage_index * 32 + i];
            const u8* src = g.GpuPtr(b.address, size);
            // A dynamically indexed buffer is read through its raw view (all of it); its cbuffer holds only the rows
            // the shader reads statically (the translator declares it that size).
            const u32 cb_size = dyn ? u32(common::AlignUp(std::max<u32>(std::min<u32>(size, s->info.cbuf_rows[i] * 16u), 16u), 16))
                                    : size;
            // Large ones (64 KB windows several draws a frame bind in turn) keep a raw buffer per address.
            if (dyn && src && !trace_draw_ && size >= kRawByAddressMin) {
                bool changed;
                // (driver constant buffers in host memory are written between draws without an epoch change)
                raws[i] = dc.RawByAddress(b.address, src, size, frame_counter_, b.address < Gpu::kHostBase ? g.MemEpoch() : 0, changed);
                if (!changed && sh.by_address && sh.addr == b.address && sh.cb_size >= cb_size && sh.gen == ring_gen) {
                    cbs[i] = sh.buf;
                    cb_first[i] = sh.first, cb_num[i] = sh.num;
                    g_prof_cb_same++;
                    continue;
                }
                cbs[i] = dc.ConstantAt(stage_index * 32 + i, src, cb_size, cb_first[i], cb_num[i]);
                sh.first = cb_first[i], sh.num = cb_num[i], sh.gen = dc.RingGen();
                sh.addr = b.address;
                sh.data.clear();
                sh.buf = cbs[i];
                sh.raw = nullptr;
                sh.cb_size = cb_size;
                sh.by_address = true;
                g_prof_cb_bytes += cb_size + (changed ? size : 0);
                g_prof_cb_uploads++;
                g_prof_cb_dyn_bytes += cb_size + (changed ? size : 0);
                continue;
            }
            if (src && !trace_draw_ && sh.addr == b.address && sh.data.size() == size && (!dyn || sh.raw) &&
                sh.cb_size >= cb_size && sh.gen == ring_gen && std::memcmp(src, sh.data.data(), size) == 0) {
                cbs[i] = sh.buf;
                cb_first[i] = sh.first, cb_num[i] = sh.num;
                if (dyn)
                    raws[i] = sh.raw;
                g_prof_cb_same++;
                continue;
            }
            // Contiguous guest memory is uploaded straight from its host copy (no staging copy per upload).
            const u8* data = src;
            if (!data || trace_draw_) {
                tmp.resize(size);
                g.ReadGpu(b.address, tmp.data(), size);
                data = tmp.data();
            }
            cbs[i] = dc.ConstantAt(stage_index * 32 + i, data, cb_size, cb_first[i], cb_num[i]);
            sh.first = cb_first[i], sh.num = cb_num[i], sh.gen = dc.RingGen();
            sh.addr = b.address;
            sh.data.assign(data, data + size);
            sh.buf = cbs[i];
            sh.raw = nullptr;
            sh.cb_size = cb_size;
            sh.by_address = false;
            g_prof_cb_bytes += cb_size + (dyn ? size : 0);
            g_prof_cb_uploads++;
            if (dyn)
                g_prof_cb_dyn_bytes += cb_size + size;
            if (trace_draw_ && !is_vs && size >= 13 * 16) {
                const float* f = reinterpret_cast<const float*>(data);
                LOG_INFO("Renderer", "TRACE upload ps c{} {:#x}@{:#x} size {:#x} dyn {} rows10-12.w {:g} {:g} {:g}", i, b.size, b.address, size,
                         (s->info.cbuf_dyn_mask >> i) & 1, f[10 * 4 + 3], f[11 * 4 + 3], f[12 * 4 + 3]);
            }
            if (dyn) {
                ID3D11ShaderResourceView* raw = dc.RawBuffer(stage_index * 32 + i, data, size);
                sh.raw = raw;
                raws[i] = raw;
            }
        }
        dc.FlushConstants(); // (the ring was mapped once for this stage's uploads)
        // textures
        Prof(kProfTextures);
        ID3D11ShaderResourceView* srvs[32]{};
        ID3D11SamplerState* smps[16]{};
        read_stage_textures(s, stage_index);
        const u64 tsc_base = m.tsc_base;
        for (auto& t : s->info.textures) {
            if (t.slot >= 32)
                continue;
            const StageTexture& st = stage_textures[is_vs ? 0 : 1][t.slot];
            const u32 handle = st.handle;
            const TicEntry& tic = st.tic;
            if (LearnEnabled() && LearnOnce((u64(handle) << 16) ^ (u64(stage_index) << 8) ^ t.cbuf_offset ^ (1ull << 63)))
                LOG_INFO("Learn", "texture stage {} cbuf {} offset {:#x} handle {:#x}", stage_index, kTextureHandleCb,
                         t.cbuf_offset, handle);
            const u32 tic_idx = handle & 0xFFFFF, tsc_idx = (handle >> 20) & 0xFFF;
            u32 tsc[8];
            g.ReadGpu(tsc_base + u64(tsc_idx) * 32, tsc, 32);
            u32 swz = 0xB1A;
            const u64 tg0 = g_prof_timing ? ProfNow() : 0;
            srvs[t.slot] = textures_->Get(tic, t, swz);
            // (option: no character rings) the lighting pass's unlit ground decals, without them
            if (!is_vs && hle::hud::Off(hle::hud::kRings) && tic.IsBuffer() && tic.Format() == 1 &&
                tic.Width() == hle::hud::kDecals * hle::hud::kDecalRows)
                srvs[t.slot] = DecalsWithoutRings(tic.Address(), srvs[t.slot]);
            if (g_prof_timing)
                g_prof_tex_get_ns += ProfNow() - tg0;
            if (g_profile)
                g_prof_tex_calls++;
            if (frame_counter_ - recent_wanted_ <= 120)
                NoteTexture(srvs[t.slot], tic.Address(), tic.Width(), tic.Height(), tic.Format(),
                            FindSurfaceByGpu(tic.Address()) != nullptr);
            if (cap)
                cap->Texture(is_vs, t.slot, handle, tic, srvs[t.slot], FindSurfaceByGpu(tic.Address()) != nullptr);
            if (trace_draw_)
                LOG_INFO("Renderer", "    {} tex slot {} handle {:#x} tic {} addr {:#x} fmt {:#x} type {} {}x{} w0 {:#x} swz {:#x} srgb {} mips {} {}", is_vs ? "VS" : "PS",
                         t.slot, handle, tic_idx, tic.Address(), tic.Format(), tic.Type(), tic.Width(), tic.Height(), tic.w[0], swz, tic.Srgb(), tic.MaxMip(),
                         FindSurfaceByGpu(tic.Address()) ? "(render target)" : "");
            drv.swizzle[t.slot][0] = swz;
            drv.swizzle[t.slot][1] = TextureScale(tic.Address(), t.dim == shader::TexDim::Tex2D && !t.array);
            // Wide screen: a draw that samples a screen-sized render target fills the screen (composite, blur, fade).
            if (ui_squeeze_ > 0 && !is_vs)
                if (const Surface* rt = FindSurfaceByGpu(tic.Address()); rt && rt->screen_like)
                    samples_screen = true;
            // The composite into a presented target (HUD at its own resolution): a frame-sized scene target sampled
            // there is replaced by its upscaled copy, which has the presented target's scale.
            if (hud_scale_ && colors[0] && colors[0]->scale3 == hud_scale_ && present_vas_.count(colors[0]->gpu_va))
                if (const Surface* src = FindSurfaceByGpu(tic.Address());
                    src && !src->depth && src->screen_like && src->scale3 != hud_scale_ && src->width == colors[0]->width &&
                    src->height == colors[0]->height) {
                    if (comp_srcs_.insert(src->gpu_va).second) // (upscaled from the next draw into a presented target on)
                        LOG_INFO("Renderer", "upscaler: the scene {:#x} is composited into {:#x}: upscaled before the HUD",
                                 src->gpu_va, colors[0]->gpu_va);
                    else if (comp_ready_ && src->gpu_va == comp_src_va_ && comp_serial_ == src->write_serial) {
                        srvs[t.slot] = comp_srv_[2].Get();
                        drv.swizzle[t.slot][1] = hud_scale_;
                    }
                }
            const u64 ts0 = g_prof_timing ? ProfNow() : 0;
            if (t.sampler < 16)
                smps[t.sampler] = textures_->GetSampler(tsc, t.shadow);
            if (g_prof_timing)
                g_prof_tex_samp_ns += ProfNow() - ts0;
        }
        StageBinds& sb = binds_[is_vs ? 0 : 1];
        if (is_vs) {
            if (ring)
                BindCbRanges(sb.cb, sb.cb_first, sb.cb_num, cbs, cb_first, cb_num, 13,
                             [&](u32 s, u32 n, ID3D11Buffer* const* p, const u32* f, const u32* c) { dc.Ctx1()->VSSetConstantBuffers1(s, n, p, f, c); });
            else
                BindRange(sb.cb, cbs, 0, 13, [&](u32 s, u32 n, ID3D11Buffer* const* p) { ctx_->VSSetConstantBuffers(s, n, p); });
            BindRange(sb.srv, srvs, 0, 32, [&](u32 s, u32 n, ID3D11ShaderResourceView* const* p) { ctx_->VSSetShaderResources(s, n, p); });
            BindRange(sb.srv, raws, 32, 13, [&](u32 s, u32 n, ID3D11ShaderResourceView* const* p) { ctx_->VSSetShaderResources(s, n, p); });
            BindRange(sb.smp, smps, 0, 16, [&](u32 s, u32 n, ID3D11SamplerState* const* p) { ctx_->VSSetSamplers(s, n, p); });
        } else {
            if (ring)
                BindCbRanges(sb.cb, sb.cb_first, sb.cb_num, cbs, cb_first, cb_num, 13,
                             [&](u32 s, u32 n, ID3D11Buffer* const* p, const u32* f, const u32* c) { dc.Ctx1()->PSSetConstantBuffers1(s, n, p, f, c); });
            else
                BindRange(sb.cb, cbs, 0, 13, [&](u32 s, u32 n, ID3D11Buffer* const* p) { ctx_->PSSetConstantBuffers(s, n, p); });
            BindRange(sb.srv, srvs, 0, 32, [&](u32 s, u32 n, ID3D11ShaderResourceView* const* p) { ctx_->PSSetShaderResources(s, n, p); });
            BindRange(sb.srv, raws, 32, 13, [&](u32 s, u32 n, ID3D11ShaderResourceView* const* p) { ctx_->PSSetShaderResources(s, n, p); });
            BindRange(sb.smp, smps, 0, 16, [&](u32 s, u32 n, ID3D11SamplerState* const* p) { ctx_->PSSetSamplers(s, n, p); });
        }
    };
    // Unbind surfaces that may also be used as textures this draw (D3D forbids read/write hazards).
    dc.RingReserve(2 * 13 * 65536); // both stages' constant buffers at most
    bind_stage(vs, 0, true);
    if (ps)
        bind_stage(ps, 4, false);
    // Wide screen (the game draws its 16:9 layout stretched to the window's shape): the HUD and menus, drawn
    // straight into a presented target, are squeezed back to their own shape in the middle of the screen.
    if (ui_squeeze_ > 0 && !samples_screen && colors[0] && present_vas_.count(colors[0]->gpu_va)) {
        const float k = ui_squeeze_, tw = float(colors[0]->width) * float(colors[0]->scale3) / 3.0f, off = tw * (1 - k) / 2;
        D3D11_VIEWPORT vp = pipe_.vp;
        vp.TopLeftX = vp.TopLeftX * k + off;
        vp.Width *= k;
        pipe_.vp = vp;
        ctx_->RSSetViewports(1, &vp);
        D3D11_RECT sr = pipe_.scissor;
        if (sr.right < 16384) {
            sr.left = LONG(float(sr.left) * k + off);
            sr.right = LONG(float(sr.right) * k + off + 0.999f);
            pipe_.scissor = sr;
            ctx_->RSSetScissorRects(1, &sr);
        }
    }
    if (vel_candidate) {
        // This draw's vertex constant buffers 3..12 are kept for the next frame; a velocity draw gets last frame's
        // (pcb{i}, t51..t60).
        DrawCbs& cur = vel_cur_cbs_[vel_key];
        cur.data.clear();
        for (u32 i = 0; i < 10; i++) {
            const ConstBufferBinding& c = m.cb[kCbVertex][3 + i];
            cur.off[i] = u32(cur.data.size());
            cur.size[i] = c.enabled ? std::min<u32>(c.size, 0x10000) : 0;
            if (cur.size[i]) {
                cur.data.resize(cur.off[i] + cur.size[i]);
                g.ReadGpuPartial(c.address, cur.data.data() + cur.off[i], cur.size[i]);
            }
        }
        vel_draws_++;
        vel_matched_ += vel_matched;
    }
    if (vel) {
        const DrawCbs& cur = vel_cur_cbs_[vel_key];
        const DrawCbs& prev = vel_prev_cbs_.find(vel_key)->second; // (vel implies matched)
        static thread_local std::vector<u8> pad;
        ID3D11ShaderResourceView* pcb[10]{};
        for (u32 i = 0; i < 10; i++) {
            if (!cur.size[i])
                continue;
            const u8* p = prev.data.data() + prev.off[i];
            if (prev.size[i] < cur.size[i]) { // (as large as this frame's: reads past last frame's end give 0)
                pad.assign(cur.size[i], 0);
                std::memcpy(pad.data(), p, prev.size[i]);
                p = pad.data();
            }
            pcb[i] = dc.RawBuffer(224 + i, p, cur.size[i]);
        }
        ctx_->VSSetShaderResources(51, 10, pcb);
        // vel_params (t47): the viewport as set (jitter included), then the jitter in host pixels
        const float params[8] = {vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, jittered ? jitter_x_ : 0.0f,
                                 jittered ? jitter_y_ : 0.0f, 0, 0};
        ID3D11ShaderResourceView* pv = dc.RawBuffer(234, params, sizeof(params));
        ctx_->PSSetShaderResources(47, 1, &pv);
    }
    Prof(kProfResources);

    // Driver constants rarely change between consecutive draws: re-upload only when they do.
    static DriverConstants last_drv;
    ID3D11Buffer*& last_drv_cb = g_last_drv_cb;
    if (!last_drv_cb || std::memcmp(&last_drv, &drv, sizeof(drv)) != 0) {
        last_drv = drv;
        last_drv_cb = dc.Constant(1000, &drv, sizeof(drv));
    }
    ID3D11Buffer* drv_cb = last_drv_cb;
    BindRange(binds_[0].cb, &drv_cb, 13, 1, [&](u32 s, u32 n, ID3D11Buffer* const* p) { ctx_->VSSetConstantBuffers(s, n, p); });
    BindRange(binds_[1].cb, &drv_cb, 13, 1, [&](u32 s, u32 n, ID3D11Buffer* const* p) { ctx_->PSSetConstantBuffers(s, n, p); });

    if (pipe_.vs != vs->vs.Get()) {
        pipe_.vs = vs->vs.Get();
        ctx_->VSSetShader(pipe_.vs, nullptr, 0);
    }
    if (ID3D11PixelShader* p = !ps ? nullptr : m.alpha_test ? shaders_->WithAlphaTest(ps) : ps->ps.Get(); pipe_.ps != p) {
        pipe_.ps = p;
        ctx_->PSSetShader(p, nullptr, 0);
    }
    if (debug_mode_ >= 1) { // MUA3_DEBUG_PS=1: solid magenta; 2: real shaders; both without blend/depth
        if (debug_mode_ == 1)
            ctx_->PSSetShader(debug_ps_.Get(), nullptr, 0);
        ctx_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        ctx_->OMSetDepthStencilState(nullptr, 0);
    }
    if (pipe_.gs) {
        pipe_.gs = nullptr;
        ctx_->GSSetShader(nullptr, nullptr, 0);
    }

    static int traced = 0;
    if (traced < 12) {
        traced++;
        LOG_INFO("Renderer", "DRAW vs {:016x} ps {:016x} topo {} idx {} n {} [{}..{}] rt0 {:#x} fmt {:#x} {}x{} vp ({},{} {}x{}) flip {} sz {} tz {}",
                 vs->hash, ps ? ps->hash : 0, dr.topology, dr.indexed, indices.size(), min_v, max_v,
                 colors[0] ? colors[0]->gpu_va : 0, colors[0] ? colors[0]->format : 0, colors[0] ? colors[0]->width : 0,
                 colors[0] ? colors[0]->height : 0, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, flip, sz, tz);
        LOG_INFO("Renderer", "     scissor en {} ({},{})-({},{}) cmask0 {:#x} blend0 {} rtc {:#x} depth {} attr0 {:#x} attr1 {:#x} vb0 {:#x} {:#x}",
                 m.scissor_enable, sr.left, sr.top, sr.right, sr.bottom, m.color_mask[0], m.blend_enable[0], count,
                 depth ? 1 : 0, m.attrib[0], m.attrib[1], m.streams[0].stride,
                 m.streams[0].addr);
    }
    ComPtr<ID3D11Query> pick_query;
    if (picking) {
        D3D11_QUERY_DESC qd{D3D11_QUERY_OCCLUSION, 0};
        dev_->CreateQuery(&qd, &pick_query);
        ctx_->Begin(pick_query.Get());
    }
    if (cap)
        cap->Submit(vs->hash, ps ? ps->hash : 0, index_count);
    Prof(kProfSubmit);
    if (cap)
        cap->GpuBegin(ctx_);
    if (indirect_quads)
        ctx_->DrawIndexedInstancedIndirect(quad_args_buf_.Get(), 0);
    else if (direct && indirect)
        ctx_->DrawInstancedIndirect(indirect->buf.Get(), u32(dr.indirect_args - indirect->addr));
    else if (direct)
        ctx_->DrawInstanced(index_count, 1, u32(s32(dr.first) + base_vertex), 0);
    else
        ctx_->DrawIndexedInstanced(index_count, 1, 0, base_vertex, 0);
    if (cap)
        cap->GpuEnd(ctx_);
    if (pick_query) {
        ctx_->End(pick_query.Get());
        UINT64 samples = 0;
        while (ctx_->GetData(pick_query.Get(), &samples, sizeof(samples), 0) == S_FALSE) {
        }
        if (samples || counting)
            LOG_INFO("Renderer", "{} draw vs {:016x} ps {:016x} rt0 {:#x} n {} blend {} zwrite {} samples {}",
                     counting ? "OCCL" : "PICK", vs->hash, ps ? ps->hash : 0, colors[0] ? colors[0]->gpu_va : 0,
                     indices.size(), m.blend_enable[0], m.depth_write, samples);
    }
    draws_ok++;
    for (u32 i = 0; i < count; i++)
        if (colors[i] && (m.color_mask[i] | m.color_mask[0]))
            colors[i]->write_serial = ++surface_writes_;
    if (depth && (m.depth_write || m.stencil_test))
        depth->write_serial = ++surface_writes_;

    // Texture bindings stay in place: binding a surface as an output later unbinds it (and resets the cache).
}

// A frame far longer than usual (a stutter) logs what this thread did during it: waits for shader compiles, programs
// and integer variants seen for the first time, driver shader objects created, texture uploads, and (MUA3_PROFILE)
// the draw sections. Little of that in a long frame means the time went elsewhere (guest code, NVN layer).
static u64 g_hitch_prof[kProfCount];
constexpr s64 kShaderWaitBudgetNs = 30'000'000;
void D3D11Renderer::ReportHitch() {
    static auto last = std::chrono::steady_clock::now();
    static u64 uploads = 0, realize_ns = 0, realized = 0;
    static u32 programs = 0, variants = 0;
    const auto now = std::chrono::steady_clock::now();
    const double ms = double((now - last).count()) / 1e6;
    last = now;
    ShaderCache& sc = *shaders_;
    if (ms > 50 && frame_counter_ > 300) {
        std::string prof;
        if (g_profile)
            for (int i = 0; i < kProfCount; i++)
                prof += fmt::format(" {} {:.1f}", kProfNames[i], double(g_prof_ns[i] - g_hitch_prof[i]) / 1e6);
        LOG_WARN("Hitch", "frame {:.1f} ms: shader wait {:.1f} ms, new programs {} variants {}, driver shaders {} "
                          "({:.1f} ms), texture uploads {}, compiles pending {}{}{}",
                 ms, double(kShaderWaitBudgetNs - shader_wait_ns_) / 1e6, sc.new_programs - programs, sc.new_variants - variants,
                 sc.realized - realized, double(sc.realize_ns - realize_ns) / 1e6, textures_->uploads - uploads,
                 sc.pending.load(), prof.empty() ? "" : " | ms:", prof);
    }
    uploads = textures_->uploads;
    realize_ns = sc.realize_ns;
    realized = sc.realized;
    programs = sc.new_programs;
    variants = sc.new_variants;
    std::memcpy(g_hitch_prof, g_prof_ns, sizeof(g_prof_ns));
}

// Culling lists are keyed by where they start, which moves as the view changes, so the maps keep growing. Past 65,536
// entries the ones not written in the last 8 frames go, between frames. (They used to be cleared outright the moment
// the map got that big, mid-frame: the frame's lists recorded before that point were lost, and the draws reading them
// fell back to list memory the host never wrote. Walking through ST010 did that every few seconds: #19's flashes.)
void D3D11Renderer::EvictCullLists() {
    if (cull_lists_.size() <= 65536)
        return;
    const u32 now = u32(frame_counter_);
    for (auto it = cull_lists_.begin(); it != cull_lists_.end();)
        if (now - it->second.frame > 8) {
            cull_src_.erase(it->first);
            it = cull_lists_.erase(it);
        } else
            ++it;
}

void D3D11Renderer::Present(const PresentInfo& p) {
    const u64 present_t0 = g_cpu_on ? ProfNow() : 0;
    std::lock_guard ctx_lock(ContextMutex());
    EvictCullLists();
    frame_counter_++;
    G().Mem().FrameTick();
    if (!device_removed_.load(std::memory_order_relaxed) && dev_->GetDeviceRemovedReason() != S_OK)
        device_removed_ = true; // (the UI thread recreates the device: platform::Display::RecoverDevice)
    g_object_failed = false;
    shaders_->Tick();
    ReportHitch();
    // D3D11 allows 4,096 live state objects of each kind and gets very slow near that limit: draws whose depth bias
    // changes every frame make a new rasterizer state each time (a 3 s freeze and then failed creations, in an
    // ultimate move). Past 1,024 the caches start over; objects still bound stay alive in the context until replaced.
    if (g_dc && (g_dc->blend.size() > 1024 || g_dc->depth.size() > 1024 || g_dc->raster.size() > 1024)) {
        LOG_INFO("Renderer", "state object caches flushed ({} blend, {} depth-stencil, {} rasterizer)", g_dc->blend.size(),
                 g_dc->depth.size(), g_dc->raster.size());
        g_dc->blend.clear();
        g_dc->depth.clear();
        g_dc->raster.clear();
        g_seen.blend = g_seen.depth = g_seen.raster = ~0u; // recomputed (and recreated) at the next draw
        g_seen.blend_obj = nullptr;
        g_seen.depth_obj = nullptr;
        g_seen.raster_obj = nullptr;
        InvalidatePipe();
    }
    common::g_last_present_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                                    std::memory_order_relaxed);
    // Per frame, draws may wait this long for shaders the game just asked for: a bytecode cache hit makes it, a real
    // compile (FXC, tens to hundreds of ms) leaves the draw out for a frame or two instead of freezing the game.
    shader_wait_ns_ = kShaderWaitBudgetNs;
    ProfFrame(frame_counter_);
    if (g_profile && frame_counter_ % 150 == 0) {
        std::string line;
        const double timed = std::max<u32>(g_prof_timed - g_prof_timing, 1); // (the frame just picked has not run)
        for (int i = 0; i < kProfCount; i++)
            line += fmt::format(" {} {:.2f}", kProfNames[i], g_prof_ns[i] / timed / 1e6);
        static u64 last_reuploads = 0;
        LOG_INFO("Profile", "per frame (ms):{} | draws {} vb {:.1f} MB cb {:.1f} MB indices {}k | tex reuploads {:.1f} geom {}/{}",
                 line, g_prof_draws / 150, g_prof_vb_bytes / 150 / 1048576.0, g_prof_cb_bytes / 150 / 1048576.0,
                 g_prof_ib_count / 150 / 1000, (textures_->reuploads - last_reuploads) / 150.0, index_cache_.size(),
                 vertex_cache_.size());
        last_reuploads = textures_->reuploads;
        LOG_INFO("Profile", "  constant buffers: {} uploads/frame ({:.1f} MB, {:.1f} MB of it dynamically indexed), {} unchanged",
                 g_prof_cb_uploads / 150, g_prof_cb_bytes / 150 / 1048576.0, g_prof_cb_dyn_bytes / 150 / 1048576.0, g_prof_cb_same / 150);
        LOG_INFO("Profile", "  large raw constant buffers: {} compared/frame, {} known unchanged/frame", g_prof_raw_cmp / 150,
                 g_prof_raw_skip / 150);
        g_prof_cb_uploads = g_prof_cb_same = g_prof_cb_dyn_bytes = g_prof_raw_cmp = g_prof_raw_skip = 0;
        LOG_INFO("Profile", "  copy-backs: {:.1f} queued/frame ({:.2f} MB), {:.2f} blocking waits/frame costing {:.2f} ms, {:.1f} resident binds/frame",
                 g_prof_rb_queued / 150.0, g_prof_rb_bytes / 150 / 1048576.0, g_prof_rb_waits / 150.0, g_prof_rb_wait_ns / 150e6,
                 g_prof_resident / 150.0);
        g_prof_resident = 0;
        LOG_INFO("Profile", "  copy-back pages: {:.0f} compared/frame, {:.0f} changed; {:.1f} polls/frame found none ready",
                 g_prof_rb_pages / 150.0, g_prof_rb_changed_pages / 150.0, g_prof_rb_not_ready / 150.0);
        g_prof_rb_pages = g_prof_rb_changed_pages = g_prof_rb_not_ready = 0;
        static u64 last_tex_track = 0;
        LOG_INFO("Profile", "  write tracking re-armed per frame: textures {:.0f} KB, compute {:.0f} KB, index/vertex {:.0f} KB",
                 (textures_->tracked_bytes - last_tex_track) / 150.0 / 1024, g_prof_track_bytes[1] / 150.0 / 1024,
                 g_prof_track_bytes[2] / 150.0 / 1024);
        last_tex_track = textures_->tracked_bytes;
        g_prof_track_bytes[1] = g_prof_track_bytes[2] = 0;
        LOG_INFO("Profile", "  waits by consumer: compute {} texture {} cull-index {} cull-counter {} index {} vertex {} cbuf {} geometry {}",
                 g_prof_rb_site[0], g_prof_rb_site[1], g_prof_rb_site[2], g_prof_rb_site[3], g_prof_rb_site[4], g_prof_rb_site[5],
                 g_prof_rb_site[6], g_prof_rb_site[7]);
        LOG_INFO("Profile", "  waits inside compute: overlap {} stale {} grow-fallback {} sync-region {}", g_prof_rb_site[8], g_prof_rb_site[9],
                 g_prof_rb_site[10], g_prof_rb_site[11]);
        std::memset(g_prof_rb_site, 0, sizeof(g_prof_rb_site));
        g_prof_rb_queued = g_prof_rb_bytes = g_prof_rb_waits = g_prof_rb_wait_ns = 0;
        static u64 last_uploads = 0, last_unchanged = 0;
        LOG_INFO("Profile", "  textures: {} lookups/frame, Get {:.2f} ms, samplers {:.2f} ms, uploads {:.1f}/frame, "
                            "CPU-written but unchanged {:.1f}/frame",
                 g_prof_tex_calls / 150, g_prof_tex_get_ns / timed / 1e6, g_prof_tex_samp_ns / timed / 1e6,
                 (textures_->uploads - last_uploads) / 150.0, (textures_->unchanged_rewrites - last_unchanged) / 150.0);
        last_uploads = textures_->uploads;
        last_unchanged = textures_->unchanged_rewrites;
        g_prof_tex_get_ns = g_prof_tex_samp_ns = g_prof_tex_calls = 0;
        std::memset(g_prof_ns, 0, sizeof(g_prof_ns));
        std::memset(g_hitch_prof, 0, sizeof(g_hitch_prof));
        g_prof_timed = g_prof_timing; // (the frame about to run counts toward the next report)
        g_prof_vb_bytes = g_prof_cb_bytes = g_prof_ib_count = g_prof_draws = 0;
    }
    // Copy this frame's compute results back (applied to guest memory once the copies land, a frame or so later;
    // host-side reads of that memory force it earlier via SyncGuest).
    if (gpu_dirty_any_) {
        for (auto& b : gbufs_)
            if (b->gpu_dirty)
                QueueReadback(*b);
        gpu_dirty_any_ = false;
    }
    PollReadbacks(false);
    std::erase_if(gbufs_, [&](auto& b) { return !b->in_flight && frame_counter_ - b->last_use > 600; });
    g_dc->TrimRawByAddress(frame_counter_, 600);
    active_stale_ = true;
    for (auto* cache : {&index_cache_, &vertex_cache_})
        std::erase_if(*cache, [&](auto& kv) {
            const u64 idle = frame_counter_ - kv.second.last_use;
            return idle > 600 || (!kv.second.buf && !kv.second.streaming && idle > 2);
        });
    {
        // D3D debug layer messages (only present when MUA3_D3D_DEBUG is set)
        ComPtr<ID3D11InfoQueue> q;
        if (SUCCEEDED(dev_->QueryInterface(__uuidof(ID3D11InfoQueue), (void**)&q))) {
            const UINT64 n = q->GetNumStoredMessages();
            for (UINT64 i = 0; i < n && i < 20; i++) {
                SIZE_T len = 0;
                q->GetMessage(i, nullptr, &len);
                std::vector<u8> buf(len);
                auto* msg = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
                q->GetMessage(i, msg, &len);
                LOG_WARN("D3D11", "{}", std::string(msg->pDescription, msg->DescriptionByteLength));
            }
            q->ClearStoredMessages();
        }
    }
    textures_->NextFrame();
    if (const auto& vc = core::Sys().Cfg();
        vc.anti_aliasing != applied_aa_ || vc.upscaler != applied_upscaler_ || vc.upscale_quality != applied_quality_) {
        applied_upscaler_ = vc.upscaler, applied_quality_ = vc.upscale_quality;
        ApplyAntiAliasing(vc.anti_aliasing); // (the internal scale follows: SSAA or the upscaler's)
    }
    Surface* s = FindSurfaceByCpu(p.cpu_addr);
    last_present_cpu_ = p.cpu_addr;
    {
        std::lock_guard lk(shot_mutex_);
        if (!shot_path_.empty() && s) {
            DumpSurface(s, shot_path_);
            LOG_INFO("Renderer", "Saved frame to {}", shot_path_.string());
            shot_path_.clear();
        }
    }
    if (FrameCapture* c = capture_.load(); c && c->Present(*this, s, p.cpu_addr)) {
        // GPU time per pass over the next normal frames (no capture work in them), next to the capture
        passes_report_dir_ = c->Dir() / "frame";
        gpu_passes_.StartReport(30);
        std::memset(g_wait_count, 0, sizeof(g_wait_count));
        std::memset(g_wait_ns, 0, sizeof(g_wait_ns));
        std::memset(g_cpu_ns, 0, sizeof(g_cpu_ns));
        g_cpu_on = true;
        g_cpu_t0 = ProfNow();
        g_cpu_frame0 = frame_counter_;
        capture_ = nullptr; // written: the bug capture thread frees it
    }
    LogUploads();
    LogMemoryBreakdown();
    LogVramBreakdown();
    EvictIdle();
    // MUA3_FRAME_PCT=1 (debug): presents' interval percentiles every 5 s (the eviction / ring A/B: p99, not just the worst)
    {
        static const bool on = std::getenv("MUA3_FRAME_PCT") != nullptr;
        if (on) {
            static std::vector<float> ms;
            static auto last = std::chrono::steady_clock::now(), t0 = last;
            const auto now = std::chrono::steady_clock::now();
            ms.push_back(std::chrono::duration<float, std::milli>(now - last).count());
            last = now;
            if (now - t0 >= std::chrono::seconds(5) && ms.size() >= 20) {
                std::sort(ms.begin(), ms.end());
                auto at = [&](double q) { return ms[std::min(ms.size() - 1, size_t(q * ms.size()))]; };
                LOG_INFO("FramePct", "presents {}: p50 {:.2f} ms, p99 {:.2f} ms, p99.9 {:.2f} ms, max {:.1f} ms", ms.size(), at(0.5),
                         at(0.99), at(0.999), ms.back());
                ms.clear();
                t0 = now;
            }
        }
    }
    presented_cpu_.insert(p.cpu_addr);
    {
        std::vector<PixelReq> reqs;
        {
            std::lock_guard l(pixel_mutex_);
            reqs.swap(pixel_reqs_);
        }
        for (const PixelReq& r : reqs) {
            Surface* sf = FindSurfaceByGpu(r.va);
            if (!sf || r.x >= sf->width || r.y >= sf->height) {
                LOG_INFO("Renderer", "PIXEL {:#x} ({},{}): no such surface/texel", r.va, r.x, r.y);
                continue;
            }
            D3D11_TEXTURE2D_DESC td;
            sf->tex->GetDesc(&td);
            td.Width = td.Height = 1;
            td.Usage = D3D11_USAGE_STAGING;
            td.BindFlags = 0;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> st;
            if (FAILED(dev_->CreateTexture2D(&td, nullptr, &st)))
                continue;
            if (sf->depth) // depth-stencil copies must be whole-resource; read the full copy instead
                continue;
            const D3D11_BOX box{r.x * sf->scale3 / 3, r.y * sf->scale3 / 3, 0, r.x * sf->scale3 / 3 + 1, r.y * sf->scale3 / 3 + 1, 1};
            ctx_->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, sf->tex.Get(), 0, &box);
            D3D11_MAPPED_SUBRESOURCE mp;
            if (SUCCEEDED(ctx_->Map(st.Get(), 0, D3D11_MAP_READ, 0, &mp))) {
                u32 words[4]{};
                std::memcpy(words, mp.pData, 16);
                ctx_->Unmap(st.Get(), 0);
                LOG_INFO("Renderer", "PIXEL {:#x} fmt {:#x} ({},{}): {:08x} {:08x} {:08x} {:08x}", r.va, sf->format, r.x, r.y,
                         words[0], words[1], words[2], words[3]);
            }
        }
    }
    if (dump_surfaces_.exchange(false)) {
        int n = 0;
        const std::string dir = fmt::format("screenshots/rt/{}", frame_counter_);
        std::error_code ec;
        fs::create_directories(dir, ec);
        LOG_INFO("Renderer", "dumping {} surfaces to {}", surfaces_.size(), dir);
        for (auto& [k, sf] : surfaces_)
            if (!sf->depth)
                DumpSurface(sf.get(), fmt::format("{}/surf_{:02}_{:x}_{}x{}_{:x}{}.bmp", dir, n++, sf->gpu_va,
                                                  sf->width, sf->height, sf->format, sf.get() == s ? "_present" : ""));
    }
    if (frame_counter_ % 150 == 1) {
        LOG_INFO("Renderer", "Present cpu {:#x} {}x{}: surface {} | draws ok {} skipped {} [shader {} topo {} empty {} range {} layout {} gs-no-output {}] clears {} surfaces {} shaders {} (failed {})",
                 p.cpu_addr, p.width, p.height, s ? fmt::format("{:#x}", s->gpu_va) : "none", draws_ok, draws_skipped,
                 skip_reason_[0], skip_reason_[1], skip_reason_[2], skip_reason_[3], skip_reason_[4], skip_reason_[5],
                 clears, surfaces_.size(), shaders_->Count(), shaders_->failures.load());
        // (#16) D3D11 crawls near 4,096 live state objects of one kind: how many each cache holds, once a count first
        // passes 512, 1024, 2048 or 3072 (at most one line a minute; quiet in normal play)
        if (g_dc) {
            static size_t logged_level = 0;
            static auto last_line = std::chrono::steady_clock::time_point{};
            const size_t counts[5] = {textures_->SamplerCount(), g_dc->layouts.size(), g_dc->blend.size(),
                                      g_dc->depth.size(), g_dc->raster.size()};
            const size_t top = *std::max_element(std::begin(counts), std::end(counts));
            size_t level = 0;
            for (size_t l : {512u, 1024u, 2048u, 3072u})
                if (top >= l)
                    level = l;
            const auto now = std::chrono::steady_clock::now();
            if (level > logged_level &&
                (last_line == std::chrono::steady_clock::time_point{} || now - last_line >= std::chrono::minutes(1))) {
                LOG_INFO("Renderer", "state objects past {}: samplers {}, input layouts {}, blend {}, depth {}, rasterizer {}",
                         level, counts[0], counts[1], counts[2], counts[3], counts[4]);
                logged_level = level;
                last_line = now;
            }
        }
        // video memory in use by this process (the VRAM budget work)
        if (frame_counter_ % 300 == 1) {
            Microsoft::WRL::ComPtr<IDXGIDevice> dd;
            Microsoft::WRL::ComPtr<IDXGIAdapter> ad;
            Microsoft::WRL::ComPtr<IDXGIAdapter3> ad3;
            DXGI_QUERY_VIDEO_MEMORY_INFO vm{};
            if (SUCCEEDED(dev_->QueryInterface(IID_PPV_ARGS(&dd))) && SUCCEEDED(dd->GetAdapter(&ad)) && SUCCEEDED(ad.As(&ad3)) &&
                SUCCEEDED(ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vm))) {
                u64 surf = 0;
                for (auto& [k, sf] : surfaces_)
                    surf += u64(sf->Scaled(sf->width)) * sf->Scaled(sf->height) * 4;
                DXGI_QUERY_VIDEO_MEMORY_INFO sys{};
                ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &sys);
                LOG_INFO("Renderer", "VRAM in use {} MB (budget {} MB), GPU system memory {} MB; render targets ~{} MB in {} surfaces",
                         vm.CurrentUsage >> 20, vm.Budget >> 20, sys.CurrentUsage >> 20, surf >> 20, surfaces_.size());
            }
        }
        if (!s)
            for (auto& [k, sf] : surfaces_)
                LOG_INFO("Renderer", "  surface gpu {:#x} cpu {:#x} {}x{} fmt {:#x}{}", sf->gpu_va, sf->cpu_va, sf->width,
                         sf->height, sf->format, sf->depth ? " depth" : "");
    }
    gpu_passes_.Mark(2, [] { return std::string("present: AA pass / copy into the frame shown"); });
    std::lock_guard lk(frame_mutex_);
    if (s) {
        D3D11_TEXTURE2D_DESC desc;
        s->tex->GetDesc(&desc);
        // A supersampled frame is shown at the render scale (resolved below); an upscaled one is FSR's output.
        const u32 fsr_scale = FsrScale();
        const bool fsr = fsr_scale && s->scale3 == fsr_scale;
        // (HUD at its own resolution: the scene was upscaled before the HUD, the frame is shown as it is)
        const bool hud_split = hud_scale_ && s->scale3 == hud_scale_ && IsHudSurface(s->gpu_va);
        const u32 ssaa = !fsr && !hud_split && s->scale3 > base_scale_ && s->scale3 % base_scale_ == 0 ? s->scale3 / base_scale_ : 1;
        const u32 out_w = s->Scaled(s->width) / ssaa, out_h = s->Scaled(s->height) / ssaa;
        if (!frame_tex_ || frame_w_ != out_w || frame_h_ != out_h || frame_dxgi_ != s->dxgi) {
            frame_tex_.Reset();
            frame_srv_.Reset();
            frame_rtv_.Reset();
            D3D11_TEXTURE2D_DESC td = desc;
            td.Width = out_w;
            td.Height = out_h;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET; // (target of the AA pass)
            dev_->CreateTexture2D(&td, nullptr, &frame_tex_);
            D3D11_RENDER_TARGET_VIEW_DESC rv{};
            rv.Format = s->dxgi;
            rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            dev_->CreateRenderTargetView(frame_tex_.Get(), &rv, &frame_rtv_);
            frame_dxgi_ = s->dxgi;
            D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = s->dxgi == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : s->dxgi;
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sv.Texture2D.MipLevels = 1;
            dev_->CreateShaderResourceView(frame_tex_.Get(), &sv, &frame_srv_);
            sv.Format = s->dxgi == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB   ? DXGI_FORMAT_R8G8B8A8_UNORM
                        : s->dxgi == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM
                                                                     : s->dxgi;
            frame_raw_srv_.Reset();
            dev_->CreateShaderResourceView(frame_tex_.Get(), &sv, &frame_raw_srv_);
            frame_w_ = out_w;
            frame_h_ = out_h;
        }
        // Anti-aliasing (mua3.ini / the in-game Graphics menu, read live): FXAA into the frame shown; off, a copy.
        const bool srgb = s->dxgi == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || s->dxgi == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        if (ssaa > 1) {
            if (post_aa_.Downsample(dev_, ctx_, s->srv.Get(), frame_rtv_.Get(), frame_w_, frame_h_, srgb, ssaa))
                ContextEpoch()++; // (the draw state caches forget what the pass bound)
        } else if (applied_aa_ == 1 && !hud_split &&
                   post_aa_.Fxaa(dev_, ctx_, s->srv.Get(), frame_rtv_.Get(), frame_w_, frame_h_, srgb))
            ContextEpoch()++;
        else
            ctx_->CopyResource(frame_tex_.Get(), s->tex.Get());
        // MUA3_UPSCALE_DEBUG: the scene depth (1) or the camera motion vectors (2) in place of the frame.
        if (UpscaleInputs::DebugMode())
            upscale_in_.Resolve();
        if (UpscaleInputs::DebugMode() && !upscale_in_.Noted() && frame_counter_ % 600 == 1)
            LOG_INFO("Renderer", "upscaler inputs: no scene depth pre-pass seen this frame");
        if (const int dbg = UpscaleInputs::DebugMode(); dbg && upscale_in_.Noted())
            if (Surface* d = FindSurfaceByGpu(upscale_in_.DepthVa()); d && d->depth && d->srv) {
                if (upscale_in_.BuildMotion(dev_, ctx_, d->srv.Get(), d->Scaled(d->width), d->Scaled(d->height),
                                            vel_written_ && vel_w_ == d->Scaled(d->width) ? vel_srv_.Get() : nullptr))
                    upscale_in_.DrawDebug(dev_, ctx_, dbg, s->srv.Get(), d->srv.Get(), frame_rtv_.Get(), frame_w_, frame_h_);
                ContextEpoch()++;
            }
        // FSR 1: EASU to the output size, then RCAS (on the frame as the game finished it, HUD included: the game
        // draws its HUD into the same target as the scene).
        bool upscaled = false;
        if (fsr && output_h_ > frame_h_) {
            const u32 fh = output_h_, fw = u32((u64(frame_w_) * fh + frame_h_ / 2) / frame_h_);
            if (!fsr_tex_[1] || fsr_w_ != fw || fsr_h_ != fh || fsr_dxgi_ != s->dxgi) {
                D3D11_TEXTURE2D_DESC td;
                frame_tex_->GetDesc(&td);
                td.Width = fw;
                td.Height = fh;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
                D3D11_SHADER_RESOURCE_VIEW_DESC raw{};
                frame_raw_srv_->GetDesc(&raw);
                D3D11_RENDER_TARGET_VIEW_DESC rv{};
                rv.Format = raw.Format;
                rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                for (int i = 0; i < 2; i++) {
                    fsr_tex_[i].Reset(), fsr_rtv_[i].Reset(), fsr_srv_[i].Reset();
                    dev_->CreateTexture2D(&td, nullptr, &fsr_tex_[i]);
                    if (fsr_tex_[i]) {
                        dev_->CreateRenderTargetView(fsr_tex_[i].Get(), &rv, &fsr_rtv_[i]);
                        dev_->CreateShaderResourceView(fsr_tex_[i].Get(), &raw, &fsr_srv_[i]);
                    }
                }
                D3D11_SHADER_RESOURCE_VIEW_DESC shown{};
                frame_srv_->GetDesc(&shown);
                fsr_out_srv_.Reset();
                if (fsr_tex_[1])
                    dev_->CreateShaderResourceView(fsr_tex_[1].Get(), &shown, &fsr_out_srv_);
                fsr_w_ = fw, fsr_h_ = fh, fsr_dxgi_ = s->dxgi;
                LOG_INFO("Renderer", "FSR 1: {}x{} -> {}x{}", frame_w_, frame_h_, fw, fh);
            }
            const float stops = float(100 - std::clamp(core::Sys().Cfg().sharpness, 0, 100)) / 50.0f;
            if (fsr_out_srv_ && fsr_.Run(dev_, ctx_, frame_raw_srv_.Get(), frame_w_, frame_h_, fsr_rtv_[0].Get(),
                                         fsr_srv_[0].Get(), fsr_rtv_[1].Get(), fsr_w_, fsr_h_, stops)) {
                ContextEpoch()++;
                upscaled = true;
            }
        }
        upscaled_ = upscaled;
        upscale_in_.EndFrame();
        // Object motion: this frame's per-draw vertex constants are the next frame's previous ones.
        if (vel_draws_ && frame_counter_ % 600 == 1)
            LOG_INFO("Renderer", "object motion: {} draws, {} matched to last frame ({} draws kept); other keys: program {}, "
                     "+range {}, +index buffer {}, +vertex buffer {}; indirect {}",
                     vel_draws_, vel_matched_, vel_cur_cbs_.size(), vel_diag_hits_[0], vel_diag_hits_[1], vel_diag_hits_[2],
                     vel_diag_hits_[3], vel_diag_indirect_);
        for (int a = 0; a < 4; a++) {
            std::swap(vel_diag_prev_[a], vel_diag_cur_[a]);
            vel_diag_cur_[a].clear();
            vel_diag_hits_[a] = 0;
        }
        vel_diag_occ_.clear();
        vel_diag_indirect_ = 0;
        std::swap(vel_prev_cbs_, vel_cur_cbs_);
        vel_cur_cbs_.clear();
        vel_occ_.clear();
        vel_draws_ = vel_matched_ = 0;
        vel_written_ = false;
        // The presented targets and their HUD depth follow the HUD scale: learn them, and when the set or the scale
        // changes drop them (made again at the right scale by the next frame's first use).
        if (s->screen_like && present_vas_.insert(s->gpu_va).second) {
            LOG_INFO("Renderer", "presented target {:#x}", s->gpu_va);
            hud_dirty_ = true;
        }
        if (const u32 hs = HudScale(); hs != hud_scale_) {
            LOG_INFO("Renderer", "HUD resolution: {}", hs ? fmt::format("{:.3g}x of the guest frame (output)", hs / 3.0) : std::string("as the scene"));
            hud_scale_ = hs;
            hud_dirty_ = true;
            comp_ready_ = false;
        }
        if (hud_dirty_) {
            hud_dirty_ = false;
            const u32 want_hud = hud_scale_ ? hud_scale_ : res_scale_;
            const size_t before = surfaces_.size();
            std::erase_if(surfaces_, [&](const auto& kv) {
                return IsHudSurface(kv.first) && kv.second->screen_like && kv.second->scale3 != want_hud;
            });
            if (surfaces_.size() != before) {
                std::fill(std::begin(bound_), std::end(bound_), nullptr);
                ContextEpoch()++;
            }
            temporal_reset_ = true;
        }
        // DLSS (upscaler=2) needs the HUD split (it runs at the composite); without it, or where it is unavailable,
        // FSR 1 upscales instead. Next frame's jitter: Halton (2, 3), 8 x the upscale area ratio phases.
        // FSR 3 (upscaler=3) the same, with its own passes.
        const bool want_dlss = hud_scale_ && core::Sys().Cfg().upscaler == 2;
        const bool want_fsr3 = hud_scale_ && core::Sys().Cfg().upscaler == 3;
        const bool temporal = (want_dlss && dlss_.Available(dev_)) || (want_fsr3 && fsr3_.Available(dev_));
        if (want_dlss)
            core::SetUpscalerAvailable(core::kUpscalerDlss, temporal);
        if (want_dlss && !temporal && !dlss_logged_) {
            dlss_logged_ = true;
            LOG_INFO("Renderer", "DLSS: {}; FSR 1 upscales instead", dlss_.Status());
        }
        if (want_fsr3 && !temporal && !fsr3_logged_) {
            fsr3_logged_ = true;
            LOG_INFO("Renderer", "FSR 3.1: {}; FSR 1 upscales instead", fsr3_.Status());
        }
        if (temporal != temporal_) {
            LOG_INFO("Renderer", "{} {}", want_fsr3 ? "FSR 3.1" : "DLSS", temporal ? "on (jittered scene)" : "off");
            temporal_ = temporal;
            temporal_reset_ = true;
            jitter_index_ = 0;
        }
        jitter_x_ = jitter_y_ = 0;
        if (temporal_) {
            const float ratio = float(hud_scale_) / float(res_scale_);
            const u32 phases = std::max<u32>(8, u32(std::ceil(8.0f * ratio * ratio)));
            const u32 i = jitter_index_++ % phases + 1;
            auto halton = [](u32 n, u32 base) {
                float f = 1, r = 0;
                for (; n; n /= base) {
                    f /= float(base);
                    r += f * float(n % base);
                }
                return r;
            };
            jitter_x_ = halton(i, 2) - 0.5f;
            jitter_y_ = halton(i, 3) - 0.5f;
        }
        SetEvent(static_cast<HANDLE>(new_frame_event_));
    }
    gpu_passes_.EndFrame();
    if (g_cpu_on && present_t0)
        g_cpu_ns[2] += ProfNow() - present_t0;
    if (!passes_report_dir_.empty())
        if (std::string r = gpu_passes_.TakeReport(); !r.empty()) {
            static const char* const kSite[12] = {"compute",  "texture",         "culling-gs index", "culling-gs counter",
                                                  "index",    "vertex",          "constant buffer",  "geometry",
                                                  "compute: overlapping windows", "compute: stale buffer", "compute: grow fallback",
                                                  "compute: sync region"};
            g_cpu_on = false;
            const double frames = double(std::max<u64>(1, frame_counter_ - g_cpu_frame0)), wall = (ProfNow() - g_cpu_t0) / 1e6;
            double waits = 0;
            for (u64 w : g_wait_ns)
                waits += w / 1e6;
            r += fmt::format("\nGPU thread CPU time per frame over those {:.0f} frames (wall {:.2f} ms a frame):\n"
                             "  {:9.3f} ms  Draw\n  {:9.3f} ms  Dispatch (compute setup, uploads, the kernel call)\n"
                             "  {:9.3f} ms  Present\n  {:9.3f} ms  of those: blocking copy-back waits (below)\n"
                             "  {:9.3f} ms  the rest (encoder, clears, copies, waiting for work)\n",
                             frames, wall / frames, g_cpu_ns[0] / 1e6 / frames, g_cpu_ns[1] / 1e6 / frames, g_cpu_ns[2] / 1e6 / frames,
                             waits / frames, (wall - (g_cpu_ns[0] + g_cpu_ns[1] + g_cpu_ns[2]) / 1e6) / frames);
            r += "\nBlocking copy-back waits on the GPU thread over those frames (each drains the GPU):\n";
            for (u32 i = 0; i < 12; i++)
                if (g_wait_count[i])
                    r += fmt::format("  {:6} waits  {:9.3f} ms  {}\n", g_wait_count[i], g_wait_ns[i] / 1e6, kSite[i]);
            common::WriteFile(passes_report_dir_ / "gpu_passes.txt", std::span(reinterpret_cast<const u8*>(r.data()), r.size()));
            LOG_INFO("BugCapture", "GPU time per pass written to {}", (passes_report_dir_ / "gpu_passes.txt").string());
            passes_report_dir_.clear();
        }
    ctx_->Flush();
}

// Debug: writes a colour surface to a .bmp (RGBA8/BGRA8/RGBA16F/R11G11B10 supported).
void D3D11Renderer::DumpSurface(Surface* s, const fs::path& path) {
    D3D11_TEXTURE2D_DESC td;
    s->tex->GetDesc(&td);
    const u32 dump_w = td.Width, dump_h = td.Height; // host size (resolution scaling)
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> st;
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, &st)))
        return;
    ctx_->CopyResource(st.Get(), s->tex.Get());
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx_->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    std::vector<u8> bgr(size_t(dump_w) * dump_h * 3);
    auto f16 = [](u16 h) {
        const u32 e = (h >> 10) & 0x1F, mnt = h & 0x3FF;
        float v = e == 0 ? mnt / 1024.0f / 16384.0f : std::ldexp(1.0f + mnt / 1024.0f, int(e) - 15);
        return (h & 0x8000) ? -v : v;
    };
    for (u32 y = 0; y < dump_h; y++) {
        const u8* row = static_cast<const u8*>(m.pData) + size_t(y) * m.RowPitch;
        for (u32 x = 0; x < dump_w; x++) {
            float r = 0, g = 0, b = 0;
            switch (s->dxgi) {
            case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                r = row[x * 4] / 255.f, g = row[x * 4 + 1] / 255.f, b = row[x * 4 + 2] / 255.f; break;
            case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_UNORM:
                b = row[x * 4] / 255.f, g = row[x * 4 + 1] / 255.f, r = row[x * 4 + 2] / 255.f; break;
            case DXGI_FORMAT_R16G16B16A16_FLOAT: {
                const u16* p = reinterpret_cast<const u16*>(row) + x * 4;
                r = f16(p[0]), g = f16(p[1]), b = f16(p[2]);
                break;
            }
            case DXGI_FORMAT_R11G11B10_FLOAT: {
                const u32 v = reinterpret_cast<const u32*>(row)[x];
                r = f16(u16((v & 0x7FF) << 4)), g = f16(u16(((v >> 11) & 0x7FF) << 4)),
                b = f16(u16(((v >> 22) & 0x3FF) << 5));
                break;
            }
            default: r = row[x * 4] / 255.f; break;
            }
            u8* o = &bgr[(size_t(dump_h - 1 - y) * dump_w + x) * 3];
            o[0] = u8(std::clamp(b, 0.f, 1.f) * 255), o[1] = u8(std::clamp(g, 0.f, 1.f) * 255),
            o[2] = u8(std::clamp(r, 0.f, 1.f) * 255);
        }
    }
    ctx_->Unmap(st.Get(), 0);
    const u32 row_size = (dump_w * 3 + 3) & ~3u;
    std::vector<u8> file(54 + size_t(row_size) * dump_h);
    auto put32 = [&](size_t o, u32 v) { std::memcpy(&file[o], &v, 4); };
    file[0] = 'B', file[1] = 'M';
    put32(2, u32(file.size())), put32(10, 54), put32(14, 40), put32(18, dump_w), put32(22, dump_h);
    file[26] = 1, file[28] = 24;
    for (u32 y = 0; y < dump_h; y++)
        std::memcpy(&file[54 + size_t(y) * row_size], &bgr[size_t(y) * dump_w * 3], size_t(dump_w) * 3);
    common::WriteFile(path, file);
}

void D3D11Renderer::NoteTexture(ID3D11ShaderResourceView* srv, u64 addr, u32 w, u32 h, u32 fmt, bool rt) {
    if (!srv || frame_counter_ - recent_wanted_ > 120) // only while the overlay's texture viewer is reading them
        return;
    std::lock_guard lk(recent_mutex_);
    for (auto& r : recent_)
        if (r.addr == addr)
            return;
    recent_.insert(recent_.begin(), RecentTexture{srv, addr, w, h, fmt, rt});
    if (recent_.size() > 256)
        recent_.pop_back();
}

// (UI thread) A reference the caller releases: the present replaces these views (under frame_mutex_) when the frame's
// size changes, e.g. as FSR 1 or the HUD split come up (GitHub #12: the overlay drew a released view, the driver's
// worker thread crashed on it).
ID3D11ShaderResourceView* D3D11Renderer::LatestFrame(u32& w, u32& h) {
    std::lock_guard lk(frame_mutex_);
    ID3D11ShaderResourceView* v;
    if (upscaled_ && fsr_out_srv_)
        v = fsr_out_srv_.Get(), w = fsr_w_, h = fsr_h_;
    else
        v = frame_srv_.Get(), w = frame_w_, h = frame_h_;
    if (v)
        v->AddRef();
    return v;
}

// Tracks a program's code for CPU writes, then reads it again into `out`: a write in between is not missed.
size_t D3D11Renderer::WatchCode(u64 gpu_va, size_t size, u8* out, size_t out_size) {
    auto& g = G();
    WatchedCode w;
    w.size = size;
    for (u64 off = 0; off < size;) {
        u64 run = 0;
        const u64 cpu = g.As().TranslateRun(gpu_va + off, run);
        if (!cpu || !run)
            break;
        const u64 n = std::min<u64>(run, size - off);
        w.cpu.push_back({cpu, n});
        g.Mem().TrackWrites(cpu, n, 3);
        off += n;
    }
    w.seen = g.Mem().ClearSerial(3);
    std::memset(out, 0, out_size);
    const size_t got = g.ReadGpuPartial(gpu_va, out, out_size);
    w.hash = Hash64(out, std::min(size, out_size));
    watched_code_[gpu_va] = std::move(w);
    return got;
}

void D3D11Renderer::ForgetCode() {
    shader_by_addr_.clear();
    compute_by_key_.clear();
    gs_emits_.clear();
    watched_code_.clear();
    code_generation_++; // (the encoder's per-program caches: constant buffer 1, compute launch info)
    code_lo_ = ~0ull;
    code_hi_ = 0;
}

void D3D11Renderer::CheckShaderCode() {
    std::lock_guard ctx_lock(ContextMutex());
    auto& g = G();
    static thread_local std::vector<u8> now;
    for (auto& [va, w] : watched_code_) {
        bool written = false;
        for (auto& [cpu, n] : w.cpu)
            written |= g.Mem().ConsumeDirty(cpu, n, 3, w.seen);
        if (!written)
            continue;
        for (auto& [cpu, n] : w.cpu)
            g.Mem().TrackWrites(cpu, n, 3);
        w.seen = g.Mem().ClearSerial(3);
        now.assign(w.size, 0);
        g.ReadGpuPartial(va, now.data(), now.size());
        if (Hash64(now.data(), now.size()) == w.hash)
            continue; // (something else on the page)
        static u32 logged = 0;
        if (logged++ < 50)
            LOG_INFO("Renderer", "the game wrote other shader code at {:#x}: {} programs looked up again", va, watched_code_.size());
        ForgetCode();
        return;
    }
}

void D3D11Renderer::InvalidateRegion(u64 gpu_va, u64 size) {
    std::lock_guard ctx_lock(ContextMutex());
    textures_->Invalidate(gpu_va, size);
    if (gpu_va < code_hi_ && code_lo_ < gpu_va + size)
        ForgetCode();
}

bool D3D11Renderer::Blit2D(const u32* regs) { return false; }

void D3D11Renderer::FlushCommands() {}

void D3D11Renderer::ThrottleFrames() {
    constexpr u32 kRing = kFramesInFlight + 1;
    {
        std::lock_guard lk(ContextMutex());
        auto& q = frame_queries_[frame_query_count_ % kRing];
        if (!q) {
            const D3D11_QUERY_DESC d{D3D11_QUERY_EVENT, 0};
            dev_->CreateQuery(&d, &q);
        }
        if (q)
            ctx_->End(q.Get());
    }
    frame_query_count_++;
    if (frame_query_count_ <= kFramesInFlight)
        return;
    // The query ended kFramesInFlight presents ago must have completed before this frame's successor is recorded.
    const u64 slot = (frame_query_count_ - 1 - kFramesInFlight) % kRing;
    const u64 t0 = ProfNow();
    for (u32 spin = 0;; spin++) {
        BOOL done = FALSE;
        HRESULT hr;
        {
            std::lock_guard lk(ContextMutex()); // never held while sleeping: other threads need the context
            ID3D11Query* old = frame_queries_[slot].Get(); // (re-read: a device reset replaces the queries)
            if (!old)
                break;
            hr = ctx_->GetData(old, &done, sizeof(done), 0);
        }
        if (hr != S_FALSE)
            break; // S_OK = done; a failure (device removed) must not hang the GPU thread
        if (spin < 64)
            std::this_thread::yield();
        else
            std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    throttle_wait_ns_ += ProfNow() - t0;
    if (++throttle_frames_ % 600 == 0) {
        LOG_INFO("Renderer", "frame throttle: {:.2f} ms/frame waiting for the GPU ({} frames in flight max); target "
                 "copies a frame: {:.1f} sampled-while-bound (~{:.0f} MB at 4 bytes a pixel; {:.1f} of depth not written; "
                 "{:.1f} served from the pass's copy; {:.1f} depth samplings read in place), {:.1f} sub-region (~{:.0f} MB); "
                 "barrier bits used {:#x}",
                 double(throttle_wait_ns_) / 1e6 / 600.0, kFramesInFlight, hazard_copies_ / 600.0,
                 hazard_bytes_ / 600.0 / (1 << 20), hazard_depth_ro_ / 600.0, hazard_reused_ / 600.0,
                 hazard_in_place_ / 600.0,
                 sub_copies_ / 600.0, sub_bytes_ / 600.0 / (1 << 20), G().State().barrier_bits_seen);
        throttle_wait_ns_ = 0;
        hazard_copies_ = hazard_bytes_ = sub_copies_ = sub_bytes_ = hazard_reused_ = hazard_depth_ro_ = hazard_in_place_ = 0;
    }
}

void D3D11Renderer::BindRenderTargets(Surface**, u32, Surface*) {}

} // namespace gpu
