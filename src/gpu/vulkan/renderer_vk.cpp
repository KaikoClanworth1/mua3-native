#include "gpu/vulkan/renderer_vk.h"

#include <string_view>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iterator>
#include <thread>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

#ifdef _WIN32
// (not <windows.h>: its macros collide with names here)
extern "C" __declspec(dllimport) void* __stdcall GetCurrentThread();
extern "C" __declspec(dllimport) int __stdcall SetThreadPriority(void* thread, int priority);
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "core/hle/hud.h"
#include "core/memory.h"
#include "gpu/shader/harvest.h"
#include "gpu/shader/maxwell_isa.h"


namespace gpu {

using namespace vk;

namespace {

constexpr u32 kDefaultAttribBinding = 16; // attributes without a stream read {0, 0, 0, 1} from here

// The draw may write its depth target: depth writes, or stencil writes (a stencil test with a write mask).
// The key of a block of bytes within one run (constants, state blocks): four lanes at once, some four times the
// speed of Hash64, whose values name shaders on disk and stay as they are.
u64 ContentHash(const void* data, size_t size) {
    const u8* p = static_cast<const u8*>(data);
    u64 h[4] = {0x9E3779B97F4A7C15ull ^ size, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull};
    size_t i = 0;
    for (; i + 32 <= size; i += 32) {
        u64 w[4];
        std::memcpy(w, p + i, 32);
        for (int k = 0; k < 4; k++) {
            h[k] = (h[k] ^ w[k]) * 0x9FB21C651E98DF25ull;
            h[k] ^= h[k] >> 32;
        }
    }
    for (; i + 8 <= size; i += 8) {
        u64 w;
        std::memcpy(&w, p + i, 8);
        h[0] = (h[0] ^ w) * 0x9FB21C651E98DF25ull;
        h[0] ^= h[0] >> 29;
    }
    u64 tail = 0;
    if (i < size)
        std::memcpy(&tail, p + i, size - i);
    u64 r = (h[0] ^ tail) * 0x9FB21C651E98DF25ull;
    r = (r ^ (r >> 31) ^ h[1]) * 0xBF58476D1CE4E5B9ull;
    r = (r ^ (r >> 29) ^ h[2]) * 0x94D049BB133111EBull;
    r = (r ^ (r >> 31) ^ h[3]) * 0x9E3779B97F4A7C15ull;
    return r ^ (r >> 32);
}

// A key for bytes that live one frame (a frame's constants: megabytes of them are hashed per frame). Sixteen bytes
// per multiplication, folded from its 128-bit product; twice ContentHash's speed. Not for anything kept on disk.
inline u64 Fold128(u64 a, u64 b) {
#if defined(_MSC_VER) && !defined(__clang__)
    u64 hi;
    const u64 lo = _umul128(a, b, &hi);
    return lo ^ hi;
#else
    const unsigned __int128 r = static_cast<unsigned __int128>(a) * b;
    return u64(r) ^ u64(r >> 64);
#endif
}
u64 FrameHash(const void* data, size_t size) {
    static constexpr u64 kS[4] = {0xA0761D6478BD642Full, 0xE7037ED1A0B428DBull, 0x8EBC6AF09C88C6E3ull, 0x589965CC75374CC3ull};
    const u8* p = static_cast<const u8*>(data);
    u64 h[4] = {kS[0] ^ size, kS[1], kS[2], kS[3]};
    size_t i = 0;
    for (; i + 64 <= size; i += 64) {
        u64 w[8];
        std::memcpy(w, p + i, 64);
        for (int k = 0; k < 4; k++)
            h[k] = Fold128(w[2 * k] ^ h[k], w[2 * k + 1] ^ kS[k]);
    }
    for (; i + 16 <= size; i += 16) {
        u64 w[2];
        std::memcpy(w, p + i, 16);
        h[0] = Fold128(w[0] ^ h[0], w[1] ^ kS[1]);
    }
    u64 tail[2] = {0, 0};
    if (i < size)
        std::memcpy(tail, p + i, size - i);
    u64 r = Fold128(tail[0] ^ h[0], tail[1] ^ kS[2]);
    r = Fold128(r ^ h[1], h[2] ^ kS[3]);
    return Fold128(r ^ h[3], kS[0] ^ size);
}

bool WritesDepthStencil(const DrawState& m) { return (m.depth_test && m.depth_write) || (m.stencil_test && m.stencil_write_mask); }

} // namespace

// ================================================================ device helpers
VulkanRenderer::VulkanRenderer(VkDisplay& display) : display_(display), dev_(display.Device()) {
    vkGetPhysicalDeviceMemoryProperties(display_.Gpu(), &mem_props_);
    limits_ = display_.Properties().limits;
    // Per-frame memory for constants, vertex data and uploads (host-visible, twice: two frames). Smaller where the GPU
    // shares the system's memory (phones).
    const bool small = display_.UnifiedMemory();
    const u64 kUniformRing = (small ? 24ull : 48ull) << 20, kVertexRing = (small ? 96ull : 128ull) << 20, kStagingRing = 64ull << 20;
    for (Frame& f : frames_) {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.queueFamilyIndex = display_.QueueFamily();
        vkCreateCommandPool(dev_, &pci, nullptr, &f.pool);
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vkCreateFence(dev_, &fci, nullptr, &f.fence);
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(dev_, &sci, nullptr, &f.acquired);
        f.uniform = MakeBuffer(kUniformRing, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        f.vertex = MakeBuffer(kVertexRing, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, true);
        f.staging = MakeBuffer(kStagingRing, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
    }
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(dev_, &fci, nullptr, &flush_fence_);
    // What unbound resources read: zeros (as Direct3D), and {0, 0, 0, 1} for attributes without a stream.
    zero_buffer_ = MakeBuffer(65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                         VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT, true);
    std::memset(zero_buffer_.map, 0, 65536);
    scratch_buffer_ = MakeBuffer(65536, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
    default_attrib_ = MakeBuffer(64, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, true);
    const float one[4] = {0, 0, 0, 1};
    std::memcpy(default_attrib_.map, one, 16);
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.maxLod = VK_LOD_CLAMP_NONE;
    vkCreateSampler(dev_, &si, nullptr, &dummy_sampler_);
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    vkCreateDescriptorSetLayout(dev_, &li, nullptr, &empty_layout_);
    LoadPipelineCache();
    StartBuilders();
    AheadStart();
    LOG_INFO("Vulkan", "renderer ready: rings {} / {} / {} MB a frame, two frames", kUniformRing >> 20, kVertexRing >> 20, kStagingRing >> 20);
}

VulkanRenderer::~VulkanRenderer() {
    {
        std::lock_guard lk(build_mutex_);
        build_quit_ = true;
    }
    build_cv_.notify_all();
    for (auto& t : builders_)
        t.join();
    AheadStop();
    if (dev_)
        vkDeviceWaitIdle(dev_); // (the process ends with the renderer: the driver frees the rest)
}

void VulkanRenderer::SetRenderScale(u32 thirds) {
    if (res_scale_fixed_)
        return;
    thirds = std::clamp<u32>(thirds, 1, 12);
    if (thirds != res_scale3_)
        LOG_INFO("Vulkan", "render scale: {:.2f}x of the game's own size (screen-shaped targets made from now on)", thirds / 3.0);
    res_scale3_ = thirds;
}

// ---- pipelines built off the GPU thread
static constexpr u64 kHeavyBuild = 128 << 10; // bytes of SPIR-V from which a compute kernel counts as a long build
void VulkanRenderer::StartBuilders() {
    build_sync_ = std::getenv("MUA3_VK_SYNC_BUILD") != nullptr;
    draw_prof_ = std::getenv("MUA3_VK_DRAW_PROF") != nullptr;
    texture_gpu_copy_ = std::getenv("MUA3_VK_NO_TEXTURE_GPU_COPY") == nullptr;
    if (const char* e = std::getenv("MUA3_VK_SLOW_LOG"))
        slow_ms_ = u32(std::max(1, std::atoi(e)));
    strip_alpha_test_ = std::getenv("MUA3_VK_KEEP_ALPHA_TEST") == nullptr; // (debug: the old shaders, to compare)
    {
        u32 qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(display_.Gpu(), &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(display_.Gpu(), &qn, qs.data());
        const u32 bits = display_.QueueFamily() < qn ? qs[display_.QueueFamily()].timestampValidBits : 0;
        gpu_time_mask_ = bits >= 64 ? ~0ull : (1ull << bits) - 1;
        gpu_times_ = std::getenv("MUA3_VK_GPU_TIMES") != nullptr;
        depth_general_ = std::getenv("MUA3_VK_DEPTH_GENERAL") != nullptr;
        if (depth_general_)
            LOG_INFO("Vulkan", "depth targets sampled while bound stay in the general layout (MUA3_VK_DEPTH_GENERAL)");
        gpu_pieces_ = gpu_times_ && std::atoi(std::getenv("MUA3_VK_GPU_TIMES")) >= 2;
        if (gpu_times_)
            LOG_INFO("Vulkan", "GPU times: {}", gpu_time_mask_ ? "on (timestamps at every pass and kernel)" : "this GPU's queue has no timestamps");
    }
    if (const char* e = std::getenv("MUA3_VK_SCALE3")) { // the render scale in thirds: 2 = two thirds, 3 = 1x, 6 = 2x
        SetRenderScale(u32(std::max(std::atoi(e), 1)));
        res_scale_fixed_ = true;
    }
    // The compute kernels' memory helpers cover 8 windows; cut down to the windows a dispatch binds they are a
    // fraction of the size. On by default where the driver's compiler is slow on the full ones (phones, AMD);
    // MUA3_GMEM_NARROW=0/1 says otherwise.
    // Off by default on Adreno: measured on the 830 (chapter 4 fight, runs in turn at the same CPU clocks) the GPU
    // thread took 15.4 ms with them against 11.3 without; the bind with offsets costs more there than the sets it
    // saves. MUA3_VK_DYNAMIC_OFFSETS=1 turns them on anyway.
    bool dyn = !display_.IsAdreno();
    if (const char* e = std::getenv("MUA3_VK_DYNAMIC_OFFSETS"))
        dyn = std::atoi(e) != 0;
    if (std::getenv("MUA3_VK_NO_DYNAMIC_OFFSETS"))
        dyn = false;
    if (dyn) {
        const u32 most = limits_.maxDescriptorSetUniformBuffersDynamic;
        dyn_budget_gfx_ = std::min<u32>(most / 2, 16);
        dyn_budget_cs_ = std::min<u32>(most, 16);
    }
    LOG_INFO("Vulkan", "constant buffers with dynamic offsets: {} per graphics stage, {} per kernel (the device allows {} a pipeline)", dyn_budget_gfx_,
             dyn_budget_cs_, limits_.maxDescriptorSetUniformBuffersDynamic);
    narrow_gmem_ = display_.IsAdreno() || display_.IsMali() || display_.IsAmd();
    if (const char* e = std::getenv("MUA3_GMEM_NARROW"))
        narrow_gmem_ = std::atoi(e) != 0;
    if (const char* e = std::getenv("MUA3_VK_SPLIT")) // (trial: a big kernel's body in pieces of at least this many lines)
        split_lines_ = u32(std::max(std::atoi(e), 0));
    if (build_sync_)
        return;
    const u32 n = display_.UnifiedMemory() ? 3 : 4;
    for (u32 i = 0; i < n; i++)
        builders_.emplace_back([this, i] {
            const bool heavy = i != 0; // (the first worker keeps to the short jobs)
            // Below the game's threads: a build takes what they leave (on a phone a compile at full priority costs
            // frames and heat).
#ifdef _WIN32
            SetThreadPriority(GetCurrentThread(), heavy ? -2 /* lowest */ : -1 /* below normal */);
#else
            setpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)), heavy ? 19 : 10);
#endif
            for (;;) {
                std::function<void()> job;
                {
                    std::unique_lock lk(build_mutex_);
                    build_cv_.wait(lk, [&] { return build_quit_ || !build_jobs_.empty() || (heavy && !heavy_jobs_.empty()); });
                    if (build_quit_)
                        return;
                    if (!build_jobs_.empty()) {
                        job = std::move(build_jobs_.front());
                        build_jobs_.pop_front();
                    } else {
                        job = std::move(heavy_jobs_.begin()->second);
                        heavy_jobs_.erase(heavy_jobs_.begin());
                    }
                }
                job();
                {
                    std::lock_guard lk(build_mutex_); // (so a waiter cannot miss the news)
                }
                built_cv_.notify_all();
            }
        });
    LOG_INFO("Vulkan", "pipelines are built by {} worker threads{}", n, narrow_gmem_ ? "; compute kernels narrowed to their bound memory windows" : "");
}

void VulkanRenderer::QueueBuild(std::function<void()> job, u64 cost) {
    if (build_sync_ || build_inline_) {
        job();
        return;
    }
    {
        std::lock_guard lk(build_mutex_);
        if (cost >= kHeavyBuild)
            heavy_jobs_.emplace(cost, std::move(job));
        else
            build_jobs_.push_back(std::move(job));
    }
    build_cv_.notify_all(); // (not _one: the first worker would swallow the news of a big kernel it never takes)
}

bool VulkanRenderer::AwaitBuild(const std::atomic<int>& state) {
    int st = state.load(std::memory_order_acquire);
    if (st == kReady)
        return true;
    if (st != kBuilding || build_wait_ns_ <= 0)
        return false;
    const auto t0 = std::chrono::steady_clock::now();
    {
        std::unique_lock lk(build_mutex_);
        built_cv_.wait_for(lk, std::chrono::nanoseconds(build_wait_ns_), [&] { return state.load(std::memory_order_acquire) != kBuilding; });
    }
    const s64 waited = s64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    build_wait_ns_ -= waited;
    slow_.build_ns += u64(waited);
    return state.load(std::memory_order_acquire) == kReady;
}

// ---- modules kept on disk
// Turning a big kernel's text into SPIR-V takes the renderer's thread a tenth of a second to a second, in the middle
// of play, at every start. What took 20 ms and more is kept in shader_cache/spirv, named by the generator's build and
// the text's hash, and read back at the next start. MUA3_VK_NO_SPIRV_CACHE=1: off.
namespace {
struct SpirvFileHead {
    u32 magic, version;
    u64 key, text_size, sum;
    u32 words, bindings;
};
constexpr u32 kSpirvFileMagic = 0x5650534Du; // "MSPV"
} // namespace

void VulkanRenderer::OpenSpirvStore() {
    spirv_store_ = std::getenv("MUA3_VK_NO_SPIRV_CACHE") == nullptr;
    if (!spirv_store_)
        return;
    spirv_dir_ = fs::path("shader_cache") / "spirv";
    const std::string mine = fmt::format("{:016x}_", dxbc::SpirvGeneratorStamp());
    std::error_code ec;
    u32 old = 0;
    std::vector<fs::path> stale;
    for (fs::directory_iterator it(spirv_dir_, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.size() != 17 + 16 + 4 || it->path().extension() != ".spv")
            continue;
        if (name.compare(0, 17, mine) == 0)
            spirv_stored_.insert(std::strtoull(name.substr(17, 16).c_str(), nullptr, 16));
        else
            stale.push_back(it->path()); // (another build of the generator wrote it)
    }
    for (const fs::path& p : stale)
        old += fs::remove(p, ec) ? 1 : 0;
    LOG_INFO("Vulkan", "modules kept from earlier runs: {}{}", spirv_stored_.size(), old ? fmt::format(" ({} of an older build removed)", old) : "");
}

bool VulkanRenderer::LoadSpirv(u64 key, u64 text_size, std::vector<u32>& words, std::vector<dxbc::SpirvBinding>& bindings) {
    const fs::path file = spirv_dir_ / fmt::format("{:016x}_{:016x}.spv", dxbc::SpirvGeneratorStamp(), key);
    const std::vector<u8> data = common::ReadFile(file);
    SpirvFileHead h{};
    if (data.size() < sizeof(h))
        return false;
    std::memcpy(&h, data.data(), sizeof(h));
    if (h.magic != kSpirvFileMagic || h.version != 1 || h.key != key || h.text_size != text_size || h.words < 5 || h.bindings > 4096 ||
        data.size() != sizeof(h) + u64(h.bindings) * 12 + u64(h.words) * 4)
        return false;
    const u8* at = data.data() + sizeof(h);
    if (ContentHash(at, data.size() - sizeof(h)) != h.sum)
        return false;
    bindings.clear();
    for (u32 i = 0; i < h.bindings; i++, at += 12) {
        u32 v[3];
        std::memcpy(v, at, 12);
        if (v[0] > u32(dxbc::SpirvBinding::WriteBuffer))
            return false;
        dxbc::SpirvBinding b;
        b.kind = dxbc::SpirvBinding::Kind(v[0]);
        b.binding = v[1];
        b.reg = v[2];
        bindings.push_back(b);
    }
    words.resize(h.words);
    std::memcpy(words.data(), at, u64(h.words) * 4);
    return true;
}

void VulkanRenderer::SaveSpirv(u64 key, u64 text_size, const std::vector<u32>& words, const std::vector<dxbc::SpirvBinding>& bindings) {
    std::vector<u8> data(sizeof(SpirvFileHead) + bindings.size() * 12 + words.size() * 4);
    u8* at = data.data() + sizeof(SpirvFileHead);
    for (const dxbc::SpirvBinding& b : bindings) {
        const u32 v[3] = {u32(b.kind), b.binding, b.reg};
        std::memcpy(at, v, 12);
        at += 12;
    }
    std::memcpy(at, words.data(), words.size() * 4);
    SpirvFileHead h{};
    h.magic = kSpirvFileMagic, h.version = 1;
    h.key = key, h.text_size = text_size;
    h.words = u32(words.size()), h.bindings = u32(bindings.size());
    h.sum = ContentHash(data.data() + sizeof(h), data.size() - sizeof(h));
    std::memcpy(data.data(), &h, sizeof(h));
    std::error_code ec;
    fs::create_directories(spirv_dir_, ec);
    // (written under another name first: a file with the real name is always whole)
    const fs::path file = spirv_dir_ / fmt::format("{:016x}_{:016x}.spv", dxbc::SpirvGeneratorStamp(), key);
    fs::path part = file;
    part += fmt::format(".{:x}.part", std::hash<std::thread::id>()(std::this_thread::get_id()) & 0xFFFF);
    if (!common::WriteFile(part, data))
        return;
    fs::rename(part, file, ec);
    if (ec)
        fs::remove(part, ec);
    else {
        std::lock_guard lk(ahead_mutex_);
        spirv_stored_.insert(key);
    }
}

bool VulkanRenderer::SpirvStored(u64 key) {
    std::lock_guard lk(ahead_mutex_);
    return spirv_stored_.count(key) != 0;
}

u64 VulkanRenderer::SpirvKey(const std::string& hlsl, u32 stage, bool float64) {
    return (ContentHash(hlsl.data(), hlsl.size()) ^ (u64(stage) + 1) * 0x9E3779B97F4A7C15ull) + (float64 ? 1 : 0);
}

// ---- the driver's pipeline cache on disk
void VulkanRenderer::LoadPipelineCache() {
    OpenSpirvStore();
    const VkPhysicalDeviceProperties& p = display_.Properties();
    pipeline_cache_path_ = fs::path("shader_cache") / fmt::format("vulkan_{:04x}_{:04x}.bin", p.vendorID, p.deviceID);
    std::vector<u8> data;
    if (!std::getenv("MUA3_VK_NO_PIPELINE_CACHE")) {
        std::error_code ec;
        if (fs::exists(pipeline_cache_path_, ec))
            data = common::ReadFile(pipeline_cache_path_);
    }
    // (the data begins with the driver's own header: size, version, vendor, device, cache UUID; a driver refuses what
    // another driver or version wrote, and this checks the same first so a stale file costs nothing)
    if (data.size() >= 32) {
        u32 head[4];
        std::memcpy(head, data.data(), 16);
        if (head[2] != p.vendorID || head[3] != p.deviceID || std::memcmp(data.data() + 16, p.pipelineCacheUUID, VK_UUID_SIZE) != 0)
            data.clear();
    } else {
        data.clear();
    }
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = data.size();
    ci.pInitialData = data.data();
    if (vkCreatePipelineCache(dev_, &ci, nullptr, &pipeline_cache_) != VK_SUCCESS) {
        ci.initialDataSize = 0;
        vkCreatePipelineCache(dev_, &ci, nullptr, &pipeline_cache_);
    }
    LOG_INFO("Vulkan", "pipeline cache: {} ({} KB)", data.empty() ? "new" : "from an earlier run", data.size() >> 10);
    // (per driver: a phone's replacement driver reports the same card; the maker's own driver, id 8, keeps the name
    // its list had before drivers were told apart)
    const u32 drv = display_.DriverId();
    refused_path_ = fs::path("shader_cache") / fmt::format("vulkan_refused_{:04x}_{:04x}_{:08x}{}.txt", p.vendorID, p.deviceID, p.driverVersion,
                                                           drv == 0 || drv == 8 ? "" : fmt::format("_d{}", drv));
    if (!std::getenv("MUA3_VK_NO_PIPELINE_CACHE")) {
        std::error_code ec;
        if (fs::exists(refused_path_, ec)) {
            const auto text = common::ReadFile(refused_path_);
            const std::string s(text.begin(), text.end());
            for (size_t at = 0; at < s.size();) {
                size_t nl = s.find('\n', at);
                nl = nl == std::string::npos ? s.size() : nl;
                if (nl > at)
                    if (const u64 hash = std::strtoull(s.substr(at, nl - at).c_str(), nullptr, 16))
                        refused_.insert(hash);
                at = nl + 1;
            }
            if (!refused_.empty())
                LOG_WARN("Vulkan", "{} compute kernels were refused by this driver version in an earlier run and are not tried again ({}): what they compute is missing",
                         refused_.size(), refused_path_.string());
        }
    }
}

// Written by a thread of its own: neither a slow disk nor a driver busy compiling holds a frame up.
void VulkanRenderer::SavePipelineCache() {
    if (!pipeline_cache_ || pipelines_built_ == pipelines_saved_ || std::getenv("MUA3_VK_NO_PIPELINE_CACHE"))
        return;
    static std::atomic<bool> writing{false};
    if (writing.exchange(true))
        return; // (the last save is still on its way to the disk: the next one carries these too)
    pipelines_saved_ = pipelines_built_;
    // (the data is fetched there too: a driver may hold the cache while a worker compiles with it)
    std::thread([dev = dev_, cache = pipeline_cache_, path = pipeline_cache_path_] {
        size_t size = 0;
        auto data = std::make_unique<std::vector<u8>>();
        if (vkGetPipelineCacheData(dev, cache, &size, nullptr) != VK_SUCCESS || !size) {
            writing = false;
            return;
        }
        data->resize(size);
        if (vkGetPipelineCacheData(dev, cache, &size, data->data()) != VK_SUCCESS) {
            writing = false;
            return;
        }
        data->resize(size);
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        const fs::path tmp = path.string() + ".tmp";
        if (common::WriteFile(tmp, *data))
            fs::rename(tmp, path, ec);
        writing = false;
    }).detach();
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

bool VulkanRenderer::FormatHas(VkFormat f, VkFormatFeatureFlags image, VkFormatFeatureFlags buffer) const {
    VkFormatProperties p{};
    vkGetPhysicalDeviceFormatProperties(display_.Gpu(), f, &p);
    return (p.optimalTilingFeatures & image) == image && (p.bufferFeatures & buffer) == buffer;
}

// ---- device memory in blocks
bool VulkanRenderer::AllocMemory(const VkMemoryRequirements& req, u32 type, bool images, MemPiece& out) {
    constexpr u64 kBlock = 64ull << 20;
    const bool visible = (mem_props_.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    const u64 align = std::max<u64>(req.alignment, 256);
    auto allocate = [&](u64 size, VkDeviceMemory& mem, u8*& map) {
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = size;
        ai.memoryTypeIndex = type;
        if (vkAllocateMemory(dev_, &ai, nullptr, &mem) != VK_SUCCESS)
            return false;
        map = nullptr;
        if (visible) {
            void* p = nullptr;
            vkMapMemory(dev_, mem, 0, VK_WHOLE_SIZE, 0, &p);
            map = static_cast<u8*>(p);
        }
        mem_allocated_ += size;
        return true;
    };
    if (req.size <= kBlock / 4) {
        for (int pass = 0; pass < 2; pass++) {
            for (u32 i = 0; i < mem_blocks_.size(); i++) {
                MemBlock& b = mem_blocks_[i];
                if (b.type != type || b.images != images)
                    continue;
                for (auto it = b.free.begin(); it != b.free.end(); ++it) { // first fit
                    const u64 at = common::AlignUp(it->first, align);
                    if (at + req.size > it->first + it->second)
                        continue;
                    const u64 fo = it->first, fs = it->second;
                    b.free.erase(it);
                    if (at > fo)
                        b.free[fo] = at - fo;
                    if (at + req.size < fo + fs)
                        b.free[at + req.size] = fo + fs - (at + req.size);
                    out = {b.memory, at, req.size, b.map ? b.map + at : nullptr, i + 1};
                    return true;
                }
            }
            if (pass)
                break;
            MemBlock nb;
            nb.size = kBlock, nb.type = type, nb.images = images;
            if (!allocate(kBlock, nb.memory, nb.map))
                break; // (no room for a whole block: an allocation of the piece's own size below)
            nb.free[0] = kBlock;
            mem_blocks_.push_back(std::move(nb));
        }
    }
    out = {};
    out.size = req.size;
    return allocate(req.size, out.memory, out.map);
}

void VulkanRenderer::FreeMemory(MemPiece& p) {
    if (!p.memory)
        return;
    if (!p.block) {
        vkFreeMemory(dev_, p.memory, nullptr);
        mem_allocated_ -= p.size;
    } else {
        auto& free = mem_blocks_[p.block - 1].free;
        u64 off = p.offset, size = p.size;
        auto next = free.lower_bound(off);
        if (next != free.begin()) { // joins the free range before it
            auto prev = std::prev(next);
            if (prev->first + prev->second == off) {
                off = prev->first;
                size += prev->second;
                free.erase(prev);
            }
        }
        if (next != free.end() && off + size == next->first) { // and the one after
            size += next->second;
            free.erase(next);
        }
        free[off] = size;
    }
    p = {};
}

void VulkanRenderer::DestroyImage(Image& img) {
    if (img.view)
        vkDestroyImageView(dev_, img.view, nullptr);
    if (img.image)
        vkDestroyImage(dev_, img.image, nullptr);
    FreeMemory(img.mem);
    img = {};
}

// `readback`: memory the host reads from (cached: reads from a card's write-combined memory are very slow).
VulkanRenderer::Buffer VulkanRenderer::MakeBuffer(u64 size, VkBufferUsageFlags usage, bool host_visible, bool readback) {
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
    if (readback) {
        ai.memoryTypeIndex = ~0u;
        for (const VkMemoryPropertyFlags want :
             {VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT),
              VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT),
              VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)}) {
            for (u32 i = 0; i < mem_props_.memoryTypeCount && ai.memoryTypeIndex == ~0u; i++)
                if ((req.memoryTypeBits & (1u << i)) && (mem_props_.memoryTypes[i].propertyFlags & want) == want)
                    ai.memoryTypeIndex = i;
            if (ai.memoryTypeIndex != ~0u)
                break;
        }
        if (ai.memoryTypeIndex == ~0u)
            PANIC("Vulkan: no host-visible memory for a readback buffer");
        b.readback = true;
    }
    if (!AllocMemory(req, ai.memoryTypeIndex, false, b.mem))
        PANIC("Vulkan: no memory for a buffer of {} bytes", size);
    vkBindBufferMemory(dev_, b.buffer, b.mem.memory, b.mem.offset);
    if (host_visible)
        b.map = b.mem.map;
    return b;
}

// Before the host reads a readback buffer the GPU wrote (memory that is cached but not coherent needs it).
void VulkanRenderer::SyncForRead(const Buffer& b) {
    if (!b.readback || !b.mem.memory)
        return;
    VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    r.memory = b.mem.memory; // (the whole block: a no-op where the memory is coherent)
    r.size = VK_WHOLE_SIZE;
    vkInvalidateMappedMemoryRanges(dev_, 1, &r);
}

void VulkanRenderer::DestroyBuffer(Buffer& b) {
    if (b.buffer)
        vkDestroyBuffer(dev_, b.buffer, nullptr);
    FreeMemory(b.mem);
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
    if (!AllocMemory(req, ai.memoryTypeIndex, true, img.mem)) {
        vkDestroyImage(dev_, img.image, nullptr);
        img = {};
        return false;
    }
    vkBindImageMemory(dev_, img.image, img.mem.memory, img.mem.offset);
    img.view = MakeView(img, view_type, aspect);
    return true;
}

// The image may still be in use by commands recorded this frame: it goes when the frame comes round again.
void VulkanRenderer::Retire(Image& img) {
    if (img.image)
        Cur().retired_images.push_back(img);
    img = {};
}

void VulkanRenderer::Retire(Buffer& b) {
    if (b.buffer)
        Cur().retired_buffers.push_back(b);
    b = {};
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

void VulkanRenderer::BufferBarrier(VkCommandBuffer cmd) {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                      VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                      VK_ACCESS_UNIFORM_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                         0, 1, &b, 0, nullptr, 0, nullptr);
}

// ================================================================ frame
void VulkanRenderer::BeginCommands(Frame& f) {
    while (f.cmds.size() < f.cmds_used + 2) {
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = f.pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        VkCommandBuffer c = VK_NULL_HANDLE;
        vkAllocateCommandBuffers(dev_, &cai, &c);
        f.cmds.push_back(c);
    }
    f.upload = f.cmds[f.cmds_used++];
    f.draw = f.cmds[f.cmds_used++];
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    dyn_.valid = false; // (a new command buffer starts with nothing set)
    vkBeginCommandBuffer(f.upload, &bi);
    vkBeginCommandBuffer(f.draw, &bi);
}

void VulkanRenderer::BeginFrame() {
    Frame& f = Cur();
    if (f.begun)
        return;
    {
        const ProfScope wait(prof_.wait);
        vkWaitForFences(dev_, 1, &f.fence, VK_TRUE, UINT64_MAX);
    }
    completed_batch_ = std::max(completed_batch_, f.batch);
    for (Image& i : f.retired_images)
        DestroyImage(i);
    f.retired_images.clear();
    for (VkImageView v : f.retired_views)
        vkDestroyImageView(dev_, v, nullptr);
    f.retired_views.clear();
    for (VkBufferView v : f.retired_buffer_views)
        vkDestroyBufferView(dev_, v, nullptr);
    f.retired_buffer_views.clear();
    for (Buffer& b : f.big_staging)
        DestroyBuffer(b);
    f.big_staging.clear();
    for (Buffer& b : f.retired_buffers)
        DestroyBuffer(b);
    f.retired_buffers.clear();
    vkResetCommandPool(dev_, f.pool, 0);
    for (VkDescriptorPool p : f.pools)
        vkResetDescriptorPool(dev_, p, 0);
    f.pool_index = 0;
    f.uniform.used = f.vertex.used = f.staging.used = 0;
    f.cmds_used = 0;
    cb_cache_.clear();
    last_drv_valid_ = false;
    cb_by_address_.clear();
    sampler_by_entry_.clear(); // (samplers can go between frames)
    set_cache_.clear();
    if (f.queries)
        ReadGpuTimes(f);
    BeginCommands(f);
    f.begun = true;
    if (gpu_times_ && gpu_time_mask_) {
        if (!f.queries) {
            VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qi.queryCount = kGpuSpans;
            vkCreateQueryPool(dev_, &qi, nullptr, &f.queries);
        }
        if (f.queries) {
            vkCmdResetQueryPool(f.upload, f.queries, 0, kGpuSpans);
            GpuMark(1, "between passes: uploads of textures and tables, barriers, the rest", nullptr, f.upload);
        }
    }
}

u64 VulkanRenderer::ContentKey(const void* data, size_t size) { return ContentHash(data, size); }

// ---- GPU times
void VulkanRenderer::GpuMark(u64 key, const char* kind, const Surface* target, VkCommandBuffer into) {
    Frame& f = Cur();
    if (!gpu_times_ || !f.queries || f.span_keys.size() >= kGpuSpans)
        return;
    if (key == 1 && !f.span_keys.empty() && f.span_keys.back() == 1)
        return; // (still between passes)
    if (!gpu_costs_.count(key)) {
        GpuCost& c = gpu_costs_[key];
        if (target)
            c.name = fmt::format("{} {:#x} {}x{}{} format {:#x}{}", kind, target->gpu_va, target->width, target->height,
                                 target->scale3 != 3 ? fmt::format(" (drawn at {}x{})", target->img.width, target->img.height) : "", target->format,
                                 gpu_mark_suffix_);
        else
            c.name = kind ? kind : "?";
    }
    vkCmdWriteTimestamp(into ? into : f.draw, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, f.queries, u32(f.span_keys.size()));
    f.span_keys.push_back(key);
    gpu_span_key_ = key;
}

void VulkanRenderer::ReadGpuTimes(Frame& f) {
    const size_t n = f.span_keys.size();
    if (n >= 2) {
        std::vector<u64> t(n);
        if (vkGetQueryPoolResults(dev_, f.queries, 0, u32(n), n * 8, t.data(), 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            for (size_t i = 0; i + 1 < n; i++) {
                GpuCost& c = gpu_costs_[f.span_keys[i]];
                c.ticks += (t[i + 1] - t[i]) & gpu_time_mask_;
                c.spans++;
            }
            gpu_cost_frames_++;
        }
    }
    f.span_keys.clear();
    if (!gpu_times_) {
        vkDestroyQueryPool(dev_, f.queries, nullptr);
        f.queries = VK_NULL_HANDLE;
    }
}

void VulkanRenderer::LogGpuTimes() {
    if (!gpu_cost_frames_)
        return;
    const double ms = double(display_.Properties().limits.timestampPeriod) / 1e6 / double(gpu_cost_frames_);
    std::vector<const GpuCost*> list;
    u64 total = 0, spans = 0;
    for (auto& [k, c] : gpu_costs_) {
        if (c.spans)
            list.push_back(&c);
        total += c.ticks;
        spans += k > 8 ? c.spans : 0; // (passes and kernels; the small keys are what lies between)
    }
    std::sort(list.begin(), list.end(), [](auto* a, auto* b) { return a->ticks > b->ticks; });
    LOG_INFO("Vulkan", "GPU time per frame: {:.2f} ms in {:.1f} passes and kernels (over {} frames); the largest:", double(total) * ms,
             double(spans) / double(gpu_cost_frames_), gpu_cost_frames_);
    for (size_t i = 0; i < list.size() && i < (gpu_pieces_ ? 40u : 24u); i++)
        LOG_INFO("Vulkan", "  {:6.2f} ms  {:5.1f} spans {:6.1f} draws  {}{}", double(list[i]->ticks) * ms, double(list[i]->spans) / double(gpu_cost_frames_),
                 double(list[i]->draws) / double(gpu_cost_frames_), list[i]->name,
                 gpu_pieces_ && list[i]->draws
                     ? fmt::format(" [of its draws: {:.1f} test depth, {:.1f} write it, {:.1f} test stencil, {:.1f} sample the depth target]",
                                   double(list[i]->use[0]) / double(gpu_cost_frames_), double(list[i]->use[1]) / double(gpu_cost_frames_),
                                   double(list[i]->use[2]) / double(gpu_cost_frames_), double(list[i]->use[3]) / double(gpu_cost_frames_))
                     : "");
    {
        std::vector<std::pair<u64, const char*>> ends;
        for (auto& [why, n] : pass_ends_)
            ends.emplace_back(n, why);
        std::sort(ends.rbegin(), ends.rend());
        std::string text;
        for (auto& [n, why] : ends)
            text += fmt::format("{}{:.1f} {}", text.empty() ? "" : ", ", double(n) / double(gpu_cost_frames_), why);
        LOG_INFO("Vulkan", "  passes ended per frame by: {}", text);
        pass_ends_.clear();
    }
    LOG_INFO("Vulkan", "  particle draw arguments converted per frame: {:.1f} before a pass, {:.1f} inside one (ending it)", double(quad_early_) / double(gpu_cost_frames_),
             double(quad_late_) / double(gpu_cost_frames_));
    quad_early_ = quad_late_ = 0;
    LOG_INFO("Vulkan", "  clears per frame: {:.1f} as a pass's load operation, {:.1f} carried out on their own", double(clears_as_load_) / double(gpu_cost_frames_),
             double(clears_flushed_) / double(gpu_cost_frames_));
    clears_as_load_ = clears_flushed_ = 0;
    if (depth_general_)
        LOG_INFO("Vulkan", "  draws per frame that sampled their own depth target in the general layout (no new pass): {:.1f}",
                 double(general_draws_) / double(gpu_cost_frames_));
    general_draws_ = 0;
    for (auto& [k, c] : gpu_costs_)
        c.ticks = c.spans = c.draws = 0, c.use[0] = c.use[1] = c.use[2] = c.use[3] = 0;
    gpu_cost_frames_ = 0;
}

void VulkanRenderer::EndPass(const char* why) {
    if (!in_pass_)
        return;
    if (gpu_times_)
        pass_ends_[why ? why : "other"]++;
    if (trace_passes_ > 0) {
        const Surface* first = pass_depth_;
        for (u32 i = pass_count_; i-- > 0;)
            if (pass_color_[i])
                first = pass_color_[i];
        LOG_INFO("Vulkan", "pass {:3}: {:#x} {}x{} format {:#x}{}, {} draws ({} test depth, {} write it, {} test stencil, {} sample the depth target), ended by: {}",
                 pass_trace_index_++, first ? first->gpu_va : 0, first ? first->width : 0, first ? first->height : 0, first ? first->format : 0,
                 pass_depth_ ? (pass_depth_ro_ ? " + depth read-only" : " + depth") : "", drawn_ - pass_first_draw_, pass_use_[0], pass_use_[1], pass_use_[2],
                 pass_use_[3], why ? why : "other");
    }
    vkCmdEndRendering(Cur().draw);
    for (u32 i = 0; i < pass_count_; i++)
        if (pass_color_[i] && pass_color_[i]->read_after_draw)
            Transition(Cur().draw, pass_color_[i]->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (pass_depth_ && pass_depth_->read_after_draw && !pass_depth_->general)
        Transition(Cur().draw, pass_depth_->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    GpuMark(1);
    in_pass_ = false;
    pass_count_ = 0;
    pass_color_ = {};
    pass_depth_ = nullptr;
    pass_depth_ro_ = false;
}

void VulkanRenderer::SubmitAndWait() {
    Frame& f = Cur();
    if (!f.begun)
        return; // (nothing recorded since the last submit)
    EndPass("mid-frame submit");
    vkEndCommandBuffer(f.upload);
    vkEndCommandBuffer(f.draw);
    const VkCommandBuffer cmds[2] = {f.upload, f.draw};
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 2;
    si.pCommandBuffers = cmds;
    {
        std::lock_guard queue_lock(display_.QueueMutex());
        if (const VkResult r = vkQueueSubmit(display_.Queue(), 1, &si, flush_fence_); r != VK_SUCCESS)
            LOG_ERROR("Vulkan", "vkQueueSubmit failed ({})", int(r));
    }
    {
        const ProfScope wait(prof_.wait);
        vkWaitForFences(dev_, 1, &flush_fence_, VK_TRUE, UINT64_MAX);
    }
    vkResetFences(dev_, 1, &flush_fence_);
    completed_batch_ = batch_++;
    flushes_++;
    BeginCommands(f);
}

bool VulkanRenderer::BatchDone(u64 batch) {
    if (batch <= completed_batch_)
        return true;
    if (batch >= batch_)
        return false; // still being recorded
    for (Frame& f : frames_)
        if (f.batch >= batch && f.batch > completed_batch_ && vkGetFenceStatus(dev_, f.fence) == VK_SUCCESS)
            completed_batch_ = std::max(completed_batch_, f.batch);
    return batch <= completed_batch_;
}

void VulkanRenderer::WaitBatch(u64 batch) {
    if (batch <= completed_batch_)
        return;
    if (batch >= batch_) {
        SubmitAndWait();
        return;
    }
    for (Frame& f : frames_)
        if (f.batch >= batch && f.batch > completed_batch_) {
            const ProfScope wait(prof_.wait);
            vkWaitForFences(dev_, 1, &f.fence, VK_TRUE, UINT64_MAX);
            completed_batch_ = std::max(completed_batch_, f.batch);
        }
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

VkDescriptorSet VulkanRenderer::AllocSet(VkDescriptorSetLayout layout) {
    Frame& f = Cur();
    for (;;) {
        if (f.pool_index >= f.pools.size()) {
            const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16384}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 16384},
                                                  {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16384},
                                                  {VK_DESCRIPTOR_TYPE_SAMPLER, 16384},        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8192},
                                                  {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 4096}};
            VkDescriptorPoolCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            dci.maxSets = 4096;
            dci.poolSizeCount = u32(std::size(sizes));
            dci.pPoolSizes = sizes;
            VkDescriptorPool p = VK_NULL_HANDLE;
            if (vkCreateDescriptorPool(dev_, &dci, nullptr, &p) != VK_SUCCESS)
                return VK_NULL_HANDLE;
            f.pools.push_back(p);
        }
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = f.pools[f.pool_index];
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(dev_, &ai, &set) == VK_SUCCESS)
            return set;
        f.pool_index++; // (this pool is full: the next one)
    }
}

