#pragma once

// A fragment shader for SDL's GPU renderer, from SPIR-V, in whichever form
// the device takes: SPIR-V itself for Vulkan, MSL for Metal, and for
// Direct3D 12, HLSL compiled to DXIL by Microsoft's shader compiler
// (dxcompiler.dll, beside sink.exe). So one GLSL source serves every backend
// (user_shader.hpp has the bindings it uses).

#include <SDL3/SDL.h>

#include <cstdint>
#include <string>
#include <vector>

namespace gpu_shader {

// nullptr, with `error` set, when the device takes none of those or the
// shader doesn't compile for it.
SDL_GPUShader* create_fragment(SDL_GPUDevice* device, const std::vector<uint32_t>& spirv, Uint32 num_samplers,
                               Uint32 num_uniform_buffers, std::string* error);

// The same from GLSL, for sink's own shaders: compiled once per process and
// kept, since every window makes its own.
SDL_GPUShader* create_fragment_from_glsl(SDL_GPUDevice* device, const char* glsl, const char* name,
                                         Uint32 num_samplers, Uint32 num_uniform_buffers, std::string* error);

} // namespace gpu_shader
