#pragma once
// SPIR-V generation for the Vulkan renderer, from the same HLSL dialect and front end as the DXBC generator
// (gpu/dxbc/spirv.cpp explains the conventions the renderer has to match).
#include <string>
#include <vector>

#include "gpu/dxbc/dxbc.h"

namespace gpu::dxbc {

// Bindings inside a stage's descriptor set, by Direct3D register number: cbuffer bN is binding N.
constexpr u32 kSpirvTextureBase = 16;  // tN (textures, typed buffers, ByteAddressBuffer)
constexpr u32 kSpirvSamplerBase = 96;  // sN
constexpr u32 kSpirvUavBase = 128;     // uN (RWByteAddressBuffer)
// The descriptor set of each stage.
constexpr u32 kSpirvVertexSet = 0, kSpirvPixelSet = 1, kSpirvComputeSet = 0;

// A resource the module declares (only those the shader uses): what the pipeline's descriptor set layout needs.
struct SpirvBinding {
    enum Kind : u8 { UniformBuffer, Texture, TexelBuffer, Sampler, ReadBuffer, WriteBuffer } kind;
    u32 binding = 0;  // in the stage's set
    u32 reg = 0;      // the Direct3D register number (b / t / s / u)
};

// Compiles `source` (entry point `main`) for `stage`. On failure returns false and sets `err`.
// `doubles`: set to the number of lines with double arithmetic. `float64`: the GPU has 64-bit floats (shaderFloat64);
// without them those lines compute in 32-bit floats (less precise).
bool CompileHlslToSpirv(const std::string& source, Stage stage, std::vector<u32>& out, std::string& err,
                        std::vector<SpirvBinding>* bindings = nullptr, u32* doubles = nullptr, bool float64 = true);

// Changes whenever the generator is built again: what a stored module is keyed with, so one made by an older
// generator is never used.
u64 SpirvGeneratorStamp();

} // namespace gpu::dxbc