// ================================================================ targets
VulkanRenderer::Surface* VulkanRenderer::FindSurfaceByGpu(u64 gpu_va) {
    auto it = surfaces_.find(gpu_va);
    if (it == surfaces_.end() || !it->second)
        return nullptr;
    it->second->last_use = frame_counter_;
    return it->second.get();
}

bool VulkanRenderer::IsTarget(const Surface* s) const {
    return std::find(draw_targets_.begin(), draw_targets_.end(), s) != draw_targets_.end();
}

void VulkanRenderer::DropSurfaceImages(Surface& s) {
    for (u32 i = 0; i < pass_count_; i++)
        if (pass_color_[i] == &s)
            EndPass("target dropped");
    if (pass_depth_ == &s)
        EndPass("target dropped");
    for (Surface*& t : draw_targets_)
        if (t == &s)
            t = nullptr;
    for (VkImageView* v : {&s.sample_view, &s.copy_view, &s.sub_view})
        if (*v) {
            Cur().retired_views.push_back(*v);
            *v = VK_NULL_HANDLE;
        }
    Retire(s.img);
    Retire(s.copy);
    Retire(s.sub);
}

// The render scale applies to screen-shaped targets (the frame and its half and quarter size passes); shadow maps,
// tables and other square or tiny targets keep their size. (The Direct3D renderer's rule.)
u32 VulkanRenderer::SurfaceScale(u64 gpu_va, u32 width, u32 height) const {
    const bool screen_like = width >= 240 && height >= 135 && width > height && std::abs(int(width * 9) - int(height * 16)) <= int(width * 9 / 16);
    if (!screen_like)
        return 3;
    if (present_vas_.count(gpu_va) || hud_depth_vas_.count(gpu_va))
        return std::max<u32>(res_scale3_, 3);
    return res_scale3_;
}

