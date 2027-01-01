#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <d3d11.h>
#include <wrl/client.h>

#include "gpu/shader/harvest.h"
#include "gpu/shader/translator.h"

namespace gpu {

using Microsoft::WRL::ComPtr;

struct HostShader {
    enum State { Pending, Ready, Failed };
    shader::Stage stage{};
    u64 hash = 0;
    std::atomic<int> state{Pending};
    std::atomic<bool> claimed{false}; // a worker took it (urgent shaders can be queued twice)
    std::atomic<bool> slow{false};    // in the out-of-process FXC queue (minutes): draws don't wait for it
    // The D3D object exists. Each one costs the driver ~0.2 MB (3,825 of them ~750 MB), so cached bytecode is only
    // loaded at prewarm; the shaders drawn in earlier sessions get their objects from a background thread after
    // the prewarm (CreateObjectsAhead), the rest at first use (Realize, ~0.2-1 ms on the GPU thread). Objects are
    // released again (Tick) only above kLiveObjects, to be recreated from the bytecode kept in `dxbc`.
    std::atomic<bool> created{true};
    std::atomic<bool> creating{false}; // a thread took the object's creation (cleared when it is released)
    u32 last_used = 0; // ShaderCache::frame when a draw last bound it (GPU thread)
    bool prewarm = false;             // queued by Prewarm (back of the queue) and not yet asked for by the game
    u64 seq = 0;                      // place in the prewarm's order (0: the game asked for it); workers go by it
    // Looked up because the game set it up, no draw has asked for it yet: a failure is logged at debug level only
    // (MUA3 sets up programs it never draws, some untranslatable), and as an error once a draw asks for it.
    bool quiet = false;
    std::string quiet_error;
    bool ok = false; // valid once state != Pending
    shader::TranslateResult info;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    // Pixel shaders end with the alpha test as a discard behind a run-time switch (drv_misc.w). Where that is the
    // shader's only discard, `ps` is made without it (alpha_cut), so the driver can run depth and stencil tests before
    // shading; a draw with the alpha test on uses ps_alpha, made from the unchanged bytecode at the first such draw.
    ComPtr<ID3D11PixelShader> ps_alpha;
    bool alpha_cut = false;
    ComPtr<ID3D11ComputeShader> cs;
    ComPtr<ID3D11ComputeShader> cs_ref; // MUA3_DXBC_VERIFY: the same kernel compiled by FXC, for A/B checks
    bool dispatched = false;            // run at least once (the crash files' note; GPU thread)
    bool direct_dxbc = false;           // compiled by the FXC-free backend
    // Vertex / pixel: the direct backend's bytecode, built in Build before it decides on the slow FXC queue (empty:
    // not tried yet, or it could not build this one and FXC does).
    bool direct_tried = false;
    std::vector<u8> direct_blob;
    u32 translate_us = 0;     // MUA3_SHADER_TIMES: its translation
    bool text_reused = false; // direct_blob is FXC's bytecode of the same HLSL text from the pack (PackText), not a direct build
    // Vertex / pixel program with a BRX, built without its constant buffer 1 (no jump table): failed for now, rebuilt
    // when a draw asks for it with the stage's constant buffer 1.
    bool needs_c1 = false;
    bool c1_differs = false; // a later lookup brought a different constant buffer 1 (warned once)
    // By stage: false while the shader is outside boot / common / the current stage. Its bytecode then stays in the
    // pack (dxbc empty) and its driver objects are released; first use reads it back (Realize).
    std::atomic<bool> resident{true};
    // Its object could not be made because the device was lost: not a failure, ResetDevice has it made again.
    std::atomic<bool> device_lost{false};
    shader::TranslateOptions opt; // compute: workgroup shape and shared memory from the launch
    std::vector<u8> cbuf1;        // compute: constant buffer 1 at first launch (opt.cbuf1 points here)
    std::vector<u8> code; // guest program (kept until compiled)
    std::vector<u8> dxbc; // bytecode, kept: input layouts (vertex), recreation (released, ResetDevice)
    bool is_variant = false; // vertex shader re-declared for integer vertex attributes (info.hlsl is final)
    bool translated = false;
    bool no_cache = false; // built from a debug override: never read or write the bytecode cache
    // First seen this launch: the worker writes the program to shader_dump and the pack (disk I/O stays off the GPU
    // thread; the game data and logs share a hard disk).
    bool persist = false;
    // Integer variant: built by a worker from `base`'s HLSL (re-translating the base when only its bytecode was
    // cached takes tens of milliseconds); `key` = ShaderCache::VariantKey fields; `record`: append to variants.txt.
    HostShader* base = nullptr;
    std::array<u32, 8> key{};
    bool record = false;
    // Motion-vector variant (VariantKey::velocity) whose bytecode carries it: the vertex shader also runs on last
    // frame's constant buffers (t48+i) and outputs VELPREV in ATTR29's place, the pixel shader writes the motion in
    // pixels to SV_Target7. False for a velocity variant that could not get it (it is then the plain shader): pair a
    // velocity vertex shader only with a velocity pixel shader (VELPREV and ATTR29 do not link).
    bool velocity = false;
};

// Translates and compiles shaders on background threads so the game never stalls on FXC.
class ShaderCache {
public:
    // build_workers > 0 (the setup's shader step, nothing else running): that many in-process and that many
    // out-of-process compile workers instead of the in-game share of the CPU.
    explicit ShaderCache(ID3D11Device* dev, unsigned build_workers = 0);
    ~ShaderCache();
    // `code` = guest program starting at its SPH, `size` bytes available.
    HostShader* Get(shader::Stage stage, const u8* code, size_t size, const shader::TranslateOptions* opt = nullptr);
    // Shader re-declared to match the draw's integer data: integer vertex attributes become uint4/int4 inputs
    // (scaled ones converted to float like Maxwell's USCALED/SSCALED) and integer textures are declared with
    // integer element types. Returns `base` when nothing is an integer type.
    struct VariantKey {
        u32 attr_uint = 0, attr_sint = 0, attr_scaled = 0; // vertex attributes (scaled = convert to float)
        u32 attr_snorm10 = 0; // A2B10G10R10 SNORM (no DXGI format): fetched as UINT, sign-extended in the shader
        u32 tex_uint = 0, tex_sint = 0;                     // texture slots with integer formats
        // 1: per-object motion vectors (scene draws while DLSS is on). The renderer binds, for a velocity pair:
        //   VS: last frame's bytes of each game constant buffer 3..12 the shader reads, as raw views at t(48+i)
        //       (with none, the current data: no object motion);
        //   PS: vel_params, a raw view at t47: float4 viewport x, y, w, h (host pixels, as set: jitter included), then
        //       float2 jitter (host pixels, the offset added to the viewport), and an RG16F target at RT7 (blend off)
        //       that gets (last frame's pixel - unjittered pixel), or 65504 where last frame's w <= 0.
        u32 velocity = 0;
        // Compute: the global memory helpers (window search and per-window switches) cover only the first N windows the
        // dispatch binds (0: all). #8: one kernel with 96 accesses was 768 switch cases over 8 windows, and AMD's shader
        // compiler never finished it; over its 2 windows FXC builds it in 6 s instead of 114, 4,148 instructions not 9,649.
        u32 gmem_windows = 0;
    };
    HostShader* GetVariant(HostShader* base, const VariantKey& v);
    static u64 VariantHash(u64 base, const VariantKey& v); // a variant's cache key
    // Queues every vertex/pixel program seen in earlier runs (shader_dump/*.bin) and, once their bases are built,
    // the integer variants recorded in shader_dump/variants.txt, so gameplay finds them compiled. Call before the
    // GPU thread starts; Tick() (GPU thread, once per frame) creates the variants and reports completion.
    void Prewarm();
    bool prewarm_velocity = false; // set before Prewarm while DLSS is on: also replays shader_dump/variants_vel.txt
    // Setup step: every vertex / pixel shader's driver object created once, so the driver compiles it into its disk
    // cache (see BuildShadersAhead). Returns how many.
    u32 WarmDriverCache(u32* already_warm = nullptr); // (only bytecode this driver has not had: driver_warmed.bin)
    void RefreshDriverWarmed(); // (Wine: keeps driver_warmed.bin's Mesa cache size current)
    void Tick();
    bool PrewarmDone() const { return prewarm_reported_; } // Tick() reported the prewarm complete (any thread)
    void RequestRescan() { rescan_ = true; } // any thread: Tick() re-reads the manifest
    std::atomic<bool> rescan_{false};
    size_t Count() const { return shaders_.size(); }
    std::atomic<u32> failures{0};
    std::atomic<u32> pending{0};
    // The setup's shader step on a PC that compiles on demand in game (set before Prewarm): only the programs known from
    // play (UsedPrograms, this install's stage lists) and every compute program; the rest compile at their first use.
    bool used_only = false;
    u32 used_ready = 0, left_for_first_use = 0; // (Prewarm with used_only: vertex / pixel programs taken, left out)
    std::atomic<u32> prewarm_total{0}; // shaders Prewarm queued this launch (progress UI: pending of these)
    std::atomic<u64> translate_ns{0}, compile_ns{0}, create_ns{0}, cache_hits{0}, info_hits{0}, text_hits{0}; // where the time went
    std::atomic<u64> slow_ns{0}, slow_max_ns{0}; // out-of-process FXC builds (loop shaders): worker time, longest one
    std::atomic<u32> slow_built{0};
    // Waits up to `budget` for `s` to leave Pending. Shaders the game asks for go to the front of the queue and,
    // from the bytecode cache, are ready within milliseconds: a draw can wait for its shader instead of leaving a
    // hole in the frame. Returns true when it is no longer pending.
    bool WaitReady(HostShader* s, std::chrono::nanoseconds budget);
    // Creates the D3D object of a Ready shader whose bytecode was only loaded (created == false). GPU thread.
    void Realize(HostShader* s);
    ID3D11PixelShader* WithAlphaTest(HostShader* s); // (GPU thread) the pixel shader object for a draw with the alpha test on
    // Moves the cache to a new device after the old one was lost (device removed / reset): waits for any object
    // creation in flight, drops every D3D object made on the old device (vertex / pixel ones are made again at
    // their next draw, compute ones right here from their kept bytecode). Translations stay. Display thread, with
    // the GPU thread paused between draws (no Get / Realize / Tick running).
    void ResetDevice(ID3D11Device* dev);
    u32 device_resets = 0;
    std::atomic<u32> frame{0}; // Tick count, for HostShader::last_used
    u32 new_programs = 0, new_variants = 0; // first seen by a draw (not replayed by Prewarm): GPU thread
    u64 realize_ns = 0; // GPU thread time in Realize (driver shader creation)
    std::atomic<u32> realized{0};       // driver objects created by draws (the driver re-warm reads it too)
    std::atomic<u32> created_ahead{0};  // driver objects created by CreateObjectsAhead
    u32 released = 0;                   // driver objects released as unused
    std::atomic<u32> live_objects{0};   // driver objects created by draws or ahead and existing now

private:
    // urgent_only: serves only shaders the game has asked for (never the prewarm backlog), so a cold cache's
    // backlog never delays what the current frame needs.
    void Worker(bool slow, bool urgent_only = false);
    // Returns false when the shader was handed to the slow queue instead of being finished.
    bool Build(HostShader& s, bool slow);
    bool Compile(HostShader& s, const std::string& hlsl, std::string& err, bool out_of_process = false);
    bool CreateObject(HostShader& s, const std::vector<u8>& blob, std::string& err);
    fs::path CachePath(const HostShader& s, const char* target) const;
    // What the renderer needs to know about a translated shader, kept next to its bytecode so a cached vertex or
    // pixel shader is not translated again at every launch (its HLSL is only rebuilt if a variant needs it).
    fs::path InfoPath(const HostShader& s) const;
    static std::vector<u8> EncodeInfo(const shader::TranslateResult& info);
    static bool DecodeInfo(const std::vector<u8>& data, shader::TranslateResult& info);
    // The packed cache: every cached bytecode, translation info and failure marker of this translator version
    // in one append-only file (shader_cache/pack_v<N>.bin), memory-mapped at launch. Opening thousands of small
    // files cost a warm start ~30 s of worker time; the pack costs one open. The per-shader files stay as the
    // fallback (and are folded into the pack when hit).
    // PackProgram + stage index: the guest program (what shader_dump/<hash>.<vs|ps|cs>.bin holds); PackOpt: a
    // compute program's launch options (.cs.opt).
    // PackText: FXC bytecode by TextKey (HLSL text, target, compiler), the same in every translator version: carried
    // over at an update, so only programs whose HLSL changed compile again.
    // PackDxbcRef: a program's bytecode as the TextKey of its PackText entry (8 bytes; the bytecode is stored once).
    enum PackKind : u8 { PackDxbc = 1, PackInfo = 2, PackFail = 3, PackProgram = 4, PackOpt = 7, PackText = 8, PackDxbcRef = 9 };
    static u64 TextKey(u64 hlsl_hash, const char* target);
    static int StageIndex(shader::Stage s) { return s == shader::Stage::Vertex ? 0 : s == shader::Stage::Compute ? 2 : 1; }
    void OpenPack();
    // A new translator version starts with an empty pack: the guest programs and their options (the same in every
    // version) are read from the newest older pack, one sequential read instead of thousands of small files. Prewarm
    // folds them into the new pack and drops these.
    void CarryPrograms();
    std::unordered_map<u64, std::pair<int, std::vector<u8>>> carried_prog_; // hash -> stage index, program
    std::unordered_map<u64, std::vector<u8>> carried_opt_;
    u32 carried_text_ = 0; // PackText entries copied from the old pack
    bool PackGet(PackKind kind, u64 hash, std::vector<u8>& out) const;
    void PackPut(PackKind kind, u64 hash, std::span<const u8> data);
    bool HasBytecode(const HostShader& s) const;
    bool GetBytecode(const HostShader& s, std::vector<u8>& out);
    bool LoadInfoFor(const HostShader& s, shader::TranslateResult& info);
    void SaveInfoFor(const HostShader& s, const shader::TranslateResult& info);
    bool HasFailed(u64 hash) const;
    void MarkFailed(u64 hash);
    void EnsureHlsl(HostShader& base);
    void BuildVariantSource(HostShader& s); // worker: the variant's HLSL from its base's
    void AppendLine(const fs::path& file, std::string line); // any thread: appended by a background writer
    std::mutex hlsl_mutex_; // a base's HLSL (EnsureHlsl writes it; variants built on several workers copy it)

