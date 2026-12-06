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

// What SDR white is in the current render target, which sink's shaders scale
// their output by, as SDL does its own drawing. It's 1 except where the target
// is a window with HDR text on a Windows HDR display: there SDL works in
// scRGB, where 1 is 80 nits and SDR white is the user's SDR brightness, 3
// for 240 nits. (On a Mac it's always 1.) A custom shader doesn't get SDL's
// scaling, so without this everything sink drew itself there came out at a
// third of the brightness. Effects' own intermediate textures are 1.
float target_sdr_white(SDL_Renderer* renderer);

} // namespace gpu_shader
