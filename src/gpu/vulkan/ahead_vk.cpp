// Vulkan renderer: programs prepared ahead of use (see renderer_vk.h, "programs prepared ahead of use").
//
// shader_cache/vulkan_ahead.bin lists what earlier runs needed: each program as the game handed it over (its code,
// the launch shape and jump tables it was translated with), each variant of it, and each graphics pipeline. The file
// only grows by what a run needs for the first time. It never leaves this machine: the code in it is the game's.

#include <algorithm>
#include <cstring>
#include <fstream>

#ifdef _WIN32
extern "C" __declspec(dllimport) void* __stdcall GetCurrentThread();
extern "C" __declspec(dllimport) int __stdcall SetThreadPriority(void* thread, int priority);
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "gpu/vulkan/renderer_vk.h"

namespace gpu {

using namespace vk;

namespace {
constexpr u32 kAheadMagic = 0x4448414Du; // "MAHD"
constexpr u32 kAheadVersion = 1;
enum : u32 { kRecBase = 1, kRecVariant = 2, kRecPipeline = 3 };
constexpr u64 kIdBase = 0x1B873593A5A5A5A5ull, kIdVariant = 0x2545F4914F6CDD1Dull, kIdPipeline = 0x3C6EF372FE94F82Bull;
struct RecHead {
    u32 type, size;
    u64 sum;
};
struct BaseHead {
    u64 hash;
    u32 stage, has_opt, block[3], shared_bytes, code_size, cb1_size;
};
struct PipeHead {
    u64 vs, ps;
    u32 topology, restart, color_count, depth_format, vb_count, va_count;
};

template <typename T>
void Put(std::vector<u8>& out, const T& v) {
    const u8* p = reinterpret_cast<const u8*>(&v);
    out.insert(out.end(), p, p + sizeof(T));
}
void PutBytes(std::vector<u8>& out, const void* data, size_t size) {
    const u8* p = static_cast<const u8*>(data);
    out.insert(out.end(), p, p + size);
}
} // namespace

void VulkanRenderer::AheadStart() {
    ahead_on_ = std::getenv("MUA3_VK_NO_AHEAD") == nullptr;
    if (!ahead_on_)
        return;
    ahead_path_ = fs::path("shader_cache") / "vulkan_ahead.bin";
    const std::vector<u8> data = common::ReadFile(ahead_path_);
    size_t at = 8;
    u32 head[2]{};
    if (data.size() >= 8)
        std::memcpy(head, data.data(), 8);
    const bool usable = head[0] == kAheadMagic && head[1] == kAheadVersion;
    std::unordered_map<u64, u32> base_index;
    while (usable && at + sizeof(RecHead) <= data.size()) {
        RecHead rh;
        std::memcpy(&rh, data.data() + at, sizeof(rh));
        const u8* p = data.data() + at + sizeof(rh);
        if (rh.size > (1u << 20) || at + sizeof(rh) + rh.size > data.size() || ContentKey(p, rh.size) != rh.sum)
            break; // (a run that ended in the middle of a record: what follows is cut off below)
        bool good = false;
        if (rh.type == kRecBase && rh.size >= sizeof(BaseHead)) {
            BaseHead bh;
            std::memcpy(&bh, p, sizeof(bh));
            if (bh.stage <= u32(shader::Stage::Compute) && bh.code_size >= 0x50 && u64(sizeof(bh)) + bh.code_size + bh.cb1_size == rh.size) {
                good = true;
                if (ahead_known_.insert(bh.hash ^ kIdBase).second) {
                    AheadBase b;
                    b.hash = bh.hash;
                    b.stage = shader::Stage(bh.stage);
                    b.has_opt = bh.has_opt != 0;
                    std::memcpy(b.block, bh.block, sizeof(b.block));
                    b.shared_bytes = bh.shared_bytes;
                    b.code.assign(p + sizeof(bh), p + sizeof(bh) + bh.code_size);
                    b.cb1.assign(p + sizeof(bh) + bh.code_size, p + rh.size);
                    base_index[b.hash] = u32(ahead_bases_.size());
                    ahead_bases_.push_back(std::move(b));
                }
            }
        } else if (rh.type == kRecVariant && rh.size == sizeof(AheadVariant)) {
            AheadVariant v;
            std::memcpy(&v, p, sizeof(v));
            good = true;
            v.prepared = 0;
            if (auto it = base_index.find(v.base); it != base_index.end() && ahead_known_.insert(ContentKey(&v, sizeof(v)) ^ kIdVariant).second) {
                ahead_bases_[it->second].variants.push_back(u32(ahead_variants_.size()));
                ahead_variants_.push_back(v);
            }
        } else if (rh.type == kRecPipeline && rh.size >= sizeof(PipeHead) + sizeof(PipelineKey)) {
            PipeHead ph;
            std::memcpy(&ph, p, sizeof(ph));
            const u64 lists = u64(ph.vb_count) * sizeof(VkVertexInputBindingDescription) + u64(ph.va_count) * sizeof(VkVertexInputAttributeDescription);
            if (ph.vb_count <= 64 && ph.va_count <= 64 && ph.color_count <= 8 && sizeof(ph) + sizeof(PipelineKey) + lists == rh.size) {
                good = true;
                AheadPipeline r;
                r.vs = ph.vs, r.ps = ph.ps;
                r.topology = ph.topology, r.restart = ph.restart, r.color_count = ph.color_count, r.depth_format = ph.depth_format;
                const u8* q = p + sizeof(ph);
                std::memcpy(&r.key, q, sizeof(PipelineKey));
                q += sizeof(PipelineKey);
                r.vb.resize(ph.vb_count);
                r.va.resize(ph.va_count);
                if (ph.vb_count)
                    std::memcpy(r.vb.data(), q, ph.vb_count * sizeof(VkVertexInputBindingDescription));
                q += ph.vb_count * sizeof(VkVertexInputBindingDescription);
                if (ph.va_count)
                    std::memcpy(r.va.data(), q, ph.va_count * sizeof(VkVertexInputAttributeDescription));
                if (ahead_known_.insert(ContentKey(&r.key, sizeof(r.key)) ^ kIdPipeline).second)
                    ahead_pipelines_.push_back(std::move(r));
            }
        }
        if (!good)
            break;
        at += sizeof(rh) + rh.size;
    }
    std::error_code ec;
    if (!usable) { // none yet, or another version's: started again
        fs::create_directories(ahead_path_.parent_path(), ec);
        const u32 fresh[2] = {kAheadMagic, kAheadVersion};
        common::WriteFile(ahead_path_, {reinterpret_cast<const u8*>(fresh), sizeof(fresh)});
    } else if (at < data.size()) {
        fs::resize_file(ahead_path_, at, ec);
    }
    LOG_INFO("Vulkan", "prepared ahead of use: {} programs, {} variants and {} pipelines listed by earlier runs ({} KB)", ahead_bases_.size(),
             ahead_variants_.size(), ahead_pipelines_.size(), data.size() >> 10);
    if (ahead_bases_.empty())
        return;
    ahead_idle_ = false;
    ahead_t0_ = std::chrono::steady_clock::now();
    ahead_left_ = u32(ahead_bases_.size());
    const u32 n = display_.UnifiedMemory() ? 1 : 2; // (a phone: one, so the game's start keeps its cores)
    for (u32 i = 0; i < n; i++)
        ahead_threads_.emplace_back([this] { AheadThread(); });
}

void VulkanRenderer::AheadStop() {
    ahead_quit_ = true;
    for (auto& t : ahead_threads_)
        t.join();
    ahead_threads_.clear();
}

// Translates each listed program and generates its variants' modules, on a thread of its own.
void VulkanRenderer::AheadThread() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), -2 /* lowest */);
#else
    setpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)), 19);