VulkanRenderer::Surface* VulkanRenderer::GetSurface(u64 gpu_va, u32 width, u32 height, u32 format, u32 tile, bool depth) {
    if (!gpu_va || !width || !height || width > 16384 || height > 16384)
        return nullptr;
    auto& slot = surfaces_[gpu_va];
    const u32 scale3 = SurfaceScale(gpu_va, width, height);
    if (slot && slot->width == width && slot->height == height && slot->format == format && slot->depth == depth && slot->scale3 == scale3) {
        slot->last_use = frame_counter_;
        return slot.get();
    }
    const RtFormatInfo fi = depth ? ZetaFormat(format) : RtFormat(format);
    VkFormat vf = ToVk(fi.dxgi);
    // 24-bit depth where the GPU has it (the depth bias the game sets counts in its units); 32-bit float elsewhere.
    if (fi.dxgi == DXGI_FORMAT_D24_UNORM_S8_UINT &&
        FormatHas(VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
        vf = VK_FORMAT_D24_UNORM_S8_UINT;
    if (vf == VK_FORMAT_UNDEFINED) {
        if (Once(fmt::format("rtfmt{}{:#x}", depth, format)))
            LOG_ERROR("Vulkan", "{} target format {:#x} is not handled", depth ? "depth" : "colour", format);
        return nullptr;
    }
    BeginFrame();
    if (slot) // replaced: its contents are dropped, as the Direct3D renderer does
        DropSurfaceImages(*slot);
    auto s = std::make_unique<Surface>();
    slow_.surfaces++;
    s->gpu_va = gpu_va;
    s->cpu_va = G().As().Translate(gpu_va);
    s->format = format;
    s->depth = depth;
    s->width = width, s->height = height;
    s->scale3 = scale3;
    const u32 tw = s->Scaled(width), th = s->Scaled(height);
    s->last_use = frame_counter_;
    const bool stencil = vf == VK_FORMAT_D32_SFLOAT_S8_UINT || vf == VK_FORMAT_D24_UNORM_S8_UINT;
    const VkImageAspectFlags aspect = depth ? (VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)) : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageUsageFlags usage = (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!MakeImage(s->img, VK_IMAGE_TYPE_2D, vf, tw, th, 1, 1, 1, usage, 0, VK_IMAGE_VIEW_TYPE_2D, aspect)) {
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
            u8* dst = Stage(u64(tw) * th * fi.bpp, sb, so);
            if (s->scale3 == 3) {
                Deswizzle(raw.data(), dst, width, height, 1, fi.bpp, bh, 0, width * fi.bpp);
            } else { // (resized by the nearest texel)
                std::vector<u8> lin(u64(width) * height * fi.bpp);
                Deswizzle(raw.data(), lin.data(), width, height, 1, fi.bpp, bh, 0, width * fi.bpp);
                for (u32 y = 0; y < th; y++)
                    for (u32 x = 0; x < tw; x++)
                        std::memcpy(dst + (u64(y) * tw + x) * fi.bpp,
                                    &lin[(u64(std::min(y * 3 / s->scale3, height - 1)) * width + std::min(x * 3 / s->scale3, width - 1)) * fi.bpp], fi.bpp);
            }
            VkBufferImageCopy r{};
            r.bufferOffset = so;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {tw, th, 1};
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
    LOG_INFO("Vulkan", "{} target {:#x}: {}x{}{}, format {:#x}{}", depth ? "depth" : "colour", gpu_va, width, height,
             s->scale3 != 3 ? fmt::format(" (drawn at {}x{})", tw, th) : "", format, filled ? ", from guest memory" : "");
    slot = std::move(s);
    return slot.get();
}

// A texture that is a render target. Sampled in place when the draw does not render into it; otherwise from a
// snapshot taken before the pass (Vulkan, like Direct3D, cannot sample an attachment being written), except the
// depth target of a draw that writes no depth or stencil, which is bound read-only and sampled in place.
VkImageView VulkanRenderer::SurfaceView(Surface& s, u32 w, u32 h, bool& in_place) {
    in_place = false;
    view_layout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    FlushClear(s);
    VkCommandBuffer cmd = Cur().draw;
    const bool target = IsTarget(&s);
    const bool whole = s.depth || !w || !h || w > s.width || h > s.height || (w == s.width && h == s.height);
    w = std::min(s.Scaled(w), s.img.width), h = std::min(s.Scaled(h), s.img.height); // (the region in the image's own texels)
    const VkImageAspectFlags copy_aspect = s.img.aspect;
    auto copy_into = [&](Image& dst, u32 cw, u32 ch) {
        EndPass("snapshot of a target sampled while drawn into");
        const VkImageLayout before = s.img.layout;
        Transition(cmd, s.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Transition(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy r{};
        r.srcSubresource = {copy_aspect, 0, 0, 1};
        r.dstSubresource = {copy_aspect, 0, 0, 1};
        r.extent = {cw, ch, 1};
        GpuMark(3, "between passes: snapshot copies of targets sampled while drawn into");
        vkCmdCopyImage(cmd, s.img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        GpuMark(1);
        Transition(cmd, dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (before != VK_IMAGE_LAYOUT_UNDEFINED)
            Transition(cmd, s.img, before);
    };
    auto make_copy = [&](Image& img, VkImageView& view, u32 cw, u32 ch) {
        if (!MakeImage(img, VK_IMAGE_TYPE_2D, s.img.format, cw, ch, 1, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0,
                       VK_IMAGE_VIEW_TYPE_2D, s.img.aspect))
            return false;
        view = s.depth ? MakeView(img, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT) : VK_NULL_HANDLE;
        return true;
    };
    if (whole) {
        if (!target) {
            const VkImageLayout want = s.general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            view_layout_ = want;
            if (s.img.layout != want) {
                s.read_after_draw = true;
                if (trace_passes_ > 0 && in_pass_)
                    LOG_INFO("Vulkan", "  (sampled: {:#x} {}x{} format {:#x}{}, in layout {})", s.gpu_va, s.width, s.height, s.format, s.depth ? " depth" : "",
                             int(s.img.layout));
                EndPass("sampled target changes layout");
                Transition(cmd, s.img, want);
            }
            return s.depth ? s.sample_view : s.img.view;
        }
        if (s.depth && &s == draw_targets_[8] && !WritesDepthStencil(G().State())) {
            in_place = true;
            view_layout_ = s.general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
            return s.sample_view;
        }
        if (!s.copy.image && !make_copy(s.copy, s.copy_view, s.img.width, s.img.height))
            return VK_NULL_HANDLE;
        if (s.copy_serial != s.write_serial) {
            // On the Switch a draw sees what earlier draws rendered into a texture it samples only after a barrier that
            // invalidates the texture cache. Within one pass of the game with no such barrier since the copy, the copy
            // stays: it is what the game is allowed to see (and saves a whole-target copy per draw).
            const u32 barriers = G().State().texture_barriers;
            if (!(s.copy_serial && s.copy_barrier == barriers && s.copy_pass == target_pass_)) {
                copy_into(s.copy, s.img.width, s.img.height);
                s.copy_serial = s.write_serial;
                s.copy_barrier = barriers;
                s.copy_pass = target_pass_;
            }
        }
        return s.depth ? s.copy_view : s.copy.view;
    }
    // The texture covers only part of the target: a copy of exactly that region.
    if (!s.sub.image || s.sub.width != w || s.sub.height != h) {
        if (s.sub_view)
            Cur().retired_views.push_back(s.sub_view), s.sub_view = VK_NULL_HANDLE;
        Retire(s.sub);
        if (!make_copy(s.sub, s.sub_view, w, h))
            return VK_NULL_HANDLE;
        s.sub_serial = 0;
    }
    if (s.sub_serial != s.write_serial) {
        copy_into(s.sub, w, h);
        s.sub_serial = s.write_serial;
    }
    return s.sub.view;
}

void VulkanRenderer::ClearColor(u32 rt, const float color[4]) {
    const DrawState& m = G().State();
    if (rt >= 8 || !m.color[rt].format)
        return;
    Surface* s = GetSurface(m.color[rt].addr, m.color[rt].width, m.color[rt].height, m.color[rt].format, m.color[rt].tile, false);
    if (!s)
        return;
    BeginFrame();
    EndPassOf(*s);
    VkClearColorValue v{};
    std::memcpy(v.float32, color, 16);
    if (const int kind = IntKind(s->img.format)) { // (integer targets take integer clear values)
        for (int i = 0; i < 4; i++)
            if (kind == 1)
                v.uint32[i] = u32(std::max(color[i], 0.0f));
            else
                v.int32[i] = s32(color[i]);
    }
    s->clear_color = true; // (carried out as the next pass's load operation, or by FlushClear)
    s->clear_color_value = v;
    s->write_serial = ++surface_writes_;
}

void VulkanRenderer::EndPassOf(const Surface& s) {
    if (!in_pass_)
        return;
    bool bound = pass_depth_ == &s;
    for (u32 i = 0; i < pass_count_; i++)
        bound |= pass_color_[i] == &s;
    if (bound)
        EndPass("clear of a bound target");
}

void VulkanRenderer::FlushClear(Surface& s) {
    if (!s.clear_color && !s.clear_depth && !s.clear_stencil)
        return;
    BeginFrame();
    EndPass("clear carried out");
    VkCommandBuffer cmd = Cur().draw;
    Transition(cmd, s.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    GpuMark(8, "between passes: clears carried out on their own");
    if (s.clear_color) {
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, s.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &s.clear_color_value, 1, &range);
    } else {
        const VkImageAspectFlags aspects = (s.clear_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (s.clear_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        const VkImageSubresourceRange range{aspects, 0, 1, 0, 1};
        vkCmdClearDepthStencilImage(cmd, s.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &s.clear_ds_value, 1, &range);
    }
    GpuMark(1);
    s.clear_color = s.clear_depth = s.clear_stencil = false;
    clears_flushed_++;
}

void VulkanRenderer::ClearDepthStencil(bool depth, bool stencil, float depth_value, u8 stencil_value) {
    const DrawState& m = G().State();
    if (!m.depth.enabled || (!depth && !stencil))
        return;
    Surface* s = GetSurface(m.depth.addr, m.depth.width, m.depth.height, m.depth.format, 0, true);
    if (!s)
        return;
    VkImageAspectFlags aspects = 0;
    if (depth)
        aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (stencil && (s->img.aspect & VK_IMAGE_ASPECT_STENCIL_BIT))
        aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!aspects)
        return;
    BeginFrame();
    EndPassOf(*s);
    if (aspects & VK_IMAGE_ASPECT_DEPTH_BIT)
        s->clear_depth = true, s->clear_ds_value.depth = depth_value;
    if (aspects & VK_IMAGE_ASPECT_STENCIL_BIT)
        s->clear_stencil = true, s->clear_ds_value.stencil = stencil_value;
    s->write_serial = ++surface_writes_;
}

// ================================================================ shaders
void VulkanRenderer::ForgetCode() {
    shader_by_addr_.clear();
    compute_by_key_.clear();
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
    MarkTexturesDirty(gpu_va, size);
    for (auto& [addr, w] : watched_)
        if (addr < gpu_va + size && gpu_va < addr + w.size) {
            ForgetCode();
            break;
        }
}

// Watches the program at `gpu_va`: an address cache entry is only good while the code there is the same.
size_t VulkanRenderer::WatchCode(u64 gpu_va, size_t size) {
    if (const u64 cpu = G().As().Translate(gpu_va)) {
        G().Mem().TrackWrites(cpu, size, 3);
        std::vector<u8> now(size);
        G().ReadGpuPartial(gpu_va, now.data(), size);
        watched_[gpu_va] = {cpu, size, Hash64(now.data(), size)};
    }
    return size;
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
    WatchCode(addr, size);
    bool emits = false;
    for (size_t off = 0x50 + 8; off + 8 <= size; off += 8) {
        if (((off - 0x50) % 32) == 0)
            continue; // a scheduling word
        u64 insn;
        std::memcpy(&insn, buf.data() + off, 8);
        const shader::Op op = shader::Decode(insn);
        emits |= op == shader::Op::OUT_reg || op == shader::Op::OUT_cbuf || op == shader::Op::OUT_imm;
    }
    LOG_INFO("Vulkan", "geometry program at {:#x}: {}", addr, emits ? "emits primitives (not run: its draws go without it)" : "emits nothing (the culling pass)");
    return it->second = emits;
}

// SPIR-V, module, the stage's descriptor set layout and (compute) the pipeline, from the translator's HLSL.
bool VulkanRenderer::Compile(Shader& s, std::string hlsl) {
    const char* const stage_name = s.stage == shader::Stage::Vertex ? "vertex" : s.stage == shader::Stage::Compute ? "compute" : "pixel";
    const dxbc::Stage ds = s.stage == shader::Stage::Vertex ? dxbc::Stage::Vertex : s.stage == shader::Stage::Compute ? dxbc::Stage::Compute
                                                                                                                 : dxbc::Stage::Pixel;
    std::vector<u32> words;
    std::string err;
    const auto t0 = std::chrono::steady_clock::now();
    const bool float64 = display_.Features().shaderFloat64;
    const u64 store_key = SpirvKey(hlsl, u32(ds), float64);
    const bool ahead = AheadTakeSpirv(store_key, words, s.bindings);
    const bool stored = !ahead && spirv_store_ && SpirvStored(store_key) && LoadSpirv(store_key, hlsl.size(), words, s.bindings);
    const bool ok = ahead || stored || dxbc::CompileHlslToSpirv(hlsl, ds, words, err, &s.bindings, nullptr, float64);
    if (ok && !ahead && !stored && spirv_store_ && std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(20))
        SaveSpirv(store_key, hlsl.size(), words, s.bindings);
    if (std::getenv("MUA3_VK_DUMP")) { // test aid: every shader's HLSL and SPIR-V into vk_dump/ (for spirv-val on a PC)
        std::error_code ec;
        fs::create_directories("vk_dump", ec);
        const std::string base = fmt::format("vk_dump/{:016x}.{}", s.hash, s.stage == shader::Stage::Vertex ? "vs" : s.stage == shader::Stage::Compute ? "cs" : "ps");
        common::WriteFile(base + ".hlsl", {reinterpret_cast<const u8*>(hlsl.data()), hlsl.size()});
        if (ok)
            common::WriteFile(base + ".spv", {reinterpret_cast<const u8*>(words.data()), words.size() * 4});
    }
    if (!ok) {
        LOG_ERROR("Vulkan", "shader {:016x} ({}): SPIR-V generation failed: {}", s.hash, stage_name, err);
        return false;
    }
    // Debug: shader_override/<hash>.<cs|ps|vs>.spv replaces a shader's module (same bindings; e.g. the dumped one put
    // through spirv-opt on a PC, to see what a driver's compiler accepts or how much faster its result runs).
    static const bool spv_overrides = fs::exists("shader_override");
    if (spv_overrides) {
        const fs::path file = fs::path("shader_override") / fmt::format("{:016x}.{}.spv", s.hash, s.stage == shader::Stage::Vertex ? "vs" : s.stage == shader::Stage::Compute ? "cs" : "ps");
        std::error_code ec;
        if (fs::exists(file, ec)) {
            const auto bytes = common::ReadFile(file);
            words.assign(bytes.size() / 4, 0);
            std::memcpy(words.data(), bytes.data(), words.size() * 4);
            LOG_INFO("Vulkan", "shader {:016x}: module from {} ({} KB)", s.hash, file.string(), bytes.size() >> 10);
        }
    }
    // One entry per binding (a texture's two samplers can share a register).
    std::sort(s.bindings.begin(), s.bindings.end(), [](auto& a, auto& b) { return a.binding < b.binding; });
    s.bindings.erase(std::unique(s.bindings.begin(), s.bindings.end(), [](auto& a, auto& b) { return a.binding == b.binding; }), s.bindings.end());
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = words.size() * 4;
    mi.pCode = words.data();
    if (vkCreateShaderModule(dev_, &mi, nullptr, &s.module) != VK_SUCCESS) {
        LOG_ERROR("Vulkan", "shader {:016x}: the driver refused the module", s.hash);
        return false;
    }
    const VkShaderStageFlags flags = s.stage == shader::Stage::Vertex ? VK_SHADER_STAGE_VERTEX_BIT
                                     : s.stage == shader::Stage::Compute ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
    // Which constant buffers get a dynamic offset: the driver's block (it changes with nearly every draw), then the
    // others in binding order, as far as the budget goes.
    s.dyn_offset.assign(s.bindings.size(), 0);
    if (!s.plain_sets) {
        u32 left = s.stage == shader::Stage::Compute ? dyn_budget_cs_ : dyn_budget_gfx_;
        for (int pass = 0; pass < 2; pass++)
            for (size_t k = 0; k < s.bindings.size() && left; k++)
                if (s.bindings[k].kind == dxbc::SpirvBinding::UniformBuffer && !s.dyn_offset[k] && (pass == 1 || s.bindings[k].reg == kDriverCb)) {
                    s.dyn_offset[k] = 1;
                    left--;
                }
    }
    std::vector<VkDescriptorSetLayoutBinding> lb;
    for (size_t k = 0; k < s.bindings.size(); k++) {
        const auto& b = s.bindings[k];
        VkDescriptorSetLayoutBinding l{};
        l.binding = b.binding;
        l.descriptorCount = 1;
        l.stageFlags = flags;
        switch (b.kind) {
        case dxbc::SpirvBinding::UniformBuffer:
            l.descriptorType = s.dyn_offset[k] ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            break;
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
    if (s.stage == shader::Stage::Compute) {
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &s.layout;
        vkCreatePipelineLayout(dev_, &pli, nullptr, &s.pipeline_layout);
        // (prepared ahead of use: behind everything a draw or dispatch is waiting for)
        QueueComputePipeline(s, ahead_now_ ? std::max<u64>(words.size() * 4, kHeavyBuild) : words.size() * 4);
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (shaders_.size() <= 20 || shaders_.size() % 100 == 0 || ms > 200 || (s.stage == shader::Stage::Compute && words.size() * 4 >= kHeavyBuild))
        LOG_INFO("Vulkan", "shader {:016x} ({}): {} KB of HLSL -> {} KB of SPIR-V in {:.1f} ms{} ({} shaders so far)", s.hash, stage_name,
                 hlsl.size() >> 10, (words.size() * 4) >> 10, ms, stored ? " (kept from an earlier run)" : ahead ? " (generated ahead of use)" : "", shaders_.size());
    return true;
}

void VulkanRenderer::QueueComputePipeline(Shader& s, u64 code_bytes) {
    {
        std::lock_guard lk(refused_mutex_);
        if (refused_.count(s.hash)) {
            s.pipe_state = kFailed;
            return;
        }
    }
    s.pipe_state = kBuilding;
    QueueBuild([this, &s, code_bytes] {
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, s.module, "main", nullptr};
        ci.layout = s.pipeline_layout;
        const auto p0 = std::chrono::steady_clock::now();
        pipelines_built_++;
        const VkResult r = vkCreateComputePipelines(dev_, pipeline_cache_, 1, &ci, nullptr, &s.pipeline);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - p0).count();
        if (r != VK_SUCCESS) {
            s.pipeline = VK_NULL_HANDLE;
            LOG_ERROR("Vulkan", "compute shader {:016x} ({} KB of SPIR-V): no pipeline ({}) after {:.0f} ms: what it computes is missing", s.hash,
                      code_bytes >> 10, int(r), ms);
            s.pipe_state.store(kFailed, std::memory_order_release);
            if (!std::getenv("MUA3_VK_NO_PIPELINE_CACHE")) {
                std::lock_guard lk(refused_mutex_);
                refused_.insert(s.hash);
                std::string text;
                for (u64 h : refused_)
                    text += fmt::format("{:016x}\n", h);
                std::error_code ec;
                fs::create_directories(refused_path_.parent_path(), ec);
                common::WriteFile(refused_path_, {reinterpret_cast<const u8*>(text.data()), text.size()});
            }
            return;
        }
        if (ms > 100)
            LOG_INFO("Vulkan", "compute shader {:016x} ({} KB of SPIR-V): pipeline built in {:.0f} ms", s.hash, code_bytes >> 10, ms);
        s.pipe_state.store(kReady, std::memory_order_release);
    }, code_bytes);
}

// A compute base program is only compiled when a dispatch runs it as it is.
void VulkanRenderer::EnsureCompiled(Shader& s) {
    if (s.compiled)
        return;
    s.compiled = true;
    if (s.stage == shader::Stage::Compute)
        AheadNoteVariant(s.hash, 0, 0, 0, 0, 0, nullptr, false);
    if (auto it = shader_hlsl_.find(s.hash); it != shader_hlsl_.end())
        s.ok = Compile(s, it->second);
    else
        s.ok = false;
}

shader::TranslateResult VulkanRenderer::TranslateProgram(shader::Stage stage, const u8* code, size_t size, shader::TranslateOptions o) {
    shader::TranslateResult info = shader::Translate(stage, code, size, o);
    if (info.ok && info.uses_loop && stage != shader::Stage::Compute) { // (no implicit derivatives inside loops)
        o.force_lod0 = true;
        info = shader::Translate(stage, code, size, o);
    }
    return info;
}

VulkanRenderer::Shader* VulkanRenderer::BuildShader(shader::Stage stage, const u8* code, size_t size, const shader::TranslateOptions* opt) {
    // (the hash the Direct3D renderer's ShaderCache gives the same program: debug switches, HUD options and dumps
    // name programs by it)
    u64 hash = Hash64(code, size) ^ (u64(stage) << 60);
    if (opt && stage == shader::Stage::Compute) { // the launch shape is compiled into compute shaders
        const u32 shape[4] = {opt->block[0], opt->block[1], opt->block[2], opt->shared_bytes};
        hash ^= Hash64(shape, sizeof(shape)) * 0x9E3779B97F4A7C15ull;
    }
    auto& slot = shaders_[hash];
    if (slot)
        return slot.get();
    slot = std::make_unique<Shader>();
    Shader& s = *slot;
    s.hash = hash;
    s.stage = stage;
    shader::TranslateOptions o = opt ? *opt : shader::TranslateOptions{};
    AheadNoteBase(stage, code, size, opt, hash);
    if (!AheadTakeBase(hash, s.info))
        s.info = TranslateProgram(stage, code, size, o);
    if (!s.info.ok) {
        LOG_ERROR("Vulkan", "shader {:016x}: translation failed: {}", hash, s.info.error);
        return &s;
    }
    for (auto& u : s.info.unimplemented)
        if (Once("unimpl" + u))
            LOG_WARN("Vulkan", "shader {:016x}: not translated: {}", hash, u);
    std::string hlsl = std::move(s.info.hlsl);
    s.info.hlsl.clear();
    // Debug: shader_override/<hash>.<vs|ps|cs>.hlsl replaces the translated text (the same folder and names as the
    // Direct3D renderer's overrides; MUA3_VK_DUMP writes the texts to start from).
    static const bool overrides = fs::exists("shader_override");
    if (overrides) {
        const fs::path file = fs::path("shader_override") / fmt::format("{:016x}.{}.hlsl", hash, stage == shader::Stage::Vertex ? "vs" : stage == shader::Stage::Compute ? "cs" : "ps");
        std::error_code ec;
        if (fs::exists(file, ec)) {
            const auto text = common::ReadFile(file);
            hlsl.assign(text.begin(), text.end());
            LOG_INFO("Vulkan", "shader {:016x}: text from {}", hash, file.string());
        }
    }
    if (stage == shader::Stage::Compute) {
        s.ok = true;
        s.compiled = false; // (EnsureCompiled: at the first dispatch that runs the base itself)
    } else {
        s.ok = Compile(s, hlsl);
    }
    s.big_text = hlsl.size() >= (512u << 10);
    shader_hlsl_[hash] = std::move(hlsl); // (kept: a variant is this text with other declarations)
    return &s;
}

// A big kernel's body, Run(), is one function of tens of thousands of lines, nested dozens of blocks deep; a phone
// driver's compiler gives up on it. Here every block of `min_lines` lines and more becomes a function of its own
// (inner blocks first, so the pieces stay small), called in its place. The translated code keeps all its state in
// globals, so a piece needs no parameters; a `return` inside one has set return_flag, which the caller checks.
// Blocks with a `break` or `continue` that belongs to a loop outside them stay where they are.
void VulkanRenderer::SplitKernel(std::string& hlsl, u32 min_lines, u64 hash) {
    const size_t run = hlsl.find("\nvoid Run() {\n");
    const size_t end = run == std::string::npos ? run : hlsl.find("\n}\n", run);
    if (end == std::string::npos)
        return;
    const size_t body_at = run + 14;
    std::vector<std::string_view> lines;
    for (size_t at = body_at; at < end + 1;) {
        const size_t nl = hlsl.find('\n', at);
        lines.emplace_back(hlsl.data() + at, nl - at);
        at = nl + 1;
    }
    struct Node {
        std::string_view head, tail;
        bool loop = false, block = false, closed = false;
        std::vector<Node> items; // (a plain line: head only)
    };
    auto trimmed = [](std::string_view l) {
        const size_t a = l.find_first_not_of(' ');
        return a == std::string_view::npos ? std::string_view{} : l.substr(a);
    };
    Node root;
    std::vector<Node*> stack{&root};
    bool sound = true;
    for (size_t i = 0; i < lines.size() && sound; i++) {
        const std::string_view l = lines[i], t = trimmed(l);
        if (t == "return;" && (i == 0 || trimmed(lines[i - 1]) != "return_flag = true;"))
            sound = false; // (a return the caller of a piece could not see)
        const bool closes = !t.empty() && t[0] == '}', opens = !t.empty() && t.back() == '{';
        if (closes) {
            if (stack.size() < 2) {
                sound = false;
                break;
            }
            if (!opens)
                stack.back()->tail = l, stack.back()->closed = true;
            stack.pop_back();
        }
        if (opens) {
            Node n;
            n.head = l, n.block = true;
            n.loop = t.find("for (") != std::string_view::npos || t.rfind("while", 0) == 0 || t.rfind("do", 0) == 0 || t.rfind("switch", 0) == 0;
            stack.back()->items.push_back(std::move(n));
            Node* added = &stack.back()->items.back();
            stack.push_back(added);
        } else if (!closes) {
            Node n;
            n.head = l;
            stack.back()->items.push_back(std::move(n));
        }
    }
    if (!sound || stack.size() != 1) {
        LOG_WARN("Vulkan", "variant {:016x}: the kernel's body is not in the expected form, left in one piece", hash);
        return;
    }
    std::string pieces;
    u32 count = 0;
    // Returns the block's lines (pieces cut out) and whether it holds a break / continue of a loop outside it.
    std::function<bool(const Node&, std::vector<std::string>&)> gen = [&](const Node& n, std::vector<std::string>& out) {
        bool outer_jump = false;
        for (const Node& it : n.items) {
            if (!it.block) {
                out.emplace_back(it.head);
                const std::string_view t = trimmed(it.head);
                outer_jump |= t == "break;" || t == "continue;" || t.find(" break; }") != std::string_view::npos || t.find(" continue; }") != std::string_view::npos;
                continue;
            }
            std::vector<std::string> inner;
            const bool jumps = gen(it, inner);
            if (!it.loop)
                outer_jump |= jumps;
            out.emplace_back(it.head);
            if (inner.size() >= min_lines && !jumps) {
                const std::string name = fmt::format("KPart{}", count++);
                pieces += "void " + name + "() {\n";
                for (auto& l : inner)
                    pieces += l, pieces += '\n';
                pieces += "}\n";
                const std::string indent(it.head.find_first_not_of(' ') + 4, ' ');
                out.push_back(indent + name + "();");
                out.push_back(indent + "if (return_flag) return;");
            } else {
                for (auto& l : inner)
                    out.push_back(std::move(l));
            }
            if (it.closed)
                out.emplace_back(it.tail);
        }
        return outer_jump;
    };
    std::vector<std::string> main_lines;
    gen(root, main_lines);
    if (!count)
        return;
    std::string body;
    for (auto& l : main_lines)
        body += l, body += '\n';
    LOG_INFO("Vulkan", "variant {:016x}: the kernel's body ({} lines) cut into {} functions; {} lines stay in Run", hash, lines.size(), count,
             main_lines.size());
    hlsl.replace(body_at, end + 1 - body_at, body);
    hlsl.insert(run + 1, pieces);
}

// A variant's name: the base program's hash and everything that changes its text.
u64 VulkanRenderer::VariantHash(u64 base_hash, u64 attr_kinds, u32 tex_uint, u32 tex_sint, u32 gmem_windows, u32 fixed_swizzle, const u32* swizzles,
                                bool no_alpha_test, u32 split) {
    u64 vh = base_hash ^ ((attr_kinds + 1) * 0xC2B2AE3D27D4EB4Full);
    vh = (vh ^ tex_uint) * 0x9E3779B97F4A7C15ull;
    vh = (vh ^ tex_sint) * 0xBF58476D1CE4E5B9ull;
    if (gmem_windows)
        vh = (vh ^ (0x474D454D00000000ull | gmem_windows)) * 0xBF58476D1CE4E5B9ull;
    for (u32 t = 0; t < 32; t++)
        if ((fixed_swizzle >> t) & 1)
            vh = (vh ^ (0x5357000000000000ull | (u64(t) << 32) | swizzles[t])) * 0x9E3779B97F4A7C15ull;
    if (no_alpha_test)
        vh = (vh ^ 0x4E4F415400000001ull) * 0xC2B2AE3D27D4EB4Full;
    if (split)
        vh = (vh ^ (0x53504C0000000000ull | split)) * 0xC2B2AE3D27D4EB4Full;
    return vh;
}

// A variant's text, made from its base program's (GetVariant says what each change is for). Also run by the
// threads that prepare programs ahead of use (`quiet`: nothing that only the renderer's thread may touch).
void VulkanRenderer::VariantText(std::string& hlsl, shader::Stage stage, u32 attrib_in_mask, u64 vh, u64 attr_kinds, u32 tex_uint, u32 tex_sint,
                                 u32 gmem_windows, u32 fixed_swizzle, const u32* swizzles, bool no_alpha_test, u32 split, bool quiet) {
    // (only inside the input struct and what follows it: the output struct before it has members of the same names)
    const size_t vsin = stage == shader::Stage::Vertex ? hlsl.find("struct VSIn {") : std::string::npos;
    auto replace_in = [&](const std::string& from, const std::string& to) {
        const size_t at = hlsl.find(from, vsin);
        if (at != std::string::npos)
            hlsl.replace(at, from.size(), to);
    };
    bool snorm10 = false;
    for (u32 i = 0; i < 21 && vsin != std::string::npos; i++) {
        const u32 kind = (attr_kinds >> (i * 3)) & 7;
        if (!kind || !(attrib_in_mask & (1u << i)))
            continue;
        const bool is_signed = kind == 2 || kind == 4;
        replace_in(fmt::format("    float4 a{} : ATTR{};", i, i), fmt::format("    {} a{} : ATTR{};", is_signed ? "int4" : "uint4", i, i));
        if (kind == 3 || kind == 4)
            replace_in(fmt::format("    vin{} = asuint(input.a{});", i, i), fmt::format("    vin{} = asuint(float4(input.a{}));", i, i));
        if (kind == 5) {
            replace_in(fmt::format("    vin{} = asuint(input.a{});", i, i), fmt::format("    vin{} = asuint(Snorm1010102(input.a{}));", i, i));
            snorm10 = true;
        }
    }
    if (snorm10)
        hlsl.insert(vsin, "float4 Snorm1010102(uint4 v) {\n"
                          "    const int4 s = int4(v << uint4(22u, 22u, 22u, 30u)) >> int4(22, 22, 22, 30);\n"
                          "    return max(float4(s) / float4(511.0f, 511.0f, 511.0f, 1.0f), -1.0f);\n}\n");
    // The alpha test is in every pixel shader as a `discard` behind a run-time switch. A shader that can discard gets
    // its depth and stencil tests after shading from some drivers (a phone's above all): every pixel of a full-screen
    // lighting draw is then shaded before the stencil test throws most of them away. Draws without the alpha test
    // (nearly all) use a variant without those lines; what the game's own code discards stays.
    if (no_alpha_test) {
        static const std::string head = "    if (drv_misc.w != 0u) { float ref = asfloat(drv_misc.z);", tail = "if (!at_pass) discard; }\n";
        const size_t a = hlsl.find(head);
        const size_t b = a == std::string::npos ? a : hlsl.find(tail, a);
        if (b != std::string::npos)
            hlsl.erase(a, b + tail.size() - a);
    }
    // Integer textures: typed declarations, and loads reinterpreted so the shader sees the raw integer bits.
    for (u32 t = 0; t < 32; t++) {
        if (!((tex_uint | tex_sint) & (1u << t)))
            continue;
        const std::string elem = (tex_sint >> t) & 1 ? "int4" : "uint4";
        const std::string reg = fmt::format("<float4> tex{} : register(t{});", t, t);
        const size_t d = hlsl.find(reg);
        if (d == std::string::npos)
            continue;
        hlsl.replace(d, reg.size(), fmt::format("<{}> tex{} : register(t{});", elem, t, t));
        const std::string call = fmt::format("tex{}.Load(", t);
        for (size_t at = 0; (at = hlsl.find(call, at)) != std::string::npos;) {
            if (at > 0 && (std::isalnum(u8(hlsl[at - 1])) || hlsl[at - 1] == '_')) {
                at += call.size();
                continue;
            }
            size_t q = at + call.size();
            for (int depth = 1; q < hlsl.size() && depth; q++)
                depth += hlsl[q] == '(' ? 1 : hlsl[q] == ')' ? -1 : 0;
            hlsl.insert(q, ")");
            hlsl.insert(at, "asfloat(");
            at = q + 9;
        }
    }
    // A big compute kernel reads its table buffers thousands of times, each read through the component-order helper
    // (inlined by a driver's compiler: a large part of the kernel). The variant has the bound buffers' orders
    // written out instead: one line per buffer.
    for (u32 t = 0; t < 32; t++) {
        if (!((fixed_swizzle >> t) & 1))
            continue;
        const std::string tail = fmt::format(", tex_swizzle[{}].x)", t);
        const std::string fixed = fmt::format("FixedSwizzle{}", t);
        static const std::string name = "ApplySwizzle";
        size_t count = 0;
        for (size_t at = 0; (at = hlsl.find(tail, at)) != std::string::npos;) {
            size_t open = at;
            for (int depth = 1; open > 0 && depth;) {
                open--;
                depth += hlsl[open] == ')' ? 1 : hlsl[open] == '(' ? -1 : 0;
            }
            if (open < name.size() || hlsl.compare(open - name.size(), name.size(), name) != 0) {
                at += tail.size();
                continue;
            }
            hlsl.replace(at, tail.size(), ")");
            hlsl.replace(open - name.size(), name.size(), fixed);
            at += fixed.size() - name.size();
            count++;
        }
        const size_t def = hlsl.find("float4 ApplySwizzle(float4 v, uint s) {");
        if (!count || def == std::string::npos)
            continue;
        static const char* const part[8] = {"0.0f", "0.0f", "v.x", "v.y", "v.z", "v.w", "1.0f", "1.0f"};
        const u32 sw = swizzles[t];
        hlsl.insert(def, fmt::format("float4 {}(float4 v) {{ return float4({}, {}, {}, {}); }}\n", fixed, part[sw & 7], part[(sw >> 3) & 7],
                                     part[(sw >> 6) & 7], part[(sw >> 9) & 7]));
    }
    // Compute: the global memory helpers over the first `gmem_windows` windows only (the rest are never bound for
    // this dispatch). Only inside the helpers: the program's own code may hold switches too.
    if (gmem_windows) {
        const std::string loop = fmt::format("[unroll] for (uint i = 0u; i < {}u; i++) {{", shader::kGmemWindows);
        const size_t first = hlsl.find("uint GmemWindow(uint lo, uint hi, out uint off) {");
        const size_t atomic = hlsl.find("uint GmemAtomic(uint op, uint lo, uint hi, uint v) {");
        const size_t last = atomic == std::string::npos ? atomic : hlsl.find("\n}\n", atomic);
        const size_t lp = first == std::string::npos ? first : hlsl.find(loop, first);
        if (lp != std::string::npos && last != std::string::npos && lp < last) {
            std::string helpers = hlsl.substr(first, last + 3 - first), out;
            helpers.replace(helpers.find(loop), loop.size(), fmt::format("[unroll] for (uint i = 0u; i < {}u; i++) {{", gmem_windows));
            bool skip = false;
            for (size_t at = 0; at < helpers.size();) {
                size_t nl = helpers.find('\n', at);
                nl = nl == std::string::npos ? helpers.size() : nl + 1;
                const std::string line = helpers.substr(at, nl - at);
                u32 window = 0;
                if (line.rfind("    case ", 0) == 0 && std::sscanf(line.c_str(), "    case %uu:", &window) == 1)
                    skip = window >= gmem_windows;
                else if (line.rfind("    default:", 0) == 0 || line.rfind("    }", 0) == 0)
                    skip = false;
                if (!skip)
                    out += line;
                at = nl;
            }
            hlsl.replace(first, last + 3 - first, out);
        } else if (!quiet && Once("gmemhelpers")) {
            LOG_WARN("Vulkan", "variant {:016x}: global memory helpers not found, all windows kept", vh);
        }
    }
    if (split)
        SplitKernel(hlsl, split, vh);
}

// Integer vertex attributes and integer textures need integer-typed declarations in the shader (a float4
// declaration would receive converted values): the same text with those declarations changed, as the Direct3D
// renderer's ShaderCache::GetVariant makes it.
VulkanRenderer::Shader* VulkanRenderer::GetVariant(Shader* base, u64 attr_kinds, u32 tex_uint, u32 tex_sint, u32 gmem_windows, u32 fixed_swizzle,
                                                   const u32* swizzles, bool no_alpha_test) {
    if (!base || !base->ok)
        return base;
    if (base->stage != shader::Stage::Compute || gmem_windows >= shader::kGmemWindows)
        gmem_windows = 0;
    if (base->stage != shader::Stage::Compute || !base->big_text || !swizzles)
        fixed_swizzle = 0;
    if (base->stage != shader::Stage::Fragment || !strip_alpha_test_)
        no_alpha_test = false;
    if (!attr_kinds && !tex_uint && !tex_sint && !gmem_windows && !fixed_swizzle && !no_alpha_test) {
        EnsureCompiled(*base);
        return base;
    }
    const u32 split = base->big_text ? split_lines_ : 0;
    const u64 vh = VariantHash(base->hash, attr_kinds, tex_uint, tex_sint, gmem_windows, fixed_swizzle, swizzles, no_alpha_test, split);
    auto& slot = shaders_[vh];
    if (slot)
        return slot.get();
    slot = std::make_unique<Shader>();
    Shader& s = *slot;
    s.hash = vh;
    s.stage = base->stage;
    s.info = base->info;
    s.tex_uint = tex_uint, s.tex_sint = tex_sint;
    AheadNoteVariant(base->hash, attr_kinds, tex_uint, tex_sint, gmem_windows, fixed_swizzle, swizzles, no_alpha_test);
    auto it = shader_hlsl_.find(base->hash);
    if (it == shader_hlsl_.end())
        return &s;
    std::string hlsl = it->second;
    VariantText(hlsl, base->stage, s.info.attrib_in_mask, vh, attr_kinds, tex_uint, tex_sint, gmem_windows, fixed_swizzle, swizzles, no_alpha_test, split,
                false);
    s.ok = Compile(s, std::move(hlsl));
    if (shaders_.size() % 50 == 0 || !s.ok || fixed_swizzle)
        LOG_INFO("Vulkan", "variant {:016x} of {:016x} (attribute kinds {:#x}, textures uint {:#x} sint {:#x}){}", vh, base->hash, attr_kinds, tex_uint,
                 tex_sint, s.ok ? "" : ": failed");
    return &s;
}

VulkanRenderer::Shader* VulkanRenderer::LoadShader(shader::Stage stage, u64 addr, const DrawState& m) {
    const u64 key = addr ^ (u64(stage) << 60);
    if (auto it = shader_by_addr_.find(key); it != shader_by_addr_.end())
        return it->second;
    std::vector<u8> buf(0x10000);
    size_t got = G().ReadGpuPartial(addr, buf.data(), buf.size());
    if (got < 0x60)
        return nullptr;
    got = WatchCode(addr, shader::ProgramSize(buf.data(), got));
    shader::TranslateOptions opt;
    std::vector<u8> c1;
    if (shader::UsesBrx(buf.data(), got)) { // jump tables are in the stage's constant buffer 1
        const ConstBufferBinding& b = m.cb[stage == shader::Stage::Vertex ? kCbVertex : kCbFragment][1];
        if (b.enabled && b.size) {
            c1.resize(std::min<u32>(b.size, 0x10000));
            G().ReadGpuPartial(b.address, c1.data(), c1.size());
            opt.cbuf1 = c1.data();
            opt.cbuf1_size = u32(c1.size());
        }
    }
    Shader* s = BuildShader(stage, buf.data(), got, opt.cbuf1 ? &opt : nullptr);
    shader_by_addr_[key] = s;
    return s;
}

void VulkanRenderer::ReadStageTextures(const Shader& s, const ConstBufferBinding* cb, u64 tic_base, StageTextures& out) {
    const ConstBufferBinding& hb = cb[kTextureHandleCb];
    for (auto& t : s.info.textures) {
        if (t.slot >= 32)
            continue;
        out.handle[t.slot] = 0;
        out.have[t.slot] = hb.enabled && G().ReadGpu(hb.address + t.cbuf_offset, &out.handle[t.slot], 4) &&
                           G().ReadGpu(tic_base + u64(out.handle[t.slot] & 0xFFFFF) * 32, out.tic[t.slot], 32);
    }
}

void VulkanRenderer::IntegerTextures(const Shader& s, const StageTextures& st, u32& tex_uint, u32& tex_sint) {
    tex_uint = tex_sint = 0;
    for (auto& t : s.info.textures) {
        if (t.slot >= 32 || !st.have[t.slot])
            continue;
        const Tic tic{st.tic[t.slot]};
        if (t.dim == shader::TexDim::Tex2D && !t.array && FindSurfaceByGpu(tic.Address()))
            continue; // render targets are float / normalised surfaces (served only to plain 2D uses)
        switch (IntKind(ToVk(TicFormat(tic.Format(), tic.RType(), tic.Srgb()).dxgi))) {
        case 1: tex_uint |= 1u << t.slot; break;
        case 2: tex_sint |= 1u << t.slot; break;
        default: break;
        }
    }
}

// ================================================================ one stage's resources for a draw or dispatch
void VulkanRenderer::PrepareStage(Shader& s, const StageInput& in, u32* drv, StageResources& res, bool& depth_in_place) {
    res.images.assign(s.bindings.size(), VkDescriptorImageInfo{});
    res.texel_views.assign(s.bindings.size(), VK_NULL_HANDLE);
    const StageTextures& st = *in.textures;
    for (size_t k = 0; k < s.bindings.size(); k++) {
        const auto& b = s.bindings[k];
        if (b.kind != dxbc::SpirvBinding::Texture && b.kind != dxbc::SpirvBinding::Sampler && b.kind != dxbc::SpirvBinding::TexelBuffer)
            continue;
        const shader::TextureUse* use = nullptr;
        for (auto& t : s.info.textures)
            if ((b.kind == dxbc::SpirvBinding::Sampler ? t.sampler : t.slot) == b.reg) {
                use = &t;
                if (b.kind != dxbc::SpirvBinding::Sampler || t.shadow)
                    break; // (a shared sampler register: the comparison one if any texture needs it)
            }
        const bool have = use && use->slot < 32 && st.have[use->slot];
        const u32* tic_words = have ? st.tic[use->slot] : nullptr;
        const int declared = b.reg < 32 ? ((s.tex_uint >> b.reg) & 1 ? 1 : (s.tex_sint >> b.reg) & 1 ? 2 : 0) : 0;
        VkDescriptorImageInfo& ii = res.images[k];
        ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (b.kind == dxbc::SpirvBinding::Sampler) {
            ii.sampler = dummy_sampler_;
            if (have) {
                if (const u64 epoch = G().MemEpoch(); sampler_epoch_ != epoch) {
                    sampler_by_entry_.clear();
                    sampler_epoch_ = epoch;
                }
                const u64 entry = in.tsc_base + u64((st.handle[use->slot] >> 20) & 0xFFF) * 32;
                const u64 skey = entry * 2 + (use->shadow ? 1 : 0);
                if (auto it = sampler_by_entry_.find(skey); it != sampler_by_entry_.end()) {
                    ii.sampler = it->second;
                } else {
                    u32 tsc[8]{};
                    if (G().ReadGpu(entry, tsc, 32))
                        ii.sampler = GetSampler(tsc, use->shadow);
                    sampler_by_entry_[skey] = ii.sampler;
                }
            }
            continue;
        }
        u32 swizzle = 0xB1A;
        if (b.kind == dxbc::SpirvBinding::TexelBuffer) {
            VkBufferView view = VK_NULL_HANDLE;
            if (have) {
                const Tic t{tic_words};
                const TexFormatInfo fi = TicFormat(t.Format(), t.RType(), t.Srgb());
                const VkFormat vf = ToVk(fi.dxgi);
                if (vf != VK_FORMAT_UNDEFINED && IntKind(vf) == declared) {
                    static const bool no_resident = std::getenv("MUA3_VK_NO_RESIDENT_VIEWS") != nullptr; // (debug)
                    if (t.HeaderVersion() < 3 && !no_resident) // (linear storage: the resident copy can be viewed as it is)
                        view = ComputeBufferView(t.Address(), u64(t.Width()) * fi.bytes_per_block, vf, fi.bytes_per_block);
                    if (Once(fmt::format("tbpath{:x}{}{}", t.Address(), int(s.stage), view != VK_NULL_HANDLE)))
                        LOG_INFO("Vulkan", "texel buffer {:#x} (format {:#x}, {} wide, stage {}): {}", t.Address(), t.Format(), t.Width(), int(s.stage),
                                 view ? "viewed in a kernel's resident buffer" : "from guest memory");
                    if (!view)
                        if (TexelBuffer* tb = GetTexelBuffer(tic_words); tb && tb->ok)
                            view = tb->view;
                    // (option: no character rings) the lighting pass's table of unlit ground decals, without them
                    if (view && s.stage == shader::Stage::Fragment && hle::hud::Off(hle::hud::kRings) && t.IsBuffer() && t.Format() == 1 &&
                        t.Width() == hle::hud::kDecals * hle::hud::kDecalRows)
                        view = DecalsWithoutRings(t.Address(), view);
                    if (view)
                        swizzle = t.Swizzle();
                }
            }
            res.texel_views[k] = view ? view : DummyBufferView(declared);
        } else {
            ii.imageView = use ? DummyView(use->dim, use->array, declared) : DummyView(shader::TexDim::Tex2D, false, declared);
            if (have) {
                const Tic t{tic_words};
                Surface* surf = use->dim == shader::TexDim::Tex2D && !use->array ? FindSurfaceByGpu(t.Address()) : nullptr;
                if (surf) { // a render target sampled as a texture
                    bool in_place = false;
                    if (VkImageView v = SurfaceView(*surf, t.Width(), t.Height(), in_place)) {
                        ii.imageView = v;
                        swizzle = surf->depth ? 0xB1A : t.Swizzle(); // (depth samples come back in .x)
                        if (b.reg < 32)
                            drv[kDrvSwizzle + b.reg * 4 + 1] = surf->scale3; // (texel fetches scale their coordinates)
                        ii.imageLayout = view_layout_;
                        if (in_place)
                            depth_in_place = true;
                    }
                } else if (Texture* tex = GetTexture(tic_words, *use); tex && tex->ok) {
                    ii.imageView = tex->img.view;
                    swizzle = t.Swizzle();
                }
            }
        }
        if (b.reg < 32)
            drv[kDrvSwizzle + b.reg * 4] = swizzle;
        if (trace_draw_ && have) {
            const Tic t{tic_words};
            const char* from = b.kind == dxbc::SpirvBinding::TexelBuffer
                                   ? (res.texel_views[k] == DummyBufferView(declared) ? "nothing (zeros)" : "a texel buffer")
                                   : ii.imageView == (use ? DummyView(use->dim, use->array, declared) : VK_NULL_HANDLE) ? "nothing (grey)"
                                   : FindSurfaceByGpu(t.Address()) && use->dim == shader::TexDim::Tex2D && !use->array ? "a render target" : "a texture";
            LOG_INFO("Vulkan", "    {} tex slot {} handle {:#x} addr {:#x} fmt {:#x} type {} {}x{}x{} w0 {:#x} swz {:#x} srgb {} mips {} ver {} dim {}{} int {}: {}",
                     s.stage == shader::Stage::Vertex ? "VS" : s.stage == shader::Stage::Compute ? "CS" : "PS", b.reg, st.handle[use->slot], t.Address(),
                     t.Format(), t.Type(), t.Width(), t.Height(), t.Depth(), tic_words[0], swizzle, t.Srgb(), t.MaxMip(), t.HeaderVersion(),
                     int(use->dim), use->array ? " array" : "", declared, from);
        }
    }
}

VkDescriptorSet VulkanRenderer::BindStage(Shader& s, const StageInput& in, const u32* drv, StageResources& res) {
    if (s.bindings.empty())
        return VK_NULL_HANDLE;
    Frame& f = Cur();
    VkDescriptorSet set = VK_NULL_HANDLE; // (filled in below, once it is known that no equal set exists)
    const u64 align = std::max<u64>(256, std::max(limits_.minUniformBufferOffsetAlignment, limits_.minStorageBufferOffsetAlignment));
    static thread_local std::vector<VkDescriptorBufferInfo> buffers;
    static thread_local std::vector<VkWriteDescriptorSet> writes;
    buffers.assign(s.bindings.size(), VkDescriptorBufferInfo{});
    writes.clear();
    res.dyn_count = 0;
    std::chrono::steady_clock::time_point bt0;
    if (draw_prof_)
        bt0 = std::chrono::steady_clock::now();
    auto bpart = [&](u32 i) {
        if (!draw_prof_)
            return;
        const auto now = std::chrono::steady_clock::now();
        prof_.bind[i] += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - bt0).count());
        bt0 = now;
    };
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
        const ConstBufferBinding& b = in.cb[i];
        if (!b.enabled || !b.size)
            return u;
        const bool dyn = (s.info.cbuf_dyn_mask >> i) & 1;
        const u32 need = dyn ? 65536u : s.info.cbuf_rows[i] * 16u;
        const u32 size = u32(common::AlignUp(std::max(std::min({b.size, 65536u, need}), 16u), 16));
        // The same guest buffer as an earlier upload of this frame, and nothing a submit reads has changed since (the
        // memory epoch): that copy serves without looking at the bytes. (Not for the host's own driver buffers, which
        // are written between draws without an epoch change.)
        const u64 epoch = G().MemEpoch();
        const bool by_address = b.address < Gpu::kHostBase;
        const u64 akey = (b.address * 0x9E3779B97F4A7C15ull) ^ size;
        if (by_address)
            if (auto it = cb_by_address_.find(akey); it != cb_by_address_.end() && it->second.epoch == epoch && it->second.size == size) {
                u.offset = it->second.offset, u.size = size;
                cb_hits_++;
                return u;
            }
        auto sub = [&](u32 i, std::chrono::steady_clock::time_point& t) {
            if (!draw_prof_)
                return;
            const auto now = std::chrono::steady_clock::now();
            prof_.bind[i] += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - t).count());
            t = now;
        };
        std::chrono::steady_clock::time_point st;
        if (draw_prof_)
            st = std::chrono::steady_clock::now();
        SyncGuest(b.address, size, "a constant buffer");
        const u32 avail = std::min(size, b.size);
        static thread_local std::vector<u8> tmp;
        const u8* src = G().GpuPtr(b.address, avail);
        if (!src) {
            tmp.assign(avail, 0);
            G().ReadGpuPartial(b.address, tmp.data(), avail);
            src = tmp.data();
        }
        sub(3, st);
        // The same bytes as an earlier upload of this frame: that copy serves (most draws share their constants).
        const u64 key = FrameHash(src, avail) ^ (u64(size) * 0x9E3779B97F4A7C15ull);
        sub(4, st);
        prof_.bind[6] += avail;
        if (auto it = cb_cache_.find(key); it != cb_cache_.end() && it->second.second == size) {
            prof_.bind[7]++;
            u.offset = it->second.first, u.size = size;
            if (by_address)
                cb_by_address_[akey] = {it->second.first, size, epoch};
            cb_hits_++;
            return u;
        }
        u64 off;
        if (!Alloc(f.uniform, size, align, off)) {
            if (Once("uniformfull"))
                LOG_WARN("Vulkan", "the constants of a frame did not fit in {} MB: some draws read zeros", f.uniform.size >> 20);
            return u;
        }
        std::memcpy(f.uniform.map + off, src, avail);
        if (avail < size)
            std::memset(f.uniform.map + off + avail, 0, size - avail);
        cb_cache_[key] = {off, size};
        if (by_address)
            cb_by_address_[akey] = {off, size, epoch};
        cb_misses_++;
        sub(5, st);
        prof_.bind[8] += size;
        u.offset = off, u.size = size;
        return u;
    };
    for (size_t k = 0; k < s.bindings.size(); k++) {
        const auto& b = s.bindings[k];
        VkDescriptorBufferInfo& bi = buffers[k];
        bi.buffer = zero_buffer_.buffer;
        bi.range = 65536;
        switch (b.kind) {
        case dxbc::SpirvBinding::UniformBuffer:
            if (b.reg == kDriverCb) {
                // (the block of the draw's other stage, and of most draws around it, is the one uploaded last)
                if (last_drv_valid_ && std::memcmp(drv, last_drv_, kDriverBytes) == 0) {
                    bi = {f.uniform.buffer, last_drv_offset_, kDriverBytes};
                } else {
                    const u64 key = FrameHash(drv, kDriverBytes) ^ 0x44525621ull;
                    u64 off;
                    bool have = false;
                    if (auto it = cb_cache_.find(key); it != cb_cache_.end() && it->second.second == kDriverBytes) {
                        off = it->second.first;
                        have = true;
                    } else if (Alloc(f.uniform, kDriverBytes, align, off)) {
                        std::memcpy(f.uniform.map + off, drv, kDriverBytes);
                        cb_cache_[key] = {off, kDriverBytes};
                        have = true;
                    }
                    if (have) {
                        bi = {f.uniform.buffer, off, kDriverBytes};
                        std::memcpy(last_drv_, drv, kDriverBytes);
                        last_drv_offset_ = off;
                        last_drv_valid_ = true;
                    }
                }
            } else if (b.reg < 18) {
                if (const Uploaded& u = upload_cb(b.reg); u.size)
                    bi = {f.uniform.buffer, u.offset, u.size};
            }
            if (s.dyn_offset[k] && res.dyn_count < 32) {
                // (the set says which buffer and how many bytes; where they start goes with the bind call)
                res.dyn_offsets[res.dyn_count++] = u32(bi.offset);
                bi.offset = 0;
                writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &bi,
                                  nullptr});
            } else {
                writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bi, nullptr});
            }
            break;
        case dxbc::SpirvBinding::ReadBuffer:
            if (b.reg >= 32 && b.reg < 50)
                if (const Uploaded& u = upload_cb(b.reg - 32); u.size)
                    bi = {f.uniform.buffer, u.offset, u.size};
            writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi, nullptr});
            break;
        case dxbc::SpirvBinding::WriteBuffer:
            bi = {scratch_buffer_.buffer, 0, VK_WHOLE_SIZE};
            if (b.reg < shader::kGmemWindows && in.uav[b.reg])
                bi = {in.uav[b.reg], 0, in.uav_size[b.reg] ? in.uav_size[b.reg] : VK_WHOLE_SIZE};
            writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi, nullptr});
            break;
        case dxbc::SpirvBinding::TexelBuffer:
            writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, nullptr, nullptr,
                              &res.texel_views[k]});
            break;
        case dxbc::SpirvBinding::Sampler:
            writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &res.images[k], nullptr, nullptr});
            break;
        case dxbc::SpirvBinding::Texture:
            writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, b.binding, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &res.images[k], nullptr, nullptr});
            break;
        }
    }
    bpart(0);
    // A set holding exactly this was written earlier in the frame: use it again.
    u64 key = u64(reinterpret_cast<uintptr_t>(s.layout)) * 0x9E3779B97F4A7C15ull;
    for (size_t k = 0; k < s.bindings.size(); k++) {
        const auto kind = s.bindings[k].kind;
        u64 h;
        if (kind == dxbc::SpirvBinding::Texture || kind == dxbc::SpirvBinding::Sampler)
            h = Hash64(&res.images[k], sizeof(res.images[k]));
        else if (kind == dxbc::SpirvBinding::TexelBuffer)
            h = Hash64(&res.texel_views[k], sizeof(res.texel_views[k]));
        else
            h = Hash64(&buffers[k], sizeof(buffers[k]));
        key = (key ^ h) * 0xBF58476D1CE4E5B9ull;
        key ^= key >> 31;
    }
    if (auto it = set_cache_.find(key); it != set_cache_.end()) {
        set_hits_++;
        bpart(1);
        return it->second;
    }
    bpart(1);
    set = AllocSet(s.layout);
    if (!set)
        return VK_NULL_HANDLE;
    for (auto& w : writes)
        w.dstSet = set;
    vkUpdateDescriptorSets(dev_, u32(writes.size()), writes.data(), 0, nullptr);
    set_cache_[key] = set;
    set_misses_++;
    bpart(2);
    return set;
}

