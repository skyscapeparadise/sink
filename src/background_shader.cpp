#include "background_shader.hpp"

#include "gpu_shader.hpp"

#include <string>
#include <vector>

#include <cmath>
#include <cstring>
#include <iostream>

namespace {

#if !defined(__APPLE__)
// The shader, once for every backend (gpu_shader.cpp). The Metal one below
// is the same shader, written for Metal by hand; macOS keeps it until the
// translated one has been timed against it there.
const char* kBackgroundGLSL = R"GLSL(#version 450
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
// The gel's noise lattice (see BackgroundShader::init), drawn with
// wrapping on.
layout(set = 2, binding = 0) uniform sampler2D u_lattice;
layout(set = 3, binding = 0) uniform BgUniforms {
    vec2 size;          // window, in points
    float time;         // gel churn, seconds
    float mode;         // 0 gradient, 1 gel
    float angle;        // gradient direction, radians
    float count;        // gradient stops
    float linear_mode;  // 1 when the target is linear (hdr text)
    float exposure;
    float hue;          // degrees
    float sdr_white;    // gpu_shader::target_sdr_white
    float pad1, pad2;
    vec4 colors[8];     // sRGB
} u;

// ---- the gel: photoscoping's nebula ---------------------------------------

float hash12(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

// Value noise on a lattice of random values held in a 256x256 texture: one
// gather fetches all four corners of a cell, and the gel evaluates this 30
// times a pixel.
float value_noise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 w = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    // Sampling exactly between texel centres i+0.5 and i+1.5 gathers texels
    // i and i+1 on each axis, returned as (i,i+1y), (i+1x,i+1y), (i+1x,i), (i,i).
    vec4 g = textureGather(u_lattice, (i + 1.0) / 256.0);
    float a = g.w, b = g.z, c = g.x, d = g.y;
    return mix(mix(a, b, w.x), mix(c, d, w.x), w.y);
}

// Rotating between octaves keeps the lattice from lining up into streaks.
const mat2 kOctave = mat2(vec2(0.80, 0.60), vec2(-0.60, 0.80));

float fbm(vec2 p) {
    float sum = 0.0;
    float amp = 0.5;
    for (int i = 0; i < 6; ++i) {
        sum += amp * value_noise(p);
        p = kOctave * p * 2.03 + vec2(17.1, 9.2);
        amp *= 0.5;
    }
    return sum / 0.984;
}

// Sparse stars, each breathing slowly at a rate of its own.
float stars(vec2 px, float cell, float density, float t) {
    vec2 c = floor(px / cell);
    float h = hash12(c + 71.3);
    if (h > density) return 0.0;
    vec2 at = (vec2(hash12(c + 3.1), hash12(c + 9.7)) * 0.8 + 0.1) * cell;
    float d = length(px - c * cell - at);
    float twinkle = 0.4 + 0.6 * hash12(c + 23.9);
    float breath = 0.7 + 0.3 * sin(t * (0.4 + 1.2 * hash12(c + 5.5)) + 6.2832 * hash12(c + 41.0));
    return twinkle * breath * exp(-d * d * 1.6);
}

// Measured in points from the window's top-right corner, so resizing
// uncovers more of the same sky rather than stretching it.
vec3 gel(vec2 uv) {
    vec2 px = vec2(uv.x * u.size.x - u.size.x, uv.y * u.size.y);
    vec2 p = px / 300.0 + vec2(3.7, 1.9);
    float t = u.time;

    vec2 q = vec2(fbm(p + vec2(0.021, 0.013) * t),
                  fbm(p + vec2(5.2, 1.3) - vec2(0.017, 0.024) * t));
    vec2 r = vec2(fbm(p + 3.2 * q + vec2(1.7, 9.2) + vec2(-0.032, 0.041) * t),
                  fbm(p + 3.2 * q + vec2(8.3, 2.8) + vec2(0.038, -0.027) * t));
    float f = fbm(p + 3.0 * r + vec2(0.009, -0.006) * t);

    // Light gathers near the top and falls away to the bottom.
    vec2 n = px / max(u.size.y, 1.0);
    float fall = 1.0 - smoothstep(0.05, 1.05, n.y);
    vec2 g = (n - vec2(-0.30, 0.28)) * vec2(1.5, 2.1);
    float glow = exp(-dot(g, g));

    vec3 kVoid = u.colors[0].rgb, kDeep = u.colors[1].rgb, kPlum = u.colors[2].rgb;
    vec3 kOrchid = u.colors[3].rgb, kVeil = u.colors[4].rgb;

    vec3 col = kVoid;
    col = mix(col, kDeep, clamp(f * f * 2.2, 0.0, 1.0) * (0.35 + 0.65 * fall));
    col = mix(col, kPlum, clamp(length(q) * 0.9 - 0.35, 0.0, 1.0) * fall * (0.4 + 0.6 * glow));
    col = mix(col, kOrchid, smoothstep(0.55, 0.95, f) * glow * fall);
    col += kVeil * pow(smoothstep(0.62, 1.0, f * (0.6 + 0.6 * r.x)), 3.0) * glow * 0.45;

    // Dust lanes where the warp folds over itself.
    float lane = smoothstep(0.30, 0.62, r.y) * 0.65 + 0.35;
    col *= mix(1.0, lane, 0.85 * fall);

    float s = stars(px, 46.0, 0.10, t) + 0.6 * stars(px + 400.0, 23.0, 0.05, t);
    col += vec3(0.85, 0.80, 1.0) * s * (1.0 - smoothstep(0.35, 0.8, f)) * 0.55;
    return col;
}

// ---- the gradient -----------------------------------------------------------

vec3 gradient(vec2 uv) {
    vec2 dir = vec2(cos(u.angle), sin(u.angle));
    vec2 pt = (uv - 0.5) * u.size;
    // Scaled so the far corners land exactly on the first and last stop.
    float reach = 0.5 * (abs(u.size.x * dir.x) + abs(u.size.y * dir.y));
    float t = clamp(dot(pt, dir) / max(reach, 1.0) * 0.5 + 0.5, 0.0, 1.0);
    int n = max(int(u.count), 1);
    if (n == 1) return u.colors[0].rgb;
    float seg = t * float(n - 1);
    int i = min(int(seg), n - 2);
    return mix(u.colors[i].rgb, u.colors[i + 1].rgb, seg - float(i));
}

void main() {
    vec3 col = u.mode > 0.5 ? gel(v_uv) : gradient(v_uv);

    // Hue rotation and exposure, as the video background gets them.
    float a = u.hue * 0.0174532925;
    float cosA = cos(a), sinA = sin(a);
    mat3 m = mat3(
        vec3(0.213 + cosA*0.787 - sinA*0.213, 0.213 - cosA*0.213 + sinA*0.143, 0.213 - cosA*0.213 - sinA*0.787),
        vec3(0.715 - cosA*0.715 - sinA*0.715, 0.715 + cosA*0.285 + sinA*0.140, 0.715 - cosA*0.715 + sinA*0.715),
        vec3(0.072 - cosA*0.072 + sinA*0.928, 0.072 - cosA*0.072 - sinA*0.283, 0.072 + cosA*0.928 + sinA*0.072));
    col = clamp(m * col, 0.0, 1.0) * u.exposure;

    // Dither: dark gradients band visibly in 8 bits without it.
    vec2 frag = gl_FragCoord.xy;
    float dither = (hash12(frag) + hash12(frag.yx + 7.0) - 1.0) / 255.0;
    col = clamp(col + dither, 0.0, 1.0);
    if (u.linear_mode > 0.5) col = pow(col, vec3(2.2));
    col *= u.sdr_white;
    // SDL's vertex color is opaque white here. Read anyway, so Direct3D
    // finds both of the vertex shader's outputs read (user_shader.cpp).
    o_color = vec4(col, v_color.a);
}
)GLSL";
#endif