#endif
    const bool float64 = display_.Features().shaderFloat64;
    for (;;) {
        const u32 i = ahead_next_.fetch_add(1);
        if (i >= ahead_bases_.size() || ahead_quit_)
            return;
        AheadBase& b = ahead_bases_[i];
        bool built;
        {
            std::lock_guard lk(ahead_mutex_);
            built = ahead_built_.count(b.hash) != 0;
        }
        if (built && b.variants.empty()) { // (already needed and made; nothing more to prepare for it)
            ahead_left_--;
            continue;
        }
        shader::TranslateOptions o;
        if (b.has_opt) {
            o.block[0] = b.block[0], o.block[1] = b.block[1], o.block[2] = b.block[2];
            o.shared_bytes = b.shared_bytes;
            o.cbuf1 = b.cb1.empty() ? nullptr : b.cb1.data();
            o.cbuf1_size = u32(b.cb1.size());
        }
        shader::TranslateResult info = TranslateProgram(b.stage, b.code.data(), b.code.size(), o);
        if (info.ok) {
            const std::string& hlsl = info.hlsl;
            const u32 split = hlsl.size() >= (512u << 10) ? split_lines_ : 0;
            const dxbc::Stage ds = b.stage == shader::Stage::Vertex ? dxbc::Stage::Vertex
                                   : b.stage == shader::Stage::Compute ? dxbc::Stage::Compute : dxbc::Stage::Pixel;
            auto generate = [&](const std::string& text) {
                const u64 key = SpirvKey(text, u32(ds), float64);
                {
                    std::lock_guard lk(ahead_mutex_);
                    if (spirv_stored_.count(key) || ahead_modules_.count(key))
                        return true;
                }
                AheadModule m;
                std::string err;
                const auto t0 = std::chrono::steady_clock::now();
                if (!dxbc::CompileHlslToSpirv(text, ds, m.words, err, &m.bindings, nullptr, float64))
                    return false; // (the renderer's thread reports it when the program is really needed)
                if (spirv_store_ && std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(20)) {
                    SaveSpirv(key, text.size(), m.words, m.bindings); // (read back from there; not held in memory)
                    if (SpirvStored(key))
                        return true;
                }
                std::lock_guard lk(ahead_mutex_);
                ahead_modules_[key] = std::move(m);
                return true;
            };
            if (b.stage != shader::Stage::Compute)
                generate(hlsl); // (a vertex or pixel program is always built as it is too)
            for (u32 vi : b.variants) {
                if (ahead_quit_)
                    return;
                AheadVariant& v = ahead_variants_[vi];
                if (!v.attr_kinds && !v.tex_uint && !v.tex_sint && !v.gmem_windows && !v.fixed_swizzle && !v.no_alpha_test) {
                    v.prepared = generate(hlsl) ? 1 : 0; // (a kernel run as it is)
                    continue;
                }
                const u32* orders = v.fixed_swizzle ? v.swizzles : nullptr;
                const u64 vh = VariantHash(b.hash, v.attr_kinds, v.tex_uint, v.tex_sint, v.gmem_windows, v.fixed_swizzle, orders, v.no_alpha_test != 0, split);
                std::string text = hlsl;
                VariantText(text, b.stage, info.attrib_in_mask, vh, v.attr_kinds, v.tex_uint, v.tex_sint, v.gmem_windows, v.fixed_swizzle, orders,
                            v.no_alpha_test != 0, split, true);
                v.prepared = generate(text) ? 1 : 0;
            }
            std::lock_guard lk(ahead_mutex_);
            if (!ahead_built_.count(b.hash))
                ahead_infos_[b.hash] = std::move(info);
            ahead_ready_.push_back(i);
        }
        ahead_left_--;
    }
}