// ================================================================ pipelines
// Starts a pipeline's build on a worker thread (`p`: its fresh entry in pipelines_).
void VulkanRenderer::StartPipeline(Pipeline& p, Shader* vs, Shader* ps, const PipelineKey& key, const std::vector<VkVertexInputBindingDescription>& vb,
                                   const std::vector<VkVertexInputAttributeDescription>& va, VkPrimitiveTopology topology, bool restart, u32 color_count,
                                   VkFormat depth_format) {
    const VkDescriptorSetLayout sets[2] = {vs->layout ? vs->layout : empty_layout_, ps && ps->layout ? ps->layout : empty_layout_};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 2;
    pli.pSetLayouts = sets;
    vkCreatePipelineLayout(dev_, &pli, nullptr, &p.layout);
    // Everything the worker needs, by value: the draw state moves on while it builds.
    const VkShaderModule vs_module = vs->module, ps_module = ps ? ps->module : VK_NULL_HANDLE;
    const size_t number = pipelines_.size();
    QueueBuild([this, &p, key, vs_module, ps_module, vb, va, topology, restart, color_count, depth_format, number] {
        const auto t0 = std::chrono::steady_clock::now();
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs_module, "main", nullptr};
        if (ps_module)
            stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ps_module, "main", nullptr};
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
            const auto& b = key.blend[i];
            att[i].colorWriteMask = b.mask & 0xF;
            att[i].blendEnable = b.enable && !IntKind(key.formats[i]);
            att[i].colorBlendOp = BlendOp(b.eq_rgb);
            att[i].alphaBlendOp = BlendOp(b.eq_a);
            att[i].srcColorBlendFactor = BlendFactor(b.src_rgb, false);
            att[i].dstColorBlendFactor = BlendFactor(b.dst_rgb, false);
            att[i].srcAlphaBlendFactor = BlendFactor(b.src_a, true);
            att[i].dstAlphaBlendFactor = BlendFactor(b.dst_a, true);
        }
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = color_count;
        cb.pAttachments = att;
        // (the last one only where the driver can switch the depth bias per draw; elsewhere the bias is always on
        // and a draw without one sets it to zero, which gives the same depths)
        const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                      VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                      VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
                                      VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
                                      VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE};
        if (!display_.DepthBiasSwitch())
            rs.depthBiasEnable = VK_TRUE;
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = u32(std::size(dyn)) - (display_.DepthBiasSwitch() ? 0 : 1);
        dy.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = color_count;
        ri.pColorAttachmentFormats = key.formats;
        ri.depthAttachmentFormat = depth_format;
        ri.stencilAttachmentFormat = depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT || depth_format == VK_FORMAT_D24_UNORM_S8_UINT ? depth_format
                                                                                                                               : VK_FORMAT_UNDEFINED;
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &ri;
        gi.stageCount = ps_module ? 2 : 1;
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
        pipelines_built_++;
        const VkResult r = vkCreateGraphicsPipelines(dev_, pipeline_cache_, 1, &gi, nullptr, &p.pipeline);
        const double msec = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (r != VK_SUCCESS) {
            p.pipeline = VK_NULL_HANDLE;
            LOG_ERROR("Vulkan", "pipeline for shaders {:016x} / {:016x} failed ({})", key.vs, key.ps, int(r));
            p.state.store(kFailed, std::memory_order_release);
            return;
        }
        if (number <= 20 || number % 100 == 0 || msec > 100)
            LOG_INFO("Vulkan", "pipeline {} built in {:.1f} ms (shaders {:016x} / {:016x})", number, msec, key.vs, key.ps);
        p.state.store(kReady, std::memory_order_release);
    });
}