#if defined(__APPLE__)
// Same shader ABI as hue_shift.cpp: SDL's built-in vertex shader feeds
// locn0 (color) and locn1 (texcoord); uniforms at buffer(0); entry "main0".
const char* kBackgroundMSL = R"MSL(
#include <metal_stdlib>
#include <simd/simd.h>
using namespace metal;

struct main0_out { float4 out_var_SV_Target [[color(0)]]; };
struct main0_in {
    float4 in_var_COLOR0 [[user(locn0)]];
    float2 in_var_TEXCOORD0 [[user(locn1)]];
};

struct BgUniforms {
    float2 size;        // window, in points
    float time;         // gel churn, seconds
    float mode;         // 0 gradient, 1 gel
    float angle;        // gradient direction, radians
    float count;        // gradient stops
    float linear_mode;  // 1 when the target is linear (hdr text)
    float exposure;
    float hue;          // degrees
    float sdr_white;    // gpu_shader::target_sdr_white
    float pad1, pad2;
    float4 colors[8];   // sRGB
};

// ---- the gel: photoscoping's nebula ---------------------------------------

float hash12(float2 p) {
    float3 p3 = fract(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

// Value noise on a lattice of random values held in a 256x256 texture (see
// BackgroundShader::init), instead of hashing each corner. One gather fetches
// all four corners of a cell, where four hash12 calls computed them, and the
// gel evaluates this 30 times a pixel. The interpolation is the same quintic,
// so the noise has the same character; only the random values differ.
constexpr sampler kLattice(coord::normalized, address::repeat, filter::nearest);

float value_noise(float2 p, texture2d<float> lattice) {
    float2 i = floor(p);
    float2 f = fract(p);
    float2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    // Sampling exactly between texel centres i+0.5 and i+1.5 gathers texels
    // i and i+1 on each axis, returned as (i,i+1y), (i+1x,i+1y), (i+1x,i), (i,i).
    float4 g = lattice.gather(kLattice, (i + 1.0) / 256.0);
    float a = g.w, b = g.z, c = g.x, d = g.y;
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

// Rotating between octaves keeps the lattice from lining up into streaks.
constant float2x2 kOctave = float2x2(float2(0.80, 0.60), float2(-0.60, 0.80));

float fbm(float2 p, texture2d<float> lattice) {
    float sum = 0.0;
    float amp = 0.5;
    for (int i = 0; i < 6; ++i) {
        sum += amp * value_noise(p, lattice);
        p = kOctave * p * 2.03 + float2(17.1, 9.2);
        amp *= 0.5;
    }
    return sum / 0.984;
}

// Sparse stars, each breathing slowly at a rate of its own.
float stars(float2 px, float cell, float density, float t) {
    float2 c = floor(px / cell);
    float h = hash12(c + 71.3);
    if (h > density) return 0.0;
    float2 at = (float2(hash12(c + 3.1), hash12(c + 9.7)) * 0.8 + 0.1) * cell;
    float d = length(px - c * cell - at);
    float twinkle = 0.4 + 0.6 * hash12(c + 23.9);
    float breath = 0.7 + 0.3 * sin(t * (0.4 + 1.2 * hash12(c + 5.5)) + 6.2832 * hash12(c + 41.0));
    return twinkle * breath * exp(-d * d * 1.6);
}

// Measured in points from the window's top-right corner, so resizing
// uncovers more of the same sky rather than stretching it.
float3 gel(float2 uv, constant BgUniforms& u, texture2d<float> lattice) {
    float2 px = float2(uv.x * u.size.x - u.size.x, uv.y * u.size.y);
    float2 p = px / 300.0 + float2(3.7, 1.9);
    float t = u.time;

    float2 q = float2(fbm(p + float2(0.021, 0.013) * t, lattice),
                      fbm(p + float2(5.2, 1.3) - float2(0.017, 0.024) * t, lattice));
    float2 r = float2(fbm(p + 3.2 * q + float2(1.7, 9.2) + float2(-0.032, 0.041) * t, lattice),
                      fbm(p + 3.2 * q + float2(8.3, 2.8) + float2(0.038, -0.027) * t, lattice));
    float f = fbm(p + 3.0 * r + float2(0.009, -0.006) * t, lattice);

    // Light gathers near the top and falls away to the bottom.
    float2 n = px / max(u.size.y, 1.0);
    float fall = 1.0 - smoothstep(0.05, 1.05, n.y);
    float2 g = (n - float2(-0.30, 0.28)) * float2(1.5, 2.1);
    float glow = exp(-dot(g, g));

    float3 kVoid = u.colors[0].rgb, kDeep = u.colors[1].rgb, kPlum = u.colors[2].rgb;
    float3 kOrchid = u.colors[3].rgb, kVeil = u.colors[4].rgb;

    float3 col = kVoid;
    col = mix(col, kDeep, clamp(f * f * 2.2, 0.0, 1.0) * (0.35 + 0.65 * fall));
    col = mix(col, kPlum, clamp(length(q) * 0.9 - 0.35, 0.0, 1.0) * fall * (0.4 + 0.6 * glow));
    col = mix(col, kOrchid, smoothstep(0.55, 0.95, f) * glow * fall);
    col += kVeil * pow(smoothstep(0.62, 1.0, f * (0.6 + 0.6 * r.x)), 3.0) * glow * 0.45;

    // Dust lanes where the warp folds over itself.
    float lane = smoothstep(0.30, 0.62, r.y) * 0.65 + 0.35;
    col *= mix(1.0, lane, 0.85 * fall);

    float s = stars(px, 46.0, 0.10, t) + 0.6 * stars(px + 400.0, 23.0, 0.05, t);
    col += float3(0.85, 0.80, 1.0) * s * (1.0 - smoothstep(0.35, 0.8, f)) * 0.55;
    return col;
}

// ---- the gradient -----------------------------------------------------------

float3 gradient(float2 uv, constant BgUniforms& u) {
    float2 dir = float2(cos(u.angle), sin(u.angle));
    float2 pt = (uv - 0.5) * u.size;
    // Scaled so the far corners land exactly on the first and last stop.
    float reach = 0.5 * (abs(u.size.x * dir.x) + abs(u.size.y * dir.y));
    float t = clamp(dot(pt, dir) / max(reach, 1.0) * 0.5 + 0.5, 0.0, 1.0);
    int n = max(int(u.count), 1);
    if (n == 1) return u.colors[0].rgb;
    float seg = t * float(n - 1);
    int i = min(int(seg), n - 2);
    return mix(u.colors[i].rgb, u.colors[i + 1].rgb, seg - float(i));
}

fragment main0_out main0(main0_in in [[stage_in]],
                         constant BgUniforms& u [[buffer(0)]],
                         texture2d<float> u_texture [[texture(0)]],
                         sampler u_sampler [[sampler(0)]],
                         float4 frag [[position]])
{
    main0_out out = {};
    float2 uv = in.in_var_TEXCOORD0;
    float3 col = u.mode > 0.5 ? gel(uv, u, u_texture) : gradient(uv, u);

    // Hue rotation and exposure, as the video background gets them.
    float a = u.hue * 0.0174532925;
    float cosA = cos(a), sinA = sin(a);
    float3x3 m = float3x3(
        float3(0.213 + cosA*0.787 - sinA*0.213, 0.213 - cosA*0.213 + sinA*0.143, 0.213 - cosA*0.213 - sinA*0.787),
        float3(0.715 - cosA*0.715 - sinA*0.715, 0.715 + cosA*0.285 + sinA*0.140, 0.715 - cosA*0.715 + sinA*0.715),
        float3(0.072 - cosA*0.072 + sinA*0.928, 0.072 - cosA*0.072 - sinA*0.283, 0.072 + cosA*0.928 + sinA*0.072));
    col = clamp(m * col, 0.0, 1.0) * u.exposure;

    // Dither: dark gradients band visibly in 8 bits without it.
    float dither = (hash12(frag.xy) + hash12(frag.yx + 7.0) - 1.0) / 255.0;
    col = clamp(col + dither, 0.0, 1.0);
    if (u.linear_mode > 0.5) col = pow(col, float3(2.2));
    out.out_var_SV_Target = float4(col, 1.0);
    return out;
}
)MSL";
#endif

struct Uniforms {
    float size[2];
    float time, mode, angle, count, linear_mode, exposure, hue;
    float sdr_white;  // only the GLSL shader reads it: on a Mac it's 1
    float pad[2];
    float colors[8][4];
};
static_assert(sizeof(Uniforms) == 48 + 128, "must match BgUniforms in the shader");

} // namespace

BackgroundShader::~BackgroundShader() { cleanup(); }

bool BackgroundShader::init(SDL_Renderer* renderer, bool linear_colorspace) {
    cleanup();
    linear_colorspace_ = linear_colorspace;
    device_ = SDL_GetGPURendererDevice(renderer);
#if !defined(__APPLE__)
    std::string error;
    shader_ = gpu_shader::create_fragment_from_glsl(device_, kBackgroundGLSL, "background", 1, 1, &error);
    if (!shader_) {
        std::cerr << "Background shader: " << error << " -- gradient and gel backgrounds fall back to a solid color"
                  << std::endl;
        device_ = nullptr;
        return false;
    }
#else
    if (!device_ || !(SDL_GetGPUShaderFormats(device_) & SDL_GPU_SHADERFORMAT_MSL)) {
        std::cerr << "Background shader: needs the GPU renderer with MSL -- gradient and gel backgrounds "
                     "fall back to a solid color" << std::endl;
        device_ = nullptr;
        return false;
    }

    SDL_GPUShaderCreateInfo info;
    SDL_zero(info);
    info.format = SDL_GPU_SHADERFORMAT_MSL;
    info.code = reinterpret_cast<const Uint8*>(kBackgroundMSL);
    info.code_size = std::strlen(kBackgroundMSL);
    info.entrypoint = "main0";
    info.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    info.num_samplers = 1;
    info.num_uniform_buffers = 1;
    shader_ = SDL_CreateGPUShader(device_, &info);
    if (!shader_) {
        std::cerr << "Background shader: failed to compile: " << SDL_GetError() << std::endl;
        device_ = nullptr;
        return false;
    }
#endif

    SDL_GPURenderStateCreateInfo state_info;
    SDL_zero(state_info);
    state_info.fragment_shader = shader_;
    state_ = SDL_CreateGPURenderState(renderer, &state_info);
    if (!state_) {
        std::cerr << "Background shader: failed to create render state: " << SDL_GetError() << std::endl;
        cleanup();
        return false;
    }

    // The gel's noise lattice: 256x256 random values in the red channel, from
    // a fixed seed so the gel is the same on every run. It's also what the
    // full-window draw is drawn with; the gradient ignores it.
    //
    // With linear output (HDR text), SDL's GPU renderer gives 8-bit RGBA
    // textures an sRGB format, so the hardware gamma-decodes every read: the
    // random values arrived squashed toward zero and the gel went nearly
    // black (measured: the shader saw decode(v) where it should see v). So in
    // that mode each value is stored sRGB-encoded, and the decode gives it
    // back -- the same lattice, and the same gel, in both modes. (A 16-bit
    // format, which SDL doesn't remap, isn't the way round it: SDL converts
    // that one on upload, and the values came out wrong in SDR as well.)
    white_ = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, 256, 256);
    if (white_) {
        auto srgb_encode = [](double v) {
            return v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055;
        };
        std::vector<Uint32> lattice(256 * 256);
        uint32_t x = 0x9E3779B9u;
        for (Uint32& v : lattice) {
            x ^= x << 13; x ^= x >> 17; x ^= x << 5;  // xorshift32
            Uint32 r = x & 0xFFu;
            if (linear_colorspace) r = static_cast<Uint32>(std::lround(255.0 * srgb_encode(r / 255.0)));
            v = 0xFF000000u | r;  // red = the random value, opaque
        }
        SDL_UpdateTexture(white_, nullptr, lattice.data(), 256 * sizeof(Uint32));
    } else {
        cleanup();
        return false;
    }
    return true;
}