// Once a frame, on the renderer's thread: makes what the threads have prepared (modules; the kernels' pipelines go to
// the build workers), about a millisecond's worth, then starts the listed graphics pipelines a few at a time.
void VulkanRenderer::AheadStep() {
    if (ahead_idle_)
        return;
    const auto t0 = std::chrono::steady_clock::now();
    auto over = [&] { return std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(1); };
    ahead_now_ = true;
    for (;;) {
        if (ahead_base_ == ~0u) {
            std::lock_guard lk(ahead_mutex_);
            if (ahead_ready_.empty())
                break;
            ahead_base_ = ahead_ready_.front();
            ahead_ready_.pop_front();
            ahead_variant_ = 0;
        }
        const AheadBase& b = ahead_bases_[ahead_base_];
        shader::TranslateOptions o;
        if (b.has_opt) {
            o.block[0] = b.block[0], o.block[1] = b.block[1], o.block[2] = b.block[2];
            o.shared_bytes = b.shared_bytes;
            o.cbuf1 = b.cb1.empty() ? nullptr : b.cb1.data();
            o.cbuf1_size = u32(b.cb1.size());
        }
        Shader* s = BuildShader(b.stage, b.code.data(), b.code.size(), b.has_opt ? &o : nullptr);
        if (!ahead_variant_)
            ahead_made_shaders_++;
        bool whole = true;
        while (ahead_variant_ < b.variants.size()) {
            if (over()) {
                whole = false;
                break;
            }
            const AheadVariant& v = ahead_variants_[b.variants[ahead_variant_++]];
            if (!v.prepared || !s || !s->ok)
                continue;
            GetVariant(s, v.attr_kinds, v.tex_uint, v.tex_sint, v.gmem_windows, v.fixed_swizzle, v.fixed_swizzle ? v.swizzles : nullptr,
                       v.no_alpha_test != 0);
            ahead_made_shaders_++;
        }
        if (!whole)
            break;
        ahead_base_ = ~0u;
        if (over())
            break;
    }
    bool shaders_done = false;
    if (ahead_base_ == ~0u && ahead_left_.load() == 0) {
        std::lock_guard lk(ahead_mutex_);
        shaders_done = ahead_ready_.empty();
    }
    if (shaders_done) {
        while (ahead_pipeline_ < ahead_pipelines_.size() && !over()) {
            {
                std::lock_guard lk(build_mutex_); // (what a draw is waiting for stays near the front of the queue)
                if (build_jobs_.size() >= 4)
                    break;
            }
            const AheadPipeline& r = ahead_pipelines_[ahead_pipeline_++];
            const auto vs = shaders_.find(r.vs);
            if (vs == shaders_.end() || !vs->second->ok || !vs->second->module)
                continue;
            Shader* ps = nullptr;
            if (r.ps) {
                const auto it = shaders_.find(r.ps);
                if (it == shaders_.end() || !it->second->ok || !it->second->module)
                    continue;
                ps = it->second.get();
            }
            const auto [it, fresh] = pipelines_.try_emplace(ContentKey(&r.key, sizeof(r.key)));
            if (!fresh)
                continue;
            StartPipeline(it->second, vs->second.get(), ps, r.key, r.vb, r.va, VkPrimitiveTopology(r.topology), r.restart != 0, r.color_count,
                          VkFormat(r.depth_format));
            ahead_made_pipelines_++;
        }
        if (ahead_pipeline_ >= ahead_pipelines_.size()) {
            ahead_idle_ = true;
            LOG_INFO("Vulkan", "prepared ahead of use: {} programs and variants made, {} pipelines started, {:.1f} s after the start", ahead_made_shaders_,
                     ahead_made_pipelines_, std::chrono::duration<double>(std::chrono::steady_clock::now() - ahead_t0_).count());
        }
    }
    ahead_now_ = false;
}