VulkanRenderer::Pipeline* VulkanRenderer::GetPipeline(Shader* vs, Shader* ps, const DrawState& m, VkPrimitiveTopology topology, bool restart,
                                                      u64 vertex_key, const std::vector<VkVertexInputBindingDescription>& vb,
                                                      const std::vector<VkVertexInputAttributeDescription>& va, u32 color_count,
                                                      const VkFormat* color_formats, VkFormat depth_format) {
    // What is baked into a pipeline: shaders, vertex layout, topology class, blending and the target formats.
    // The rest (depth, stencil, culling, bias, viewport) is dynamic state.
    PipelineKey key{};
    key.vs = vs->hash, key.ps = ps ? ps->hash : 0, key.vertex = vertex_key;
    key.topology = u32(topology) | (restart ? 0x100 : 0);
    key.color_count = color_count;
    for (u32 i = 0; i < color_count; i++) {
        const u32 k = display_.Features().independentBlend ? i : 0;
        key.formats[i] = color_formats[i];
        key.blend[i] = {m.blend_enable[k], m.color_mask[k], m.blend[k].eq_rgb, m.blend[k].src_rgb, m.blend[k].dst_rgb,
                        m.blend[k].eq_a,   m.blend[k].src_a, m.blend[k].dst_a};
        if (!m.blend_enable[k])
            key.blend[i] = {0, m.color_mask[k]};
    }
    key.formats[8] = depth_format;
    const u64 h = ContentHash(&key, sizeof(key));
    auto [it, fresh] = pipelines_.try_emplace(h);
    Pipeline& p = it->second;
    if (!fresh) {
        if (AwaitBuild(p.state))
            return &p;
        if (p.state.load(std::memory_order_acquire) == kBuilding)
            waiting_draws_++;
        return nullptr;
    }
    AheadNotePipeline(h, vs, ps, key, vb, va, topology, restart, color_count, depth_format);
    StartPipeline(p, vs, ps, key, vb, va, topology, restart, color_count, depth_format);
    if (AwaitBuild(p.state))
        return &p;
    if (p.state.load(std::memory_order_acquire) == kBuilding)
        waiting_draws_++;
    return nullptr;
}

