// Host-side check of the SPIR-V generator (gpu/dxbc/spirv.cpp): compiles each HLSL file given (the translator's
// dialect, e.g. from shader_dump or shader_override) and writes <name>.spv beside the given output folder, for
// spirv-val. The stage comes from the source: numthreads = compute, "PSOut main" = pixel, else vertex.
//   spirv_check <out folder> <file.hlsl>...
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>

#include "gpu/dxbc/spirv.h"

int main(int argc, char** argv) {
    int failed = 0;
    for (int i = 2; i < argc; i++) {
        std::ifstream f(argv[i], std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        const std::string src = ss.str();
        const auto stage = src.find("numthreads") != std::string::npos ? gpu::dxbc::Stage::Compute
                           : src.find("PSOut main") != std::string::npos ? gpu::dxbc::Stage::Pixel : gpu::dxbc::Stage::Vertex;
        std::vector<u32> words;
        std::string err;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = gpu::dxbc::CompileHlslToSpirv(src, stage, words, err);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::string name = fs::path(argv[i]).filename().string();
        std::printf("%s: %s, %.1f ms, %zu bytes of source -> %zu words%s%s\n", name.c_str(), ok ? "ok" : "FAILED", ms, src.size(),
                    words.size(), ok ? "" : ": ", err.c_str());
        if (!ok) {
            failed++;
            continue;
        }
        std::ofstream o(fs::path(argv[1]) / (name + ".spv"), std::ios::binary);
        o.write(reinterpret_cast<const char*>(words.data()), std::streamsize(words.size() * 4));
    }
    return failed ? 1 : 0;
}