    ID3D11Device* dev_;
    bool LostNotFailed(HostShader& s, long hr); // (device_mutex_ held)
    std::shared_mutex device_mutex_; // shared: any Create*Shader on dev_; exclusive: ResetDevice
    bool setup_ = false; // the setup's shader step (build_workers > 0)
    common::U64Map<std::unique_ptr<HostShader>> shaders_;
    fs::path dump_dir_ = "shader_dump";
    fs::path cache_dir_ = "shader_cache";

    std::mutex mutex_;
    std::condition_variable cv_;
    std::unordered_set<u64> ordered_; // programs already listed in order.txt (first-use order for Prewarm)
    std::unordered_set<u64> session_seen_; // programs used this launch (session.txt; GPU thread)
    // Programs each stage (STAGE/<folder>, "" = boot / title / menus before the first stage) has used, all launches
    // merged (stages.txt: "<stage> <hash>" per line; GPU thread). The current stage, kept in step with
    // gpu::shader::StageSeq().
    std::unordered_map<std::string, std::unordered_set<u64>> stage_programs_;
    u32 stage_seq_ = ~0u;
    std::string stage_;
    void LoadStagePrograms();
    void NoteStageUse(u64 hash);
    std::vector<u64> drawn_order_;     // order.txt as read by Prewarm (CreateObjectsAhead's list)
    struct PackEntry {
        size_t offset = 0;
        u32 size = 0;
    };
    void* pack_file_ = nullptr; // HANDLE
    void* pack_map_ = nullptr;  // HANDLE
    const u8* pack_ = nullptr;
    size_t pack_size_ = 0;
    std::unordered_map<u64, PackEntry> pack_dxbc_, pack_info_, pack_prog_[3], pack_opt_, pack_text_;
    std::pair<size_t, size_t> MapPack(); // maps the pack file, indexes its entries: {end of the last entry, entries}
    std::unordered_set<u64> pack_fail_;
    mutable std::mutex pack_mutex_; // appends (and the fail set, which grows at runtime)
    FILE* pack_out_ = nullptr;
    bool overrides_ = false; // a shader_override directory exists (debug aid): only then look for overrides
    std::mutex ready_mutex_;
    std::condition_variable ready_cv_; // a shader finished (WaitReady)
    std::deque<HostShader*> queue_;
    // FXC can take minutes on some loop shaders: they compile on their own worker so nothing else waits.
    std::deque<HostShader*> slow_queue_;
    u64 queued_ = 0; // HostShader::seq of the last prewarm item (Queue)
    std::vector<std::thread> workers_;
    bool stop_ = false;

