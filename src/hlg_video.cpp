#include "hlg_video.hpp"
#include "gpu_shader.hpp"

#include <iostream>
#include <string>

namespace {

// SDL's built-in vertex shader feeds it, as for hue_shift.cpp's shader. SDL
// binds the texture itself to the first sampler, which for a P010 texture is
// its luma plane alone; the chroma plane is bound to the second by the
// render state.
const char* kHlgGLSL = R"GLSL(#version 450
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 2, binding = 0) uniform sampler2D u_luma;
layout(set = 2, binding = 1) uniform sampler2D u_chroma;
layout(set = 3, binding = 0) uniform HlgUniforms {
    float full_range;       // 1: full-range codes, 0: limited (studio) range
    float linear_output;    // 1: the target is linear (scRGB), 0: sRGB
    float color_scale;      // SDR white in the target, times the exposure
    float tonemap;          // 1: compress into the target's headroom
    float tonemap_factor1;
    float tonemap_factor2;
} u;

// BT.2100 HLG, inverse OETF: signal to scene light, 0..1.
float hlg_to_scene(float e) {
    const float a = 0.17883277, b = 0.28466892, c = 0.55991073;
    return e <= 0.5 ? e * e / 3.0 : (exp((e - c) / a) + b) / 12.0;
}

float srgb_from_linear(float v) {
    return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
}

void main() {
    // P010 keeps the 10-bit code in the top of 16 bits.
    const float to_code = 65535.0 / 64.0;
    float y = texture(u_luma, v_uv).r * to_code;
    vec2 cbcr = texture(u_chroma, v_uv).rg * to_code;
    vec3 ycc = u.full_range > 0.5 ? vec3(y / 1023.0, (cbcr - 512.0) / 1023.0)
                                  : vec3((y - 64.0) / 876.0, (cbcr - 512.0) / 896.0);
    // BT.2020 non-constant luminance.
    vec3 signal = clamp(vec3(ycc.x + 1.4746 * ycc.z,
                             ycc.x - 0.16455 * ycc.y - 0.57135 * ycc.z,
                             ycc.x + 1.8814 * ycc.y), 0.0, 1.0);

    vec3 scene = vec3(hlg_to_scene(signal.r), hlg_to_scene(signal.g), hlg_to_scene(signal.b));
    // The OOTF for a 1,000-nit display (system gamma 1.2), over the 203-nit
    // reference white: 75% signal comes out at 1.0, SDR white.
    float ys = dot(scene, vec3(0.2627, 0.6780, 0.0593));
    vec3 rgb = scene * pow(max(ys, 1e-6), 0.2) * (1000.0 / 203.0);

    // SDL's "Chrome" tone mapping, in BT.2020 as SDL does it for PQ.
    if (u.tonemap > 0.5) {
        float vmax = max(rgb.r, max(rgb.g, rgb.b));
        if (vmax > 0.0) rgb *= (1.0 + u.tonemap_factor1 * vmax) / (1.0 + u.tonemap_factor2 * vmax);
    }

    rgb = vec3(dot(rgb, vec3(1.660496, -0.587656, -0.072840)),
               dot(rgb, vec3(-0.124547, 1.132895, -0.008348)),
               dot(rgb, vec3(-0.018154, -0.100597, 1.118751)));
    rgb *= u.color_scale;
    if (u.linear_output < 0.5) {
        rgb = clamp(vec3(srgb_from_linear(max(rgb.r, 0.0)), srgb_from_linear(max(rgb.g, 0.0)),
                         srgb_from_linear(max(rgb.b, 0.0))), 0.0, 1.0);
    }
    o_color = vec4(rgb, 1.0) * v_color;
}
)GLSL";

struct Uniforms {
    float full_range;
    float linear_output;
    float color_scale;
    float tonemap;
    float tonemap_factor1;
    float tonemap_factor2;
    float pad[2];
};

} // namespace

HlgVideo::~HlgVideo() {
    cleanup();
}

