#pragma once

#include <SDL3/SDL.h>

// Draws a 10-bit HLG video frame (a P010 texture) with sink's own shader.
//
// SDL's renderer decodes every P010 texture as PQ (HDR10), whatever transfer
// the texture says it has: it has no HLG. PQ is absolute and HLG relative,
// so an HLG picture decoded as PQ comes out many times too bright, its peak
// at 10,000 nits rather than about 1,000, and with HDR off the brights all
// clip to white. This shader decodes HLG as BT.2100 defines it, for a
// 1,000-nit display (system gamma 1.2), with HLG's reference white (75%
// signal) at SDR white, then does what SDL does with PQ from there: the same
// tone mapping when the output has less headroom than the video, the same
// BT.2020 to BT.709 conversion, and the same output scaling and encoding.
//
// PQ videos stay on SDL's path, which is right for them.
class HlgVideo {
public:
    HlgVideo() = default;
    ~HlgVideo();
    HlgVideo(const HlgVideo&) = delete;
    HlgVideo& operator=(const HlgVideo&) = delete;

    // How much brighter than SDR white HLG's peak is: 1,000 nits over the
    // 203-nit reference white. The texture's HDR headroom, for SDL's own
    // decisions about it.
    static constexpr float kHeadroom = 1000.0f / 203.0f;

    // For `texture`, a P010 texture of `renderer`'s. False, and the caller
    // draws as before, without the "gpu" renderer or if the shader doesn't
    // compile.
    bool init(SDL_Renderer* renderer, SDL_Texture* texture, bool full_range);
    void cleanup();

    // Draws the texture as SDL_RenderTexture would, onto the current render
    // target, with the render color scale (exposure) applied.
    void draw(SDL_Renderer* renderer, const SDL_FRect* src, const SDL_FRect* dst);

    // `hlg`'s draw when there is one, else SDL_RenderTexture of `texture`.
    static void render(HlgVideo* hlg, SDL_Renderer* renderer, SDL_Texture* texture, const SDL_FRect* src,
                       const SDL_FRect* dst);

private:
    SDL_GPUDevice* device_ = nullptr;  // borrowed from the renderer
    SDL_GPUShader* shader_ = nullptr;
    SDL_GPUSampler* sampler_ = nullptr;
    SDL_GPURenderState* state_ = nullptr;
    SDL_Texture* texture_ = nullptr;   // borrowed from the VideoEngine
    float headroom_ = kHeadroom;
    bool full_range_ = false;
};