    HostShader* Queue(shader::Stage stage, u64 hash, const u8* code, size_t size, const shader::TranslateOptions* opt,
                      bool prewarm, bool persist = false);
    std::vector<std::pair<u64, VariantKey>> prewarm_variants_; // waiting for their base shader
    // Per-stage preparation (stages.txt): boot prepares the boot / title / menu programs and those most stages share;
    // each stage's own programs are prepared when it loads (its loading screen), the rest at their first use. Off
    // (everything at boot, as before) while no stage lists exist yet, or with MUA3_FULL_PREWARM=1.
    struct KnownProg {
        int stage = 0; // StageIndex
        fs::path path; // empty: in the pack
    };
    std::unordered_map<u64, KnownProg> known_files_; // every program the prewarm knows of
    std::unordered_set<u64> known_opt_files_;        // <hash>.<vs|ps|cs>.opt in the dump folder
    std::unordered_set<u64> guessed_velocity_; // motion-vector variants queued without having been drawn here
    std::vector<std::pair<u64, VariantKey>> deferred_variants_; // integer variants of programs not prepared yet
    bool staged_ = false;
    u32 prepared_seq_ = ~0u; // gpu::shader::StageSeq() last prepared
    std::unordered_set<u64> prepared_; // programs queued by the prewarm or a stage preparation
    // Queues a known program (queue) or only folds it into the pack (programs and launch options carried over from
    // an older version's pack); false when there is nothing to queue.
    bool QueueKnown(u64 hash, bool queue, std::unordered_map<u64, std::vector<u8>>* read_ahead, bool resident = true);
    void PrepareStage(const std::string& stage);
    std::unordered_set<u64> boot_set_;  // boot / title / menus and what most stages share: always resident
    bool on_demand_ = false;            // shader compiling on demand: no prewarm, no anticipation, no background workers
    bool queue_resident_ = true;        // Queue: the new shader's `resident`
    bool HasBytecodeFor(u64 hash, shader::Stage stage) const; // in the pack or its cache file
    bool ForDriver(std::vector<u8>& blob); // vertex / pixel bytecode as this graphics driver gets it (true: changed)
    bool NarrowsGmem(); // the renderer narrows compute global memory helpers (AMD by default): base kernels wait (Compile)
    u32 evicted_ = 0;                   // shaders made non-resident at stage changes (log)
    std::chrono::steady_clock::time_point prewarm_start_;
    std::atomic<bool> prewarm_reported_{true};
    std::atomic<s64> prewarm_end_ns{0}; // when the last queued shader finished (the report waits for a Present)
    bool replaying_ = false; // Tick() is recreating manifest variants
    // Strict loop shaders (AMD under Windows, MUA3_STRICT_LOOPS): loop shaders always built with FXC's optimiser, and
    // bytecode stored without it counts as missing (MapPack, GetBytecode). Decided before the pack is opened.
    bool strict_loops_ = false;
    u32 strict_dropped_ = 0; // unoptimised entries left out with no optimised one yet (MapPack)
    void DecideStrictLoops();

