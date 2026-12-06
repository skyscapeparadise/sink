#pragma once

// Shader backgrounds: a .frag file the user picks, compiled while sink runs.
// glslang turns the GLSL into SPIR-V, which Vulkan takes as it is; for Metal
// and Direct3D, SPIRV-Cross turns it into MSL or HLSL (gpu_shader.cpp takes
// it from there). sink's own shaders go the same way.
//
// The file is written the way Shadertoy shaders are, so most of what's out
// there runs as is:
//
//     void mainImage(out vec4 fragColor, in vec2 fragCoord) { ... }
//
// with fragCoord in pixels from the bottom left, and these inputs:
//
//     vec3  iResolution   the window, in pixels (z is 1)
//     float iTime         seconds since the background started
//     float iTimeDelta    seconds since the last frame
//     float iFrameRate    frames per second
//     int   iFrame        frames drawn so far
//     vec4  iMouse        xy: the mouse, in pixels from the bottom left
//     vec4  iDate         year, month (0-11), day, seconds into the day
//
// Shadertoy's texture inputs (iChannel0-3) aren't provided. The output is
// opaque, and the background's exposure and hue shift apply to it as to
// every other kind.
//
// Pure C++: nothing here touches SDL or the GPU, so it can be tested alone.
// gpu_shader.cpp hands the result to SDL.

#include <cstdint>
#include <string>
#include <vector>

namespace user_shader {

struct Compiled {
    bool ok = false;
    std::vector<uint32_t> spirv;  // the fragment shader; entry point "main"
    std::string error;            // why not, when !ok: glslang's message, lines as in the file
};

// `source` is the .frag file's text; `name` goes in front of error messages.
Compiled compile(const std::string& source, const std::string& name);

// The steps, for sink's own shaders too. `glsl` is a whole Vulkan GLSL
// fragment shader. The bindings SDL's GPU renderer gives a custom fragment
// shader are: the vertex color at location 0 and the texture coordinate at
// location 1; samplers in set 2, uniform buffers in set 3.
bool glsl_to_spirv(const std::string& glsl, const std::string& name, std::vector<uint32_t>* spirv,
                   std::string* error);
// Metal: the fragment function is "main0". HLSL: shader model 6.0, "main".
// Both empty, with `error` set, when SPIRV-Cross can't translate it.
std::string spirv_to_msl(const std::vector<uint32_t>& spirv, std::string* error);
#if defined(_WIN32)
std::string spirv_to_hlsl(const std::vector<uint32_t>& spirv, std::string* error);
#endif

// The uniform block compile() gives the shader, as C++ lays it out. Its
// std140 layout is fixed by the order below; static_asserts in the .cpp
// check the two agree.
struct Inputs {
    float resolution[3];  // iResolution
    float time;           // iTime
    float mouse[4];       // iMouse
    float date[4];        // iDate
    float time_delta;     // iTimeDelta
    int frame;            // iFrame
    float frame_rate;     // iFrameRate
    float exposure;       // sink's: brightness scale, as for video
    float hue_degrees;    // sink's: hue rotation, as for video
    float linear_output;  // sink's: 1 when the target is linear (hdr text)
    float sdr_white;      // sink's: gpu_shader::target_sdr_white
    float pad;
};

} // namespace user_shader