void BackgroundShader::cleanup() {
    if (white_) {
        SDL_DestroyTexture(white_);
        white_ = nullptr;
    }
    if (state_) {
        SDL_DestroyGPURenderState(state_);
        state_ = nullptr;
    }
    if (shader_ && device_) SDL_ReleaseGPUShader(device_, shader_);
    shader_ = nullptr;
    device_ = nullptr;
}

void BackgroundShader::draw(SDL_Renderer* renderer, const Params& p) {
    if (!state_ || !white_) return;
    Uniforms u;
    std::memset(&u, 0, sizeof(u));
    u.size[0] = p.logical_w;
    u.size[1] = p.logical_h;
    u.time = p.time;
    u.mode = static_cast<float>(p.mode);
    u.angle = p.angle_degrees * 3.14159265f / 180.0f;
    u.count = static_cast<float>(p.count);
    u.linear_mode = linear_colorspace_ ? 1.0f : 0.0f;
    u.exposure = p.exposure;
    u.hue = p.hue_degrees;
    u.sdr_white = gpu_shader::target_sdr_white(renderer);
    for (int i = 0; i < 8; ++i) {
        u.colors[i][0] = p.colors[i].r;
        u.colors[i][1] = p.colors[i].g;
        u.colors[i][2] = p.colors[i].b;
        u.colors[i][3] = 1.0f;
    }
    SDL_SetGPURenderStateFragmentUniforms(state_, 0, &u, sizeof(u));
    SDL_SetGPURenderState(renderer, state_);
#if !defined(__APPLE__)
    // The lattice repeats: the noise reads it far past its edges. (The Metal
    // shader declares a sampler of its own that does.)
    SDL_SetRenderTextureAddressMode(renderer, SDL_TEXTURE_ADDRESS_WRAP, SDL_TEXTURE_ADDRESS_WRAP);
#endif
    SDL_RenderTexture(renderer, white_, nullptr, nullptr);
#if !defined(__APPLE__)
    SDL_SetRenderTextureAddressMode(renderer, SDL_TEXTURE_ADDRESS_AUTO, SDL_TEXTURE_ADDRESS_AUTO);
#endif
    SDL_SetGPURenderState(renderer, nullptr);
}