// ================================================================ draw
void VulkanRenderer::Draw() {
    const ProfScope prof(prof_.draw);
    // (MUA3_VK_DRAW_PROF: where a draw's time goes, by section; two clock reads per section, so only when asked)
    std::chrono::steady_clock::time_point part_t0;
    if (draw_prof_)
        part_t0 = std::chrono::steady_clock::now();
    auto part = [&](u32 i) {
        if (!draw_prof_)
            return;
        const auto now = std::chrono::steady_clock::now();
        prof_.part[i] += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - part_t0).count());
        part_t0 = now;
    };
    const DrawState& m = G().State();
    DrawCall dr = m.draw;
    auto skip = [&](const char* why) {
        skipped_draws_++;
        if (Once(std::string("skip") + why))
            LOG_WARN("Vulkan", "draws skipped: {}", why);
    };
    if (!m.program[kStageVertex])
        return skip("no vertex program");
    // A geometry program without any emit instruction rasterizes nothing: MUA3 uses one to cull triangles into a list
    // ahead of its real draws. The host writes that list itself.
    if (m.program[kStageGeometry] && !GeometryEmits(m.program[kStageGeometry])) {
        EmulateCullingGs();
        return;
    }
    Shader* const vs_base = LoadShader(shader::Stage::Vertex, m.program[kStageVertex], m);
    Shader* const ps_base = m.program[kStageFragment] ? LoadShader(shader::Stage::Fragment, m.program[kStageFragment], m) : nullptr;
    if (!vs_base || !vs_base->ok)
        return skip("vertex shader not usable");
    if (m.program[kStageFragment] && (!ps_base || !ps_base->ok))
        return skip("pixel shader not usable");
    // PC SETTINGS > HUD, co-op outlines off: the outline program's colour (c3[0]) is the player's in co-op, white for
    // the game's own highlights (those stay).
    if (ps_base && ps_base->hash == hle::hud::kOutlinePs && hle::hud::Off(hle::hud::kOutlines)) {
        float c[3] = {1, 1, 1};
        G().ReadGpu(m.cb[kCbFragment][3].address, c, sizeof(c));
        if (c[0] != c[1] || c[1] != c[2])
            return;
    }
    BeginFrame();

    // ---- the variants this draw's attribute formats and integer textures need
    u64 attr_kinds = 0;
    for (u32 i = 0; i < 21; i++) {
        if (!(vs_base->info.attrib_in_mask & (1u << i)))
            continue;
        const u32 f = m.attrib[i], b = f & 0x1F;
        u32 kind = 0;
        const VkFormat vf = AttribFormat(f, kind);
        const bool stream_on = b < 16 && m.streams[b].enabled;
        if ((f & 0x40) || vf == VK_FORMAT_UNDEFINED || !stream_on)
            kind = 0;
        attr_kinds |= u64(kind) << (i * 3);
    }
    static thread_local StageTextures vs_tex, ps_tex;
    ReadStageTextures(*vs_base, m.cb[kCbVertex], m.tic_base, vs_tex);
    u32 tu = 0, ts = 0;
    IntegerTextures(*vs_base, vs_tex, tu, ts);
    Shader* vs = GetVariant(vs_base, attr_kinds, tu, ts);
    trace_draw_ = trace_draws_.load(std::memory_order_relaxed) > 0;
    if (trace_draw_)
        trace_draws_--;
    Shader* ps = ps_base;
    if (ps_base) {
        ReadStageTextures(*ps_base, m.cb[kCbFragment], m.tic_base, ps_tex);
        IntegerTextures(*ps_base, ps_tex, tu, ts);
        ps = GetVariant(ps_base, 0, tu, ts, 0, 0, nullptr, !m.alpha_test);
    }
    if (!vs->ok || (ps && !ps->ok))
        return skip("shader variant not usable");
    Frame& f = Cur();

    part(0);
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
    // The depth the HUD draws into a presented target with follows that target's size.
    if (depth && color[0] && present_vas_.count(color[0]->gpu_va) && hud_depth_vas_.insert(depth->gpu_va).second) {
        LOG_INFO("Vulkan", "HUD depth {:#x} (presented target {:#x})", depth->gpu_va, color[0]->gpu_va);
        depth = GetSurface(m.depth.addr, m.depth.width, m.depth.height, m.depth.format, 0, true);
    }
    if (depth && color[0] && depth->scale3 != color[0]->scale3) {
        if (Once(fmt::format("scalemix{:x}{:x}", color[0]->gpu_va, depth->gpu_va)))
            LOG_WARN("Vulkan", "draw with target {:#x} at scale {} and depth {:#x} at scale {}: depth left out", color[0]->gpu_va, color[0]->scale3,
                     depth->gpu_va, depth->scale3);
        depth = nullptr;
    }
    if (!color_count && !depth)
        return skip("no render target");
    {
        std::array<Surface*, 9> now{};
        for (u32 i = 0; i < color_count; i++)
            now[i] = color[i];
        now[8] = depth;
        if (now != draw_targets_) {
            draw_targets_ = now;
            target_pass_++;
        }
    }

    part(1);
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
    // Indirect arguments (compute output): drawn from the resident copy when there is one (the vertex range is then
    // unknown, so whole vertex buffers are bound); otherwise read, waiting for the GPU to produce them.
    GpuBuf* indirect = nullptr;
    bool indirect_quads = false, whole_vb = false;
    if (dr.indirect_args) {
        if ((!convert || dr.topology == 7) && !dr.indexed)
            indirect = ResidentBuffer(dr.indirect_args, 16);
        if (indirect && dr.topology == 7 && !PrepareQuadIndirect(*indirect, u32(dr.indirect_args - indirect->addr), quad_offset_))
            indirect = nullptr;
        if (indirect) {
            dr.first = 0;
            dr.count = 1;
            whole_vb = true;
            indirect_quads = dr.topology == 7;
        } else {
            u32 a[4]{}; // count, instances, first, base instance
            SyncGuest(dr.indirect_args, sizeof(a), "indirect draw arguments read on the CPU");
            G().ReadGpu(dr.indirect_args, a, sizeof(a));
            if (!a[0] || !a[1])
                return;
            dr.first = a[2];
            dr.count = a[0];
        }
    }
    if (!dr.count)
        return;
    // The source indices (the guest's, or first + i), then the host's list.
    static thread_local std::vector<u32> src, out;
    src.clear(), out.clear();
    u32 min_v = 0, max_v = 0;
    u32 isize = m.index_format == 0 ? 1 : m.index_format == 1 ? 2 : 4;
    static thread_local std::vector<u8> raw_indices;
    GpuBuf* index_gb = nullptr;
    GeomBuf* index_cached = nullptr;
    u64 index_gb_offset = 0;
    const bool strip = dr.topology == 3 || dr.topology == 5;
    if (dr.indexed && !indirect) {
        u64 ia = m.index_addr + u64(dr.first) * isize;
        if (isize == 4 && !cull_src_.empty()) // a culling list (EmulateCullingGs): its source indices
            if (auto cs = cull_src_.find(ia); cs != cull_src_.end() && cs->second.count == dr.count) {
                ia = cs->second.addr;
                isize = cs->second.index_size;
            }
        if (!convert && isize > 1 && !strip)
            if (GpuBuf* gb = ResidentBuffer(ia, u64(dr.count) * isize); gb && (ia - gb->addr) % isize == 0) {
                // compute-written indices: drawn from the resident copy; the vertex range is unknown on the host
                index_gb = gb;
                index_gb_offset = ia - gb->addr;
                whole_vb = true;
            }
        if (!index_gb && !convert)
            if ((index_cached = CachedIndices(ia, dr.count, isize, strip))) {
                min_v = index_cached->min_v;
                max_v = index_cached->max_v;
                if (max_v - min_v > 4000000)
                    return skip("index range too large");
            }
        if (!index_gb && !index_cached) {
            raw_indices.resize(size_t(dr.count) * isize);
            SyncGuest(ia, raw_indices.size(), "indices read on the CPU");
            if (!G().ReadGpu(ia, raw_indices.data(), raw_indices.size()))
                return skip("index data not readable");
            min_v = ~0u;
            const u32 cut = isize == 2 ? 0xFFFFu : 0xFFFFFFFFu;
            src.resize(dr.count);
            for (u32 i = 0; i < dr.count; i++) {
                u32 v = 0;
                std::memcpy(&v, raw_indices.data() + size_t(i) * isize, isize);
                src[i] = v;
                if (isize == 1 || !(strip && v == cut)) // (strips are cut at all-ones indices)
                    min_v = std::min(min_v, v), max_v = std::max(max_v, v);
            }
            if (min_v == ~0u)
                return;
            if (max_v - min_v > 4000000)
                return skip("index range too large");
        }
    } else if (!indirect) {
        min_v = dr.first;
        max_v = dr.first + dr.count - 1;
    }
    auto at = [&](u32 i) { return dr.indexed ? src[i] : dr.first + i; };
    if (convert && !indirect) {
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
    const bool use_indices = !indirect && (dr.indexed || convert);
    const bool restart = dr.indexed && !convert && strip;
    u64 index_offset = 0;
    u32 index_count = dr.count;
    VkBuffer index_buffer = f.vertex.buffer;
    VkIndexType index_type = VK_INDEX_TYPE_UINT16;
    if (index_gb) {
        index_buffer = index_gb->buf.buffer;
        index_offset = index_gb_offset;
        index_type = isize == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    } else if (index_cached) {
        index_buffer = index_cached->buf.buffer;
        index_type = index_cached->index_type;
    } else if (convert && !indirect) {
        index_count = u32(out.size());
        index_type = VK_INDEX_TYPE_UINT32;
        if (!Alloc(f.vertex, out.size() * 4, 4, index_offset))
            return skip("vertex ring full");
        std::memcpy(f.vertex.map + index_offset, out.data(), out.size() * 4);
    } else if (dr.indexed && !indirect) {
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

    part(2);
    // ---- vertex layout and data. Each stream is uploaded from the first vertex the draw uses (indexed draws add
    // -min_v to their indices); streams compute kernels wrote are bound from their resident copy.
    static thread_local std::vector<VkVertexInputBindingDescription> vb;
    static thread_local std::vector<VkVertexInputAttributeDescription> va;
    vb.clear(), va.clear();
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
    // Per-vertex streams come from the geometry cache as whole guest buffers, used with absolute vertex numbers; if
    // any of them is not kept there, all are uploaded per draw from the drawn vertex range instead.
    GeomBuf* cached_vb[16]{};
    GpuBuf* resident_vb[16]{};
    bool cache_vbs = true;
    for (u32 b = 0; b < 16 && cache_vbs; b++) {
        if (!vused[b] || m.streams[b].divisor)
            continue;
        const u64 addr = m.streams[b].addr, limit = m.streams[b].limit;
        if (limit < addr || limit + 1 - addr > (32u << 20))
            cache_vbs = false;
        else if ((resident_vb[b] = ResidentBuffer(addr, 16))) // compute output (skinning, particles): the GPU copy
            ;
        else if (!(cached_vb[b] = CachedVertices(addr, u32(limit + 1 - addr))))
            cache_vbs = false;
    }
    const s32 vertex_offset = whole_vb || cache_vbs ? 0 : -s32(min_v);
    for (u32 b = 0; b < 16; b++) {
        if (!vused[b])
            continue;
        const VertexStreamState& st = m.streams[b];
        vb.push_back({b, st.stride, st.divisor ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
        if (cache_vbs && !st.divisor) {
            if (resident_vb[b]) {
                vbuf[b] = resident_vb[b]->buf.buffer;
                voff[b] = st.addr - resident_vb[b]->addr;
            } else {
                vbuf[b] = cached_vb[b]->buf.buffer;
                voff[b] = 0;
            }
            continue;
        }
        u64 begin, end;
        if (st.divisor) { // (one draw per instance: the buffer starts at this instance's element)
            begin = st.addr + u64(st.stride) * (dr.instance / st.divisor);
            end = std::min<u64>(st.limit + 1, begin + st.stride + 64);
        } else if (whole_vb) {
            begin = st.addr;
            end = st.limit + 1;
        } else {
            begin = st.addr + u64(min_v) * st.stride;
            end = std::min<u64>(st.limit + 1, st.addr + u64(max_v + 1) * st.stride + 64);
        }
        if (end <= begin)
            end = begin + 16;
        const u64 size = std::min<u64>(end - begin, 64ull << 20);
        if (GpuBuf* gb = ResidentBuffer(begin, size)) {
            vbuf[b] = gb->buf.buffer;
            voff[b] = begin - gb->addr;
            continue;
        }
        u64 off;
        if (!Alloc(f.vertex, size + 64, 16, off))
            return skip("vertex ring full");
        SyncGuest(begin, size, "vertices read on the CPU");
        const size_t got = G().ReadGpuPartial(begin, f.vertex.map + off, size);
        std::memset(f.vertex.map + off + got, 0, size + 64 - got);
        vbuf[b] = f.vertex.buffer;
        voff[b] = off;
    }
    if (need_default)
        vb.push_back({kDefaultAttribBinding, 0, VK_VERTEX_INPUT_RATE_VERTEX});
    const u64 vertex_key = Hash64(vb.data(), vb.size() * sizeof(vb[0])) ^ (Hash64(va.data(), va.size() * sizeof(va[0])) * 31);

    part(3);
    // ---- pipeline
    VkFormat formats[8]{};
    for (u32 i = 0; i < color_count; i++)
        formats[i] = color[i] ? color[i]->img.format : VK_FORMAT_UNDEFINED;
    Pipeline* pipe = GetPipeline(vs, ps, m, topology, restart, vertex_key, vb, va, color_count, formats, depth ? depth->img.format : VK_FORMAT_UNDEFINED);
    if (!pipe)
        return; // (still being built, or the driver refused it: logged there)

    part(4);
    // ---- viewport, as the Direct3D renderer computes it; the shader does the flip and the depth range
    const float sx = std::fabs(m.vp_scale[0]), sy = std::fabs(m.vp_scale[1]);
    const float flip = m.vp_scale[1] > 0 ? -1.0f : 1.0f;
    u32 drv[kDriverBytes / 4]{};
    u32 rscale = depth ? depth->scale3 : 3; // (thirds; of the first target bound)
    for (u32 i = color_count; i-- > 0;)
        if (color[i])
            rscale = color[i]->scale3;
    const float fs = float(rscale) / 3.0f;
    const float drv_viewport[4] = {flip, m.vp_scale[2], m.vp_translate[2], fs};
    std::memcpy(&drv[0], drv_viewport, 16);
    for (u32 i = 0; i < 32; i++)
        drv[kDrvAttrib + i * 4] = m.attrib[i];
    drv[kDrvMisc] = dr.instance, drv[kDrvMisc + 1] = m.alpha_func, drv[kDrvMisc + 2] = m.alpha_ref, drv[kDrvMisc + 3] = m.alpha_test ? 1u : 0u;

    if (trace_draw_) {
        std::string rts, attrs;
        for (u32 i = 0; i < color_count; i++)
            rts += color[i] ? fmt::format(" {:#x}/{:#x}", color[i]->gpu_va, color[i]->format) : " -";
        for (u32 i = 0; i < 32; i++)
            if (vs->info.attrib_in_mask & (1u << i)) {
                const u32 fr = m.attrib[i];
                attrs += fmt::format(" {}:b{}+{}/s{:x}t{}{}", i, fr & 0x1F, (fr >> 7) & 0x3FFF, (fr >> 21) & 0x3F, (fr >> 27) & 7, (fr & 0x40) ? "c" : "");
            }
        std::string streams;
        for (u32 b = 0; b < 16; b++)
            if (vused[b])
                streams += fmt::format(" b{}:{:#x}+{:#x}/{}{}{}", b, m.streams[b].addr, m.streams[b].limit + 1 - m.streams[b].addr, m.streams[b].stride,
                                       m.streams[b].divisor ? " inst" : "", resident_vb[b] ? " resident" : cached_vb[b] ? " cached" : "");
        LOG_INFO("Vulkan", "TRACE draw vs {:016x} ps {:016x} (variants {:016x} {:016x}) topo {} indexed {} first {} count {} [{}..{}]{}{} rts{} depth {} "
                           "blend0 {} cmask {:#x} ztest {} zwrite {} zfunc {:#x} | attrs{} | streams{}{}",
                 vs_base->hash, ps_base ? ps_base->hash : 0, vs->hash, ps ? ps->hash : 0, dr.topology, dr.indexed, dr.first, dr.count, min_v, max_v,
                 indirect ? " indirect" : "", index_gb ? " resident-indices" : index_cached ? " cached-indices" : "", rts,
                 depth ? fmt::format("{:#x}/{:#x}", depth->gpu_va, depth->format) : "-", m.blend_enable[0], m.color_mask[0], m.depth_test,
                 m.depth_write, m.depth_func, attrs, streams, cache_vbs ? "" : " (uploaded per draw)");
    }
    part(5);
    // ---- what the stages sample, made ready before the pass (uploads, copies of targets, layouts)
    static thread_local StageResources vs_res, ps_res;
    StageInput vs_in, ps_in;
    vs_in.cb = m.cb[kCbVertex], vs_in.tic_base = m.tic_base, vs_in.tsc_base = m.tsc_base, vs_in.textures = &vs_tex;
    ps_in.cb = m.cb[kCbFragment], ps_in.tic_base = m.tic_base, ps_in.tsc_base = m.tsc_base, ps_in.textures = &ps_tex;
    bool depth_in_place = false;
    // (the change of layout only between passes on the target, and before this draw's descriptors are written)
    if (depth && depth->want_general && !depth->general && !(in_pass_ && pass_depth_ == depth))
        depth->general = true;
    PrepareStage(*vs, vs_in, drv, vs_res, depth_in_place);
    if (ps)
        PrepareStage(*ps, ps_in, drv, ps_res, depth_in_place);
    part(6);
    const VkDescriptorSet sets[2] = {BindStage(*vs, vs_in, drv, vs_res), ps ? BindStage(*ps, ps_in, drv, ps_res) : VK_NULL_HANDLE};

    part(7);
    // ---- the pass. The depth target stays bound read-only after a draw sampled it, while draws write no depth.
    if (depth_in_place && depth_general_)
        depth->want_general = true, general_draws_ += depth->general;
    if (trace_passes_ > 0 && depth_in_place && !m.depth_test) // (the full-screen draws over the depth target: which shaders)
        LOG_INFO("Vulkan", "  full-screen draw over depth: ps {:016x} (variant {:016x}) vs {:016x}, {} vertices, {} colour targets, blend {}",
                 ps_base ? ps_base->hash : 0, ps ? ps->hash : 0, vs_base->hash, dr.count, color_count, m.blend_enable[0]);
    const bool depth_ro = depth && !depth->general && (depth_in_place || (in_pass_ && pass_depth_ == depth && pass_depth_ro_ && !WritesDepthStencil(m)));
    bool same = in_pass_ && pass_count_ == color_count && pass_depth_ == depth && pass_depth_ro_ == depth_ro;
    for (u32 i = 0; same && i < color_count; i++)
        same = pass_color_[i] == color[i];
    VkCommandBuffer cmd = f.draw;
    u32 area_w = ~0u, area_h = ~0u;
    for (u32 i = 0; i < color_count; i++)
        if (color[i])
            area_w = std::min(area_w, color[i]->img.width), area_h = std::min(area_h, color[i]->img.height);
    if (depth)
        area_w = std::min(area_w, depth->img.width), area_h = std::min(area_h, depth->img.height);
    if (!same) {
        if (trace_passes_ > 0 && in_pass_)
            LOG_INFO("Vulkan", "  (next: {} colour targets, depth {:#x}{}; was {} and {:#x}{})", color_count, depth ? depth->gpu_va : 0, depth_ro ? " read-only" : "",
                     pass_count_, pass_depth_ ? pass_depth_->gpu_va : 0, pass_depth_ro_ ? " read-only" : "");
        EndPass("other targets bound");
        ConvertStaleQuads();
        // (a pending clear is the pass's load operation only where the pass covers the whole target and may write it)
        for (u32 i = 0; i < color_count; i++)
            if (color[i] && color[i]->clear_color && (color[i]->img.width != area_w || color[i]->img.height != area_h))
                FlushClear(*color[i]);
        if (depth && (depth->clear_depth || depth->clear_stencil) && (depth_ro || depth->img.width != area_w || depth->img.height != area_h))
            FlushClear(*depth);
        VkRenderingAttachmentInfo ca[8]{};
        for (u32 i = 0; i < color_count; i++) {
            ca[i] = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            ca[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            if (!color[i])
                continue; // (a gap in the game's targets: no attachment there)
            Transition(cmd, color[i]->img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            ca[i].imageView = color[i]->img.view;
            if (color[i]->clear_color) {
                ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                ca[i].clearValue.color = color[i]->clear_color_value;
                color[i]->clear_color = false;
                clears_as_load_++;
            }
        }
        VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, sa{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        if (depth) {
            const VkImageLayout layout = depth->general ? VK_IMAGE_LAYOUT_GENERAL
                                         : depth_ro     ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                                        : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            Transition(cmd, depth->img, layout);
            da.imageView = depth->img.view;
            da.imageLayout = layout;
            da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            // (bound read-only: nothing to write back; on a tiled GPU a store of the whole target saved)
            da.storeOp = depth_ro ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE;
            da.clearValue.depthStencil = depth->clear_ds_value;
            sa = da;
            if (depth->clear_depth)
                da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, clears_as_load_++;
            if (depth->clear_stencil)
                sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            depth->clear_depth = depth->clear_stencil = false;
        }
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {area_w, area_h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = color_count;
        ri.pColorAttachments = ca;
        if (depth) {
            ri.pDepthAttachment = &da;
            if (depth->img.aspect & VK_IMAGE_ASPECT_STENCIL_BIT)
                ri.pStencilAttachment = &sa;
        }
        if (gpu_times_) {
            const Surface* first = depth;
            for (u32 i = color_count; i-- > 0;)
                if (color[i])
                    first = color[i];
            if (first) {
                u64 key = 0x9000000000000000ull ^ first->gpu_va ^ (u64(first->width) << 40) ^ (u64(first->format) << 52) ^ (color_count ? 0 : 2);
                if (gpu_pieces_) { // (each piece of a target's pass in the frame on its own line)
                    const u32 piece = ++gpu_piece_count_[key];
                    gpu_mark_suffix_ = fmt::format(", piece {}{}", piece, depth_ro ? " (depth read-only)" : "");
                    key ^= (u64(piece) << 20) ^ (depth_ro ? 1ull << 19 : 0); // (targets lie megabytes apart)
                }
                GpuMark(key, color_count ? (depth ? "pass, colour + depth:" : "pass, colour only:") : "pass, depth only:", first);
                gpu_mark_suffix_.clear();
            }
        }
        vkCmdBeginRendering(cmd, &ri);
        in_pass_ = true;
        pass_count_ = color_count;
        for (u32 i = 0; i < 8; i++)
            pass_color_[i] = color[i];
        pass_depth_ = depth;
        pass_depth_ro_ = depth_ro;
        pass_serial_++;
        pass_first_draw_ = drawn_;
        pass_use_[0] = pass_use_[1] = pass_use_[2] = pass_use_[3] = 0;
    }

    // What the command buffer already has set is not set again (a draw differs from the one before it in little:
    // some twenty calls into the driver saved for most draws).
    DynState& d = dyn_;
    const bool all = !d.valid;
    if (all)
        d = DynState{}; // (nothing is bound in a new command buffer: what this draw does not bind stays null)
    d.valid = true;
    auto differs = [&](auto& kept, const auto& now) {
        if (!all && std::memcmp(&kept, &now, sizeof(now)) == 0)
            return false;
        std::memcpy(&kept, &now, sizeof(now));
        return true;
    };
    if (differs(d.pipeline, pipe->pipeline))
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->pipeline);
    const float vx = (m.vp_translate[0] - sx) * fs, vy = (m.vp_translate[1] - sy) * fs, vw = 2 * sx * fs, vh = 2 * sy * fs;
    const VkViewport viewport{vx, vy + vh, vw, -vh, 0.0f, 1.0f}; // (negative height: Direct3D's clip space)
    if (differs(d.viewport, viewport))
        vkCmdSetViewport(cmd, 0, 1, &viewport);
    VkRect2D scissor{{0, 0}, {area_w, area_h}};
    if (m.scissor_enable) {
        const u32 l = std::min(m.scissor[0] * rscale / 3, area_w), t = std::min(m.scissor[1] * rscale / 3, area_h);
        const u32 r = std::min(std::max((m.scissor[2] * rscale + 2) / 3, l), area_w), b = std::min(std::max((m.scissor[3] * rscale + 2) / 3, t), area_h);
        scissor = {{s32(l), s32(t)}, {r - l, b - t}};
    }
    if (differs(d.scissor, scissor))
        vkCmdSetScissor(cmd, 0, 1, &scissor);
    if (differs(d.blend, m.blend_color))
        vkCmdSetBlendConstants(cmd, m.blend_color);
    const u32 stencil_masks[3] = {m.stencil_read_mask & 0xFFu, depth_ro ? 0u : m.stencil_write_mask & 0xFFu, m.stencil_ref & 0xFFu};
    if (differs(d.stencil_masks, stencil_masks)) {
        vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_masks[0]);
        vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_masks[1]);
        vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_masks[2]);
    }
    const u32 bias_on = m.polygon_offset ? 1u : 0u;
    const bool bias_switch = display_.DepthBiasSwitch();
    if (differs(d.bias_on, bias_on) && bias_switch)
        vkCmdSetDepthBiasEnable(cmd, m.polygon_offset);
    const bool biased = bias_switch || m.polygon_offset;
    const float bias[3] = {biased ? float(std::lround(m.depth_bias)) : 0.0f, biased && display_.Features().depthBiasClamp ? m.depth_bias_clamp : 0.0f,
                           biased ? m.slope_scale_depth_bias : 0.0f};
    if (differs(d.bias, bias))
        vkCmdSetDepthBias(cmd, bias[0], bias[1], bias[2]);
    bool ccw = m.front_ccw;
    if (flip < 0)
        ccw = !ccw;
    const u32 raster[2] = {u32(!m.cull_enable ? VK_CULL_MODE_NONE : m.cull_face == 0x404 ? VK_CULL_MODE_FRONT_BIT
                                              : m.cull_face == 0x405 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE),
                           u32(ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE)};
    if (differs(d.raster, raster)) {
        vkCmdSetCullMode(cmd, VkCullModeFlags(raster[0]));
        vkCmdSetFrontFace(cmd, VkFrontFace(raster[1]));
    }
    const bool stencil = depth && m.stencil_test && (depth->img.aspect & VK_IMAGE_ASPECT_STENCIL_BIT);
    const u32 depth_state[4] = {depth && m.depth_test ? 1u : 0u, depth && m.depth_test && m.depth_write && !depth_ro ? 1u : 0u, u32(CompareOp(m.depth_func)),
                                stencil ? 1u : 0u};
    if (differs(d.depth_state, depth_state)) {
        vkCmdSetDepthTestEnable(cmd, depth_state[0]);
        vkCmdSetDepthWriteEnable(cmd, depth_state[1]);
        vkCmdSetDepthCompareOp(cmd, VkCompareOp(depth_state[2]));
        vkCmdSetStencilTestEnable(cmd, depth_state[3]);
    }
    const u32 stencil_ops[8] = {u32(StencilOp(m.stencil_front.op_fail)), u32(StencilOp(m.stencil_front.op_zpass)), u32(StencilOp(m.stencil_front.op_zfail)),
                                u32(CompareOp(m.stencil_front.func)),    u32(StencilOp(m.stencil_back.op_fail)),   u32(StencilOp(m.stencil_back.op_zpass)),
                                u32(StencilOp(m.stencil_back.op_zfail)), u32(CompareOp(m.stencil_back.func))};
    if (differs(d.stencil_ops, stencil_ops)) {
        vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_BIT, VkStencilOp(stencil_ops[0]), VkStencilOp(stencil_ops[1]), VkStencilOp(stencil_ops[2]),
                          VkCompareOp(stencil_ops[3]));
        vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_BACK_BIT, VkStencilOp(stencil_ops[4]), VkStencilOp(stencil_ops[5]), VkStencilOp(stencil_ops[6]),
                          VkCompareOp(stencil_ops[7]));
    }
    // (a set is bound again when the pipeline's layout changed: sets of another layout do not carry over)
    const bool layout_changed = differs(d.layout, pipe->layout);
    for (u32 i = 0; i < 2; i++) {
        if (!sets[i])
            continue;
        const StageResources& r = i ? ps_res : vs_res;
        u32 offsets[33]{};
        std::memcpy(offsets, r.dyn_offsets, r.dyn_count * sizeof(u32));
        offsets[32] = r.dyn_count;
        const bool set_changed = differs(d.sets[i], sets[i]), offsets_changed = differs(d.set_offsets[i], offsets);
        if (set_changed || offsets_changed || layout_changed)
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->layout, i, 1, &sets[i], r.dyn_count, r.dyn_offsets);
    }
    for (u32 b = 0; b < 16; b++)
        if (vused[b]) {
            const bool nb = differs(d.vbuf[b], vbuf[b]), no = differs(d.voff[b], voff[b]);
            if (nb || no)
                vkCmdBindVertexBuffers(cmd, b, 1, &vbuf[b], &voff[b]);
        }
    if (need_default) {
        const VkDeviceSize zero = 0;
        const bool nb = differs(d.vbuf[16], default_attrib_.buffer), no = differs(d.voff[16], zero);
        if (nb || no)
            vkCmdBindVertexBuffers(cmd, kDefaultAttribBinding, 1, &default_attrib_.buffer, &zero);
    }
    d.index_buffer = VK_NULL_HANDLE; // (index buffers are bound as before)
    if (indirect_quads) {
        vkCmdBindIndexBuffer(cmd, quad_index_buf_.buffer, 0, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexedIndirect(cmd, quad_args_buf_.buffer, quad_offset_, 1, 0);
    } else if (indirect) {
        vkCmdDrawIndirect(cmd, indirect->buf.buffer, dr.indirect_args - indirect->addr, 1, 0);
    } else if (use_indices) {
        vkCmdBindIndexBuffer(cmd, index_buffer, index_offset, index_type);
        vkCmdDrawIndexed(cmd, index_count, 1, 0, vertex_offset, 0);
    } else {
        vkCmdDraw(cmd, index_count, 1, cache_vbs ? dr.first : 0, 0);
    }
    part(8);
    drawn_++;
    const bool use[4] = {depth && m.depth_test, depth && m.depth_test && m.depth_write && !depth_ro, depth && m.stencil_test, depth_in_place};
    for (u32 i = 0; i < 4; i++)
        pass_use_[i] += use[i];
    if (gpu_times_ && gpu_span_key_ > 1) {
        GpuCost& c = gpu_costs_[gpu_span_key_];
        c.draws++;
        for (u32 i = 0; i < 4; i++)
            c.use[i] += use[i];
    }
    for (u32 i = 0; i < color_count; i++)
        if (color[i] && (m.color_mask[i] | m.color_mask[0]))
            color[i]->write_serial = ++surface_writes_;
    if (depth && !depth_ro && (m.depth_write || m.stencil_test))
        depth->write_serial = ++surface_writes_;
}

// ================================================================ pictures of targets (tests, debugging)
void VulkanRenderer::QueueDump(Surface& s, const fs::path& path) {
    EndPass("dump");
    FlushClear(s);
    VkCommandBuffer cmd = Cur().draw;
    Dump d;
    d.path = path;
    d.format = s.img.format;
    d.width = s.img.width, d.height = s.img.height;
    d.depth = s.depth;
    d.buffer = MakeBuffer(u64(d.width) * d.height * 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true);
    const VkImageLayout before = s.img.layout;
    Transition(cmd, s.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy r{};
    r.imageSubresource = {VkImageAspectFlags(s.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, 1};
    r.imageExtent = {d.width, d.height, 1};
    vkCmdCopyImageToBuffer(cmd, s.img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.buffer.buffer, 1, &r);
    if (before != VK_IMAGE_LAYOUT_UNDEFINED)
        Transition(cmd, s.img, before);
    dumps_.push_back(std::move(d));
}

void VulkanRenderer::WriteDumps() {
    auto half = [](u16 h) {
        const u32 e = (h >> 10) & 31, m = h & 1023;
        float v = e == 0 ? std::ldexp(float(m), -24) : e == 31 ? 65504.0f : std::ldexp(float(m | 1024), int(e) - 25);
        return (h & 0x8000) ? -v : v;
    };
    auto to8 = [](float v) { return u8(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    auto small_float = [](u32 bits, u32 mant_bits) { // the 11- and 10-bit floats of B10G11R11
        const u32 e = bits >> mant_bits, m = bits & ((1u << mant_bits) - 1);
        return e == 0 ? std::ldexp(float(m), -14 - int(mant_bits)) : std::ldexp(float(m | (1u << mant_bits)), int(e) - 15 - int(mant_bits));
    };
    for (Dump& d : dumps_) {
        const u32 w = d.width, h = d.height;
        const u32 row = (w * 3 + 3) & ~3u;
        std::vector<u8> out(54 + size_t(row) * h);
        u8* hd = out.data();
        hd[0] = 'B', hd[1] = 'M';
        const u32 size = u32(out.size()), off = 54, ihs = 40, planes_bpp = 1 | (24 << 16);
        const s32 sw = s32(w), sh = -s32(h); // (top-down)
        std::memcpy(hd + 2, &size, 4), std::memcpy(hd + 10, &off, 4), std::memcpy(hd + 14, &ihs, 4);
        std::memcpy(hd + 18, &sw, 4), std::memcpy(hd + 22, &sh, 4), std::memcpy(hd + 26, &planes_bpp, 4);
        SyncForRead(d.buffer);
        const u8* src = d.buffer.map;
        bool known = true;
        for (u32 y = 0; y < h && known; y++) {
            u8* o = out.data() + 54 + size_t(y) * row;
            for (u32 x = 0; x < w; x++, o += 3) {
                const size_t i = size_t(y) * w + x;
                u8 r = 0, g = 0, b = 0;
                switch (d.format) {
                case VK_FORMAT_R8G8B8A8_UNORM:
                case VK_FORMAT_R8G8B8A8_SRGB: r = src[i * 4], g = src[i * 4 + 1], b = src[i * 4 + 2]; break;
                case VK_FORMAT_B8G8R8A8_UNORM:
                case VK_FORMAT_B8G8R8A8_SRGB: b = src[i * 4], g = src[i * 4 + 1], r = src[i * 4 + 2]; break;
                case VK_FORMAT_A2B10G10R10_UNORM_PACK32: {
                    u32 v;
                    std::memcpy(&v, src + i * 4, 4);
                    r = u8((v & 1023) >> 2), g = u8(((v >> 10) & 1023) >> 2), b = u8(((v >> 20) & 1023) >> 2);
                    break;
                }
                case VK_FORMAT_B10G11R11_UFLOAT_PACK32: {
                    u32 v;
                    std::memcpy(&v, src + i * 4, 4);
                    r = to8(small_float(v & 2047, 6)), g = to8(small_float((v >> 11) & 2047, 6)), b = to8(small_float(v >> 22, 5));
                    break;
                }
                case VK_FORMAT_R16G16B16A16_SFLOAT: {
                    u16 v[4];
                    std::memcpy(v, src + i * 8, 8);
                    r = to8(half(v[0])), g = to8(half(v[1])), b = to8(half(v[2]));
                    break;
                }
                case VK_FORMAT_R32G32B32A32_SFLOAT: {
                    float v[4];
                    std::memcpy(v, src + i * 16, 16);
                    r = to8(v[0]), g = to8(v[1]), b = to8(v[2]);
                    break;
                }
                case VK_FORMAT_R16G16_SFLOAT: {
                    u16 v[2];
                    std::memcpy(v, src + i * 4, 4);
                    r = to8(half(v[0]) * 0.5f + 0.5f), g = to8(half(v[1]) * 0.5f + 0.5f);
                    break;
                }
                case VK_FORMAT_R8_UNORM: r = g = b = src[i]; break;
                case VK_FORMAT_R8G8_UNORM: r = src[i * 2], g = src[i * 2 + 1]; break;
                case VK_FORMAT_R16_SFLOAT: {
                    u16 v;
                    std::memcpy(&v, src + i * 2, 2);
                    r = g = b = to8(half(v));
                    break;
                }
                case VK_FORMAT_R32_SFLOAT:
                case VK_FORMAT_D32_SFLOAT:
                case VK_FORMAT_D32_SFLOAT_S8_UINT: { // (the depth aspect copies as 32-bit floats)
                    float v;
                    std::memcpy(&v, src + i * 4, 4);
                    r = g = b = to8(d.depth ? std::pow(v, 64.0f) : v); // (depth: spread the far end out)
                    break;
                }
                case VK_FORMAT_D16_UNORM: r = g = b = src[i * 2 + 1]; break;
                default: known = false; break;
                }
                o[0] = b, o[1] = g, o[2] = r;
            }
        }
        if (!known)
            LOG_WARN("Vulkan", "no picture of {}: format {} is not written yet", d.path.string(), int(d.format));
        else if (common::WriteFile(d.path, out))
            LOG_INFO("Renderer", "Saved frame to {}", d.path.string());
        DestroyBuffer(d.buffer);
    }
    dumps_.clear();
}

// ================================================================ present
void VulkanRenderer::Present(const PresentInfo& p) {
    if (slow_ms_) {
        if (prof_.draw < slow_prev_.draw || prof_.present < slow_prev_.present) // (the totals start again every 600 frames)
            slow_prev_ = {};
        const auto d = [](u64 now, u64 before) { return double(now - before) / 1e6; };
        const double draws = d(prof_.draw, slow_prev_.draw), disp = d(prof_.dispatch, slow_prev_.dispatch), pres = d(prof_.present, slow_prev_.present);
        if (draws + disp + pres >= double(slow_ms_)) {
            std::string parts;
            if (draw_prof_) {
                static const char* const names[9] = {"state and shaders", "targets", "indices", "vertices", "pipeline", "viewport", "textures made ready",
                                                     "constants and sets", "pass, state, draw call"};
                for (u32 i = 0; i < 9; i++)
                    parts += fmt::format("{}{} {:.1f}", i ? ", " : "; draws by section: ", names[i], d(prof_.part[i], slow_prev_.part[i]));
            }
            LOG_INFO("Vulkan", "slow frame {}: draws {:.1f} ms, dispatches {:.1f} ms, the present before {:.1f} ms (waiting for the GPU {:.1f}, copy-backs {:.1f}, "
                               "{:.1f} MB copied back, waiting for pipelines {:.1f}); textures decoded: {} ({} again after a write, {} by a copy on the GPU), {:.1f} MB, {:.1f} ms; "
                               "texel buffers {:.1f} ms; targets made: {}; {} textures, {} targets kept; the present before in parts: frame end and "
                               "copy-backs {:.1f} (memory tick {:.1f}, frame begun and pass ended {:.1f}, copy-backs queued {:.1f}, results applied {:.1f}), evictions {:.1f}, surface {:.1f}, next image {:.1f}, blit and submit {:.1f}, shown {:.1f}, after {:.1f}{}",
                     frame_counter_, draws, disp, pres, d(prof_.wait, slow_prev_.wait), d(prof_.apply, slow_prev_.apply),
                     double(prof_.readback_bytes - slow_prev_.readback_bytes) / 1048576.0, double(slow_.build_ns) / 1e6, slow_.tex_n, slow_.tex_again, slow_.tex_gpu,
                     double(slow_.tex_bytes) / 1048576.0, double(slow_.tex_ns) / 1e6, double(slow_.tb_ns) / 1e6, slow_.surfaces, textures_.size(),
                     surfaces_.size(), present_part_[0] / 1e6, present_part_[7] / 1e6, present_part_[8] / 1e6, present_part_[9] / 1e6, present_part_[10] / 1e6,
                     present_part_[1] / 1e6, present_part_[2] / 1e6, present_part_[3] / 1e6, present_part_[4] / 1e6,
                     present_part_[5] / 1e6, present_part_[6] / 1e6, parts);
        }
        slow_prev_ = prof_;
        slow_ = {};
    }
    const ProfScope prof(prof_.present);
    // (for the slow-frame line: where this present's time goes)
    std::chrono::steady_clock::time_point pt0;
    if (slow_ms_)
        pt0 = std::chrono::steady_clock::now();
    auto ppart = [&](u32 i) {
        if (!slow_ms_)
            return;
        const auto now = std::chrono::steady_clock::now();
        present_part_[i] = double(std::chrono::duration_cast<std::chrono::nanoseconds>(now - pt0).count());
        pt0 = now;
    };
    std::chrono::steady_clock::time_point st0 = pt0;
    auto psub = [&](u32 i) { // (inside part 0; does not move the parts' own clock)
        if (!slow_ms_)
            return;
        const auto now = std::chrono::steady_clock::now();
        present_part_[i] = double(std::chrono::duration_cast<std::chrono::nanoseconds>(now - st0).count());
        st0 = now;
    };
    EvictCullLists();
    AheadStep();
    frame_counter_++;
    if (trace_passes_ > 0) {
        LOG_INFO("Vulkan", "---- passes: frame {} ended after {} passes", frame_counter_, pass_trace_index_);
        trace_passes_--;
    }
    pass_trace_index_ = 0;
    gpu_piece_count_.clear();
    build_wait_ns_ = 30'000'000; // per frame: how long draws and dispatches may wait for pipelines being built
    G().Mem().FrameTick();
    psub(7);
    common::g_last_present_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    BeginFrame();
    EndPass("frame end");
    psub(8);
    Frame& f = Cur();
    // Copy this frame's compute results back (applied to guest memory once the copies have run, a frame or so later;
    // host-side reads of that memory force it earlier: SyncGuest).
    if (gpu_dirty_any_) {
        // Off by default: MUA3_VK_COPYBACK_THIN=1 copies quiet buffers back every fourth frame only. It measures what
        // those copy-backs cost; a result that game code reads could arrive up to three frames late, so it is not
        // for players until that is ruled out.
        static const bool every_frame = std::getenv("MUA3_VK_COPYBACK_THIN") == nullptr;
        bool left = false;
        for (auto& b : gbufs_) {
            if (!b->gpu_dirty)
                continue;
            // (unchanged for a second's worth of copies: every fourth frame, staggered by the buffer)
            // (measurement only, MUA3_VK_COPYBACK_SKIP_MB=<n>: buffers of n MB and more are not copied back at all
            // unless something on the host side reads their memory; with the thinning this is the most any cheaper
            // copy-back could gain. Not for play: game code that reads such a buffer gets stale data.)
            static const u64 skip_from = [] {
                const char* e = std::getenv("MUA3_VK_COPYBACK_SKIP_MB");
                return e ? u64(std::max(std::atoi(e), 1)) << 20 : ~0ull;
            }();
            if (b->size >= skip_from) {
                left = true;
                copybacks_skipped_++;
                continue;
            }
            if (!every_frame && b->unchanged_copies >= 60 && ((frame_counter_ + b->uid) & 3) != 0) {
                left = true;
                copybacks_skipped_++;
                continue;
            }
            QueueReadback(*b);
        }
        gpu_dirty_any_ = left;
    }
    psub(9);
    PollReadbacks(false);
    psub(10);
    for (auto it = gbufs_.begin(); it != gbufs_.end();) {
        GpuBuf& b = **it;
        if (!b.in_flight && frame_counter_ - b.last_use > 600) {
            FreeGpuBuf(b);
            it = gbufs_.erase(it);
        } else
            ++it;
    }
    ppart(0);
    EvictIdle();
    EvictGeometry();
    ppart(1);
    display_.ServiceSurface();
    ppart(2);

    Surface* shown = nullptr;
    for (auto& [va, s] : surfaces_)
        if (s && !s->depth && s->cpu_va == p.cpu_addr && (!shown || s->last_use > shown->last_use))
            shown = s.get();
    if (!shown && Once("nopresent"))
        LOG_WARN("Vulkan", "present: no colour target at guest {:#x} ({}x{})", p.cpu_addr, p.width, p.height);
    if (shown && present_vas_.insert(shown->gpu_va).second)
        LOG_INFO("Vulkan", "presented target {:#x}{}", shown->gpu_va, res_scale3_ < 3 ? ": kept at the game's own size from the next frame on" : "");
    if (shown && Once("presentfmt"))
        LOG_INFO("Vulkan", "present: target {:#x}, {}x{}, format {:#x}", shown->gpu_va, shown->img.width, shown->img.height, shown->format);

    u32 index = 0;
    VkImage target = VK_NULL_HANDLE;
    const bool have = display_.Acquire(f.acquired, index, target);
    ppart(3);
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
        if (shown)
            FlushClear(*shown);
        GpuMark(2, "the frame onto the screen (blit) and the overlay");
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
    {
        std::lock_guard lk(shot_mutex_);
        if (seq_left_ > 0 && shown) {
            QueueDump(*shown, fs::path(fmt::format("{}_{:03}.bmp", seq_prefix_.string(), seq_index_++)));
            seq_left_--;
        }
        if (!shot_path_.empty() && shown) {
            QueueDump(*shown, shot_path_);
            shot_path_.clear();
        }
    }
    if (dump_surfaces_.exchange(false)) {
        std::error_code ec;
        fs::create_directories("rt_dump", ec);
        u32 n = 0;
        for (auto& [va, s] : surfaces_)
            if (s && s->img.image)
                QueueDump(*s, fmt::format("rt_dump/surf_{:02}_{:x}_{}x{}_{:x}{}{}.bmp", n++, s->gpu_va, s->img.width, s->img.height, s->format,
                                          s->depth ? "_depth" : "", s.get() == shown ? "_present" : ""));
    }
    GpuMark(1); // (closes the last span)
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
        // (one per swapchain image, not per frame slot: a present may still hold its semaphore when the slot comes
        // round again with another image)
        if (rendered_.size() <= index)
            rendered_.resize(index + 1, VK_NULL_HANDLE);
        if (!rendered_[index]) {
            VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            vkCreateSemaphore(dev_, &sci, nullptr, &rendered_[index]);
        }
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &rendered_[index];
    }
    vkResetFences(dev_, 1, &f.fence);
    {
        std::lock_guard queue_lock(display_.QueueMutex());
        if (const VkResult r = vkQueueSubmit(display_.Queue(), 1, &si, f.fence); r != VK_SUCCESS)
            LOG_ERROR("Vulkan", "vkQueueSubmit failed ({})", int(r));
    }
    f.batch = batch_++;
    ppart(4);
    if (have)
        display_.Present(index, rendered_[index]);
    ppart(5);
    if (!dumps_.empty()) {
        vkWaitForFences(dev_, 1, &f.fence, VK_TRUE, UINT64_MAX);
        completed_batch_ = std::max(completed_batch_, f.batch);
        WriteDumps();
    }
    f.begun = false;
    frame_index_ = (frame_index_ + 1) % u32(frames_.size());
    // Off the screen on a phone (home, lock, a call): the game waits here, so it neither plays on unseen nor drains
    // the battery. (A PC window is always "in the foreground" for this.)
    while (!display_.Foreground())
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ppart(6);
    if (frame_counter_ % 600 == 300)
        SavePipelineCache();
    if (frame_counter_ % 600 == 0) {
        LOG_INFO("Vulkan", "frame {}: {} draws so far, {} skipped; {} targets, {} textures, {} texel buffers, {} shaders, {} pipelines; "
                           "compute: {} dispatches, {} resident buffers, {} waits for results, {} mid-frame submits",
                 frame_counter_, drawn_, skipped_draws_, surfaces_.size(), textures_.size(), texel_buffers_.size(), shaders_.size(),
                 pipelines_.size(), dispatches_, gbufs_.size(), readback_waits_, flushes_);
        LOG_INFO("Vulkan", "GPU thread per frame: draws {:.2f} ms, dispatches {:.2f} ms, present {:.2f} ms (of all those: waiting for the GPU "
                           "{:.2f} ms, applying copy-backs {:.2f} ms); {:.2f} MB copied back, {:.2f} MB uploaded to compute buffers",
                 prof_.draw / 6e8, prof_.dispatch / 6e8, prof_.present / 6e8, prof_.wait / 6e8, prof_.apply / 6e8,
                 prof_.readback_bytes / 600.0 / 1048576.0, prof_.upload_bytes / 600.0 / 1048576.0);
        if (draw_prof_)
            LOG_INFO("Vulkan", "a frame's draws by section (ms): state and shaders {:.2f}, targets {:.2f}, indices {:.2f}, vertices {:.2f}, pipeline {:.2f}, "
                               "viewport and driver block {:.2f}, textures made ready {:.2f}, constants and descriptor sets {:.2f}, pass, state and the draw call {:.2f}",
                     prof_.part[0] / 6e8, prof_.part[1] / 6e8, prof_.part[2] / 6e8, prof_.part[3] / 6e8, prof_.part[4] / 6e8, prof_.part[5] / 6e8,
                     prof_.part[6] / 6e8, prof_.part[7] / 6e8, prof_.part[8] / 6e8);
        if (draw_prof_)
            LOG_INFO("Vulkan", "  of constants and descriptor sets (draws and dispatches): constants uploaded and the writes listed {:.2f}, set looked up {:.2f}, "
                               "set made and written {:.2f}; inside the first: guest memory made current {:.2f}, bytes hashed {:.2f} ({:.0f} KB a frame), "
                               "copied {:.2f} ({:.0f} KB a frame); {} a frame found by content after their address missed",
                     prof_.bind[0] / 6e8, prof_.bind[1] / 6e8, prof_.bind[2] / 6e8, prof_.bind[3] / 6e8, prof_.bind[4] / 6e8, prof_.bind[6] / 600.0 / 1024.0,
                     prof_.bind[5] / 6e8, prof_.bind[8] / 600.0 / 1024.0, prof_.bind[7] / 600);
        LOG_INFO("Vulkan", "per frame: {} constant uploads ({} served by an earlier one), {} descriptor sets ({} used again); geometry kept: "
                           "{} index lists, {} vertex buffers; device memory {} MB in {} blocks",
                 cb_misses_ / 600, cb_hits_ / 600, set_misses_ / 600, set_hits_ / 600, index_cache_.size(), vertex_cache_.size(),
                 mem_allocated_ >> 20, mem_blocks_.size());
        if (waiting_draws_ || waiting_dispatches_)
            LOG_INFO("Vulkan", "left out while their pipelines were being built, in the last 600 frames: {} draws, {} dispatches", waiting_draws_,
                     waiting_dispatches_);
        waiting_draws_ = waiting_dispatches_ = 0;
        {
            std::string text;
            u64 total_ns = 0;
            for (auto& [why, w] : result_waits_) {
                text += fmt::format("{}{:.2f} ms in {:.1f} for {}", text.empty() ? "" : "; ", double(w.ns) / 6e8, double(w.count) / 600.0, why);
                total_ns += w.ns;
            }
            LOG_INFO("Vulkan", "kernel results per frame: {:.1f} copy-backs left for a later frame (buffers that have not changed for a while)",
                     double(copybacks_skipped_) / 600.0);
            copybacks_skipped_ = 0;
            { // the buffers with the most pages compared: where the copy-backs' volume is
                std::vector<GpuBuf*> top;
                for (auto& b : gbufs_)
                    if (b->stat_pages)
                        top.push_back(b.get());
                std::sort(top.begin(), top.end(), [](GpuBuf* a, GpuBuf* b) { return a->stat_pages > b->stat_pages; });
                for (size_t i = 0; i < top.size() && i < 4; i++)
                    LOG_INFO("Vulkan", "  copy-backs of {:#x}+{:#x}: {:.2f} a frame, {:.0f} pages compared and {:.1f} changed a frame", top[i]->addr, top[i]->size,
                             double(top[i]->stat_copies) / 600.0, double(top[i]->stat_pages) / 600.0, double(top[i]->stat_changed) / 600.0);
                for (auto& b : gbufs_)
                    b->stat_copies = b->stat_pages = b->stat_changed = 0;
            }
            LOG_INFO("Vulkan", "kernel results per frame: {:.1f} copy-backs queued ({} KB); {} pages compared, {} changed, {} KB written to guest memory; "
                               "waited for: {:.2f} ms{}{}",
                     double(copybacks_queued_) / 600.0, copyback_bytes_ / 600 >> 10, copyback_pages_ / 600, copyback_pages_changed_ / 600,
                     copyback_bytes_written_ / 600 >> 10, double(total_ns) / 6e8, text.empty() ? "" : " = ", text);
            copyback_pages_ = copyback_pages_changed_ = copyback_bytes_written_ = 0;
            result_waits_.clear();
            copybacks_queued_ = copyback_bytes_ = 0;
            if (table_copies_)
                LOG_INFO("Vulkan", "tables copied on the GPU from kernels' buffers: {:.1f} a frame ({} kept)", double(table_copies_) / 600.0, copied_tables_.size());
            table_copies_ = 0;
            for (auto it = copied_tables_.begin(); it != copied_tables_.end();) {
                if (it->second.last_use + 900 < frame_counter_) {
                    if (it->second.view)
                        Cur().retired_buffer_views.push_back(it->second.view);
                    if (it->second.buf.buffer)
                        Retire(it->second.buf);
                    it = copied_tables_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        LOG_INFO("Vulkan", "texel buffers compared by content: {} KB a frame; {} found rewritten unseen by the write tracking in the last 600 frames",
                 tb_compared_bytes_ / 600 >> 10, tb_found_changed_);
        tb_compared_bytes_ = tb_found_changed_ = 0;
        LogGpuTimes();
        cb_hits_ = cb_misses_ = set_hits_ = set_misses_ = 0;
        prof_ = {};
    }
}

} // namespace gpu
