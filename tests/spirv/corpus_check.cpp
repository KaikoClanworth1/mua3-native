// Host-side check of the SPIR-V generator on the game's own shaders, without a phone: harvests every vertex and
// pixel program from an installed game's romfs/SHADER (as the PC's shader build does), adds the known compute kernels
// from the main module image, translates each to the HLSL dialect and compiles that to SPIR-V. Each module is written
// to <work>/spv for spirv-val (scripts/android/corpus_check.ps1 runs it). Nothing of the game is kept in the repository:
// <work> is under build/.
//   corpus_check <romfs dir> <main module image (nsodump's main.bin)> <work dir>
#include <chrono>
#include <cstdio>
#include <map>

#include "gpu/dxbc/spirv.h"
#include "gpu/shader/harvest.h"
#include "gpu/shader/known_programs.h"
#include "gpu/shader/translator.h"

using namespace gpu;

int main(int argc, char** argv) {
    if (argc < 4)
        return 1;
    const fs::path romfs = argv[1], main_image = argv[2], work = argv[3];
    const fs::path bins = work / "bin", spv = work / "spv", bad = work / "failed";
    std::error_code ec;
    fs::create_directories(spv, ec);
    fs::create_directories(bad, ec);
    if (!fs::exists(bins) || fs::is_empty(bins)) {
        const size_t n = shader::HarvestPrograms(romfs / "SHADER", bins);
        std::printf("harvested %zu programs\n", n);
    }
    std::map<std::string, int> errors;
    size_t total = 0, untranslated = 0, failed = 0, hlsl_bytes = 0, words_total = 0;
    double ms_total = 0, ms_max = 0;
    auto build = [&](const std::string& name, shader::Stage stage, const u8* code, size_t size, const shader::TranslateOptions& base) {
        total++;
        shader::TranslateOptions opt = base;
        shader::TranslateResult r = shader::Translate(stage, code, size, opt);
        if (r.ok && (r.uses_loop || stage == shader::Stage::Compute)) {
            opt.force_lod0 = true;
            r = shader::Translate(stage, code, size, opt);
        }
        if (!r.ok) {
            untranslated++;
            return;
        }
        std::vector<u32> words;
        std::string err;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = dxbc::CompileHlslToSpirv(r.hlsl, stage == shader::Stage::Vertex ? dxbc::Stage::Vertex
                                                         : stage == shader::Stage::Compute ? dxbc::Stage::Compute : dxbc::Stage::Pixel,
                                                 words, err);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ms_total += ms, ms_max = std::max(ms_max, ms);
        hlsl_bytes += r.hlsl.size();
        if (!ok) {
            failed++;
            // (the message without its line number, so the same problem counts once)
            std::string key = err;
            if (const size_t at = key.find(" at line "); at != std::string::npos)
                if (const size_t sp = key.find(' ', at + 9); sp != std::string::npos)
                    key = key.substr(0, at) + key.substr(sp);
            if (errors[key]++ < 3)
                common::WriteFile(bad / (name + ".hlsl"), {reinterpret_cast<const u8*>(r.hlsl.data()), r.hlsl.size()});
            return;
        }
        words_total += words.size();
        common::WriteFile(spv / (name + ".spv"), {reinterpret_cast<const u8*>(words.data()), words.size() * 4});
    };
    for (const auto& e : fs::directory_iterator(bins, ec)) {
        const std::string name = e.path().filename().string();
        const bool vs = name.find(".vs.") != std::string::npos;
        const auto data = common::ReadFile(e.path());
        build(name.substr(0, name.size() - 4), vs ? shader::Stage::Vertex : shader::Stage::Fragment, data.data(), data.size(), {});
    }
    const size_t graphics = total;
    // Compute kernels: no program header in the game's data (a zeroed one goes in front), launch shape from the table.
    const auto image = common::ReadFile(main_image);
    std::map<u16, std::vector<u8>> files;
    for (const shader::KnownProgram& k : shader::KnownPrograms()) {
        if (k.stage != 2)
            continue;
        const std::vector<u8>* src = &image;
        if (k.file) {
            auto [it, fresh] = files.try_emplace(k.file);
            if (fresh)
                it->second = common::ReadFile(romfs / shader::KnownFiles()[k.file]);
            src = &it->second;
        }
        if (u64(k.offset) + k.size > src->size())
            continue;
        std::vector<u8> code(0x50 + k.size, 0);
        std::memcpy(code.data() + 0x50, src->data() + k.offset, k.size);
        shader::TranslateOptions opt;
        std::memcpy(opt.block, k.block, sizeof(opt.block));
        opt.shared_bytes = k.shared_bytes;
        if (k.cb_size && k.cb_size != shader::kUnknownCbuf && u64(k.cb_offset) + k.cb_size <= image.size()) {
            opt.cbuf1 = image.data() + k.cb_offset;
            opt.cbuf1_size = k.cb_size;
        }
        build(fmt::format("{:016x}.cs", k.hash), shader::Stage::Compute, code.data(), code.size(), opt);
    }
    std::printf("%zu vertex/pixel programs and %zu compute kernels: %zu not translated, %zu failed in the SPIR-V generator\n", graphics,
                total - graphics, untranslated, failed);
    std::printf("%.1f MB of HLSL -> %.1f MB of SPIR-V in %.1f s (slowest %.0f ms)\n", double(hlsl_bytes) / 1e6, double(words_total) * 4 / 1e6,
                ms_total / 1000.0, ms_max);
    for (auto& [msg, n] : errors)
        std::printf("  %5d x %s\n", n, msg.c_str());
    return 0;
}