bool HlgVideo::init(SDL_Renderer* renderer, SDL_Texture* texture, bool full_range) {
    cleanup();
    device_ = SDL_GetGPURendererDevice(renderer);
    SDL_GPUTexture* chroma = static_cast<SDL_GPUTexture*>(
        SDL_GetPointerProperty(SDL_GetTextureProperties(texture), SDL_PROP_TEXTURE_GPU_TEXTURE_UV_POINTER, nullptr));
    if (!device_ || !chroma) {
        std::cerr << "HLG video: needs the \"" << SDL_GPU_RENDERER << "\" renderer -- HLG decoded as PQ" << std::endl;
        device_ = nullptr;
        return false;
    }

    std::string error;
    shader_ = gpu_shader::create_fragment_from_glsl(device_, kHlgGLSL, "HLG video", 2, 1, &error);
    if (!shader_) {
        std::cerr << "HLG video: " << error << " -- HLG decoded as PQ" << std::endl;
        cleanup();
        return false;
    }

    SDL_GPUSamplerCreateInfo si;
    SDL_zero(si);
    si.min_filter = SDL_GPU_FILTER_LINEAR;
    si.mag_filter = SDL_GPU_FILTER_LINEAR;
    si.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    si.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    si.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler_ = SDL_CreateGPUSampler(device_, &si);

    SDL_GPUTextureSamplerBinding binding = { chroma, sampler_ };
    SDL_GPURenderStateCreateInfo info;
    SDL_zero(info);
    info.fragment_shader = shader_;
    info.num_sampler_bindings = 1;
    info.sampler_bindings = &binding;
    state_ = sampler_ ? SDL_CreateGPURenderState(renderer, &info) : nullptr;
    if (!state_) {
        std::cerr << "HLG video: no render state (" << SDL_GetError() << ") -- HLG decoded as PQ" << std::endl;
        cleanup();
        return false;
    }

    texture_ = texture;
    full_range_ = full_range;
    headroom_ = SDL_GetFloatProperty(SDL_GetTextureProperties(texture), SDL_PROP_TEXTURE_HDR_HEADROOM_FLOAT, kHeadroom);
    std::cout << "Video Background: HLG decoded by sink's shader" << std::endl;
    return true;
}

void HlgVideo::cleanup() {
    if (state_) SDL_DestroyGPURenderState(state_);
    if (sampler_ && device_) SDL_ReleaseGPUSampler(device_, sampler_);
    if (shader_ && device_) SDL_ReleaseGPUShader(device_, shader_);
    state_ = nullptr;
    sampler_ = nullptr;
    shader_ = nullptr;
    device_ = nullptr;
    texture_ = nullptr;
}

void HlgVideo::draw(SDL_Renderer* renderer, const SDL_FRect* src, const SDL_FRect* dst) {
    // What SDL would work out for this draw: the target's color space, its
    // SDR white and its headroom (see CalculateAdvancedShaderConstants in
    // SDL_render_gpu.c), since the target may be an effect's intermediate
    // texture rather than the window.
    SDL_Colorspace colorspace;
    float white, headroom;
    if (SDL_Texture* target = SDL_GetRenderTarget(renderer)) {
        const SDL_PropertiesID p = SDL_GetTextureProperties(target);
        colorspace = static_cast<SDL_Colorspace>(
            SDL_GetNumberProperty(p, SDL_PROP_TEXTURE_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB));
        white = SDL_GetFloatProperty(p, SDL_PROP_TEXTURE_SDR_WHITE_POINT_FLOAT, 1.0f);
        headroom = SDL_GetFloatProperty(p, SDL_PROP_TEXTURE_HDR_HEADROOM_FLOAT, 0.0f);
    } else {
        const SDL_PropertiesID p = SDL_GetRendererProperties(renderer);
        colorspace = static_cast<SDL_Colorspace>(
            SDL_GetNumberProperty(p, SDL_PROP_RENDERER_OUTPUT_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB));
        white = SDL_GetFloatProperty(p, SDL_PROP_RENDERER_SDR_WHITE_POINT_FLOAT, 1.0f);
        headroom = SDL_GetFloatProperty(p, SDL_PROP_RENDERER_HDR_HEADROOM_FLOAT, 1.0f);
    }
    float scale = 1.0f;
    SDL_GetRenderColorScale(renderer, &scale);

    Uniforms u{};
    u.full_range = full_range_ ? 1.0f : 0.0f;
    u.linear_output = colorspace == SDL_COLORSPACE_SRGB_LINEAR ? 1.0f : 0.0f;
    u.color_scale = scale * white;
    if (headroom_ > headroom && headroom > 0.0f) {
        u.tonemap = 1.0f;
        u.tonemap_factor1 = headroom / (headroom_ * headroom_);
        u.tonemap_factor2 = 1.0f / headroom;
    }
    SDL_SetGPURenderStateFragmentUniforms(state_, 0, &u, sizeof(u));
    SDL_SetGPURenderState(renderer, state_);
    SDL_RenderTexture(renderer, texture_, src, dst);
    SDL_SetGPURenderState(renderer, nullptr);
}

void HlgVideo::render(HlgVideo* hlg, SDL_Renderer* renderer, SDL_Texture* texture, const SDL_FRect* src,
                      const SDL_FRect* dst) {
    if (hlg && hlg->state_ && hlg->texture_ == texture) {
        hlg->draw(renderer, src, dst);
    } else {
        SDL_RenderTexture(renderer, texture, src, dst);
    }
}