bool VulkanRenderer::AheadTakeBase(u64 hash, shader::TranslateResult& info) {
    if (!ahead_on_)
        return false;
    std::lock_guard lk(ahead_mutex_);
    ahead_built_.insert(hash);
    const auto it = ahead_infos_.find(hash);
    if (it == ahead_infos_.end())
        return false;
    info = std::move(it->second);
    ahead_infos_.erase(it);
    return true;
}

bool VulkanRenderer::AheadTakeSpirv(u64 key, std::vector<u32>& words, std::vector<dxbc::SpirvBinding>& bindings) {
    if (!ahead_on_)
        return false;
    std::lock_guard lk(ahead_mutex_);
    const auto it = ahead_modules_.find(key);
    if (it == ahead_modules_.end())
        return false;
    words = std::move(it->second.words);
    bindings = std::move(it->second.bindings);
    ahead_modules_.erase(it);
    return true;
}

// ---- what this run needs for the first time goes into the file
void VulkanRenderer::AheadWrite(u32 type, const std::vector<u8>& payload) {
    RecHead rh{type, u32(payload.size()), ContentKey(payload.data(), payload.size())};
    std::ofstream out(ahead_path_, std::ios::binary | std::ios::app);
    out.write(reinterpret_cast<const char*>(&rh), sizeof(rh));
    out.write(reinterpret_cast<const char*>(payload.data()), std::streamsize(payload.size()));
}