    // Programs the game set up (shader/anticipate.h): looked up here, so one never seen before compiles before its
    // first draw. (The game sets up all of its ~4700 programs at boot, so this says nothing about which a level draws:
    // driver objects stay created at first use.)
    void Anticipate();                             // GPU thread (Tick)
    // A different graphics driver than the one the setup prepared shaders for (shader_cache/driver.txt) starts with
    // an empty shader cache: from boot until the first level load, a low-priority thread hands the pack's vertex /
    // pixel bytecode to the driver again, a few per second; progress carries over to the next launch.
    void StartDriverRewarm();
    struct WarmBlob {
        size_t offset;
        u32 size;
        u64 hash;
    };
    void DriverRewarm(std::vector<WarmBlob> blobs, std::string version, std::unordered_set<u64> warmed);
    std::unordered_set<u64> LoadWarmed(const std::string& version, u64* saved_cache_bytes = nullptr) const;
    void SaveWarmed(const std::string& version, const std::unordered_set<u64>& set) const;
    std::thread rewarm_;
    std::atomic<bool> rewarm_stop_{false};
    // After the prewarm: the driver objects of every shader drawn in an earlier session (order.txt, variants.txt),
    // created on a low-priority thread, so a level's first frame and a return from a menu don't create dozens of
    // them on the GPU thread (85 cost a 122 ms frame).
    void CreateObjectsAhead(std::vector<HostShader*> list);
    std::thread ahead_;
    std::atomic<bool> ahead_stop_{false};
    std::atomic<bool> ahead_done_{false}; // CreateObjectsAhead returned (Tick may start another, by stage)
    std::deque<u64> anticipate_pending_;           // program addresses not looked up yet
    std::unordered_map<u64, u64> anticipate_seen_; // address -> hash of the header last looked up there
    u64 anticipate_taken_ = 0, anticipate_lookups_ = 0, anticipate_new_ = 0, anticipate_logged_ = 0;
    bool anticipating_ = false; // Get() called by Anticipate: no first-use order, quiet failures
};

// Compiles the HLSL file `in_path` for `target` (vs_5_0/ps_5_0) into DXBC at `out_path` (process entry point
// for `mua3 --compile-shader`). Returns false on compile errors (written to `out_path`.err).
bool CompileShaderFile(const char* in_path, const char* out_path, const char* target);
// `mua3 --compile-server` (child process): compiles the HLSL requests the shader cache writes to its input, until the
// input closes (protocol next to FxcServer in shader_cache.cpp).
int CompileServer();

// `mua3 --build-shaders <game dir>` (the launcher's last build step): translates and compiles every shader the game
// can use before it is first played, into shader_cache/ (current directory). The vertex and pixel programs come
// from the game's romfs/SHADER files, compute programs from the locations in known_programs (main module and
// romfs), plus the integer variants known to be drawn. Returns 0 when everything that could be built is built.
int BuildShadersAhead(const fs::path& game_dir);
// Under Wine, before the game boots: when shader_cache/driver_warmed.bin is not this graphics driver's (an install
// built on a PC and copied to a Steam Deck), the setup's shader step runs first in a hidden child, behind a progress
// window. Returns at once otherwise (and on Windows).
void PrepareDriverOnFirstStart(const fs::path& game_dir);
// `mua3 --bench-shaders [workers]` (developer check): the launch prewarm of ./shader_dump into ./shader_cache, timed
// (run it in a folder whose shader_cache is empty for a cold cache). workers 0 = the in-game worker counts.
int BenchShaders(unsigned build_workers);
// `mua3 --test-motion <shader_dump dir> [n]` (developer check): translates up to n vertex/pixel programs of the dump
// (all with n = 0), adds the motion-vector variant's edits and compiles them with the direct backend, and those
// without loops also with FXC; prints the counts and writes each failing program's HLSL and error to
// motion_test/ (current directory). Returns 0 when nothing failed to compile.
int TestMotionVectors(const fs::path& dump, int limit);
// "<vendor id> <driver version>" of the device's adapter ("" if unknown); the setup step saves it as
// shader_cache/driver.txt (a different driver starts with an empty shader cache).
std::string DriverVersion(ID3D11Device* dev);

} // namespace gpu
