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

// Compiles `source` (entry point `main`) for `stage`. On failure returns false and sets `err`.
bool CompileHlslToSpirv(const std::string& source, Stage stage, std::vector<u32>& out, std::string& err);

} // namespace gpu::dxbc