void VulkanRenderer::AheadNoteBase(shader::Stage stage, const u8* code, size_t size, const shader::TranslateOptions* opt, u64 hash) {
    if (!ahead_on_ || size < 0x50 || size > (512u << 10) || !ahead_known_.insert(hash ^ kIdBase).second)
        return;
    BaseHead bh{};
    bh.hash = hash;
    bh.stage = u32(stage);
    bh.has_opt = opt ? 1 : 0;
    bh.block[0] = bh.block[1] = bh.block[2] = 1;
    u32 cb1 = 0;
    if (opt) {
        bh.block[0] = opt->block[0], bh.block[1] = opt->block[1], bh.block[2] = opt->block[2];
        bh.shared_bytes = opt->shared_bytes;
        cb1 = opt->cbuf1 ? std::min<u32>(opt->cbuf1_size, 256u << 10) : 0;
    }
    bh.code_size = u32(size);
    bh.cb1_size = cb1;
    std::vector<u8> payload;
    payload.reserve(sizeof(bh) + size + cb1);
    Put(payload, bh);
    PutBytes(payload, code, size);
    if (cb1)
        PutBytes(payload, opt->cbuf1, cb1);
    AheadWrite(kRecBase, payload);
}

void VulkanRenderer::AheadNoteVariant(u64 base, u64 attr_kinds, u32 tex_uint, u32 tex_sint, u32 gmem_windows, u32 fixed_swizzle, const u32* swizzles,
                                      bool no_alpha_test) {
    if (!ahead_on_)
        return;
    AheadVariant v{};
    v.base = base, v.attr_kinds = attr_kinds;
    v.tex_uint = tex_uint, v.tex_sint = tex_sint, v.gmem_windows = gmem_windows, v.fixed_swizzle = swizzles ? fixed_swizzle : 0;
    v.no_alpha_test = no_alpha_test ? 1 : 0;
    for (u32 t = 0; t < 32; t++)
        if ((v.fixed_swizzle >> t) & 1)
            v.swizzles[t] = swizzles[t];
    if (!ahead_known_.insert(ContentKey(&v, sizeof(v)) ^ kIdVariant).second)
        return;
    std::vector<u8> payload;
    Put(payload, v);
    AheadWrite(kRecVariant, payload);
}

void VulkanRenderer::AheadNotePipeline(u64 h, Shader* vs, Shader* ps, const PipelineKey& key, const std::vector<VkVertexInputBindingDescription>& vb,
                                       const std::vector<VkVertexInputAttributeDescription>& va, VkPrimitiveTopology topology, bool restart,
                                       u32 color_count, VkFormat depth_format) {
    if (!ahead_on_ || vb.size() > 64 || va.size() > 64 || !ahead_known_.insert(h ^ kIdPipeline).second)
        return;
    PipeHead ph{};
    ph.vs = vs->hash, ph.ps = ps ? ps->hash : 0;
    ph.topology = u32(topology), ph.restart = restart ? 1 : 0, ph.color_count = color_count, ph.depth_format = u32(depth_format);
    ph.vb_count = u32(vb.size()), ph.va_count = u32(va.size());
    std::vector<u8> payload;
    Put(payload, ph);
    Put(payload, key);
    PutBytes(payload, vb.data(), vb.size() * sizeof(VkVertexInputBindingDescription));
    PutBytes(payload, va.data(), va.size() * sizeof(VkVertexInputAttributeDescription));
    AheadWrite(kRecPipeline, payload);
}

} // namespace gpu
