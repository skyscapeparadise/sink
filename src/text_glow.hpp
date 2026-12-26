#pragma once

// improve_contrast's glow: a soft shadow of the text's own shape, drawn
// behind it so that it reads over whatever the background is showing.
//
// The glyphs are drawn once more, as plain coverage, into a small texture;
// that is blurred across and then down, and laid over the background. Small
// because a blur has no detail to lose, which is what keeps it cheap: one
// extra pass over the text, and a few over a sixteenth or so of the window.
// No shader of its own, so it works wherever SDL's GPU renderer does.
//
// One per window, in its FontManager, which is torn down with the renderer.

#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <vector>

class TextGlow {
public:
    // One texture's worth of glyph quads, as TerminalGrid batches them.
    struct Batch {
        SDL_Texture* atlas;
        const std::vector<SDL_Vertex>& vertices;
        const std::vector<int>& indices;
    };

    ~TextGlow() { cleanup(); }

    void cleanup() {
        for (SDL_Texture** t : { &shape_, &small_[0], &small_[1] }) {
            if (*t) SDL_DestroyTexture(*t);
            *t = nullptr;
        }
        w_ = h_ = 0;
        shrink_ = 0;
        failed_ = false;
    }

    // Draws the glow for `batches` onto the current target, inside its clip.
    // `em` is the text's size in pixels; `light` glows white, for dark text;
    // `cells` keeps glyphs scrolled out of the grid from glowing.
    void draw(SDL_Renderer* renderer, const Batch* batches, int count, const SDL_Rect& cells, float em, bool light) {
        if (failed_ || cells.w <= 0 || cells.h <= 0 || em <= 0.0f) return;
        int w = 0, h = 0;
        if (!SDL_GetCurrentRenderOutputSize(renderer, &w, &h) || w <= 0 || h <= 0) return;
        const int shrink = em < 24.0f ? 1 : em < 48.0f ? 2 : 4;
        if (!prepare(renderer, w, h, shrink)) return;

        SDL_Texture* target = SDL_GetRenderTarget(renderer);
        const float s = 1.0f / shrink;

        // 1. The text's shape: its coverage, in the alpha.
        begin(renderer, shape_);
        SDL_SetRenderScale(renderer, s, s);
        const SDL_Rect clip = { cells.x, cells.y, cells.w, cells.h };
        SDL_SetRenderClipRect(renderer, &clip);
        const SDL_FColor white = { 1, 1, 1, 1 };
        for (int i = 0; i < count; ++i) {
            const Batch& b = batches[i];
            if (!b.atlas || b.vertices.empty()) continue;
            const SDL_Vertex* v = b.vertices.data();
            SDL_RenderGeometryRaw(renderer, b.atlas, &v->position.x, sizeof(SDL_Vertex), &white, 0, &v->tex_coord.x,
                                  sizeof(SDL_Vertex), static_cast<int>(b.vertices.size()), b.indices.data(),
                                  static_cast<int>(b.indices.size()), sizeof(int));
        }
        SDL_SetRenderClipRect(renderer, nullptr);
        SDL_SetRenderScale(renderer, 1.0f, 1.0f);

        // 2. Halved, then blurred across and down.
        begin(renderer, small_[0]);
        SDL_RenderTexture(renderer, shape_, nullptr, nullptr);
        const float sigma = kRadius * em / (shrink * 2.0f);
        blur(renderer, small_[0], small_[1], sigma, true);
        blur(renderer, small_[1], small_[0], sigma, false);

        // 3. Over the background: more than once, which fills in close to the
        // letters and still fades to nothing away from them. Blending in
        // linear light, as HDR text's renderer does, darkens less for the
        // same alpha, so that takes it more times.
        SDL_SetRenderTarget(renderer, target);
        const bool linear = SDL_GetNumberProperty(SDL_GetRendererProperties(renderer),
                                                  SDL_PROP_RENDERER_OUTPUT_COLORSPACE_NUMBER,
                                                  SDL_COLORSPACE_SRGB) == SDL_COLORSPACE_SRGB_LINEAR;
        SDL_SetTextureBlendMode(small_[0], SDL_BLENDMODE_BLEND);
        const float c = light ? 1.0f : 0.0f;
        quads_.clear();
        indices_.clear();
        for (int i = 0; i < (linear ? 2 * kLayers : kLayers); ++i) {
            quad(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), { c, c, c, kStrength });
        }
        SDL_RenderGeometry(renderer, small_[0], quads_.data(), static_cast<int>(quads_.size()), indices_.data(),
                           static_cast<int>(indices_.size()));
    }

private:
    static constexpr float kRadius = 0.20f;    // the blur's sigma, in ems
    static constexpr float kStrength = 0.85f;  // one layer's opacity
    static constexpr int kLayers = 3;

    SDL_Texture* shape_ = nullptr;
    SDL_Texture* small_[2] = { nullptr, nullptr };
    int w_ = 0, h_ = 0, shrink_ = 0;
    bool failed_ = false;  // this renderer can't; the text goes without
    std::vector<SDL_Vertex> quads_;
    std::vector<int> indices_;

    // Adds alpha to alpha and leaves the color alone: a blur is a weighted
    // sum of the texture moved about.
    static SDL_BlendMode sum_alpha() {
        return SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_ADD,
                                          SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_ADD);
    }

    bool prepare(SDL_Renderer* renderer, int w, int h, int shrink) {
        if (shape_ && w == w_ && h == h_ && shrink == shrink_) return true;
        cleanup();
        auto make = [&](int by) {
            SDL_Texture* t = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_TARGET,
                                               std::max(1, (w + by - 1) / by), std::max(1, (h + by - 1) / by));
            if (t) SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
            return t;
        };
        shape_ = make(shrink);
        small_[0] = make(shrink * 2);
        small_[1] = make(shrink * 2);
        // The software renderer has no blend mode of its own making.
        if (!shape_ || !small_[0] || !small_[1] || !SDL_SetTextureBlendMode(shape_, SDL_BLENDMODE_NONE) ||
            !SDL_SetTextureBlendMode(small_[1], sum_alpha())) {
            cleanup();
            failed_ = true;
            return false;
        }
        w_ = w;
        h_ = h;
        shrink_ = shrink;
        return true;
    }

    // White and clear: the color stays white throughout, so that the last
    // step can tint it to black or leave it.
    static void begin(SDL_Renderer* renderer, SDL_Texture* t) {
        SDL_SetRenderTarget(renderer, t);
        SDL_SetRenderDrawColor(renderer, 255, 255, 255, 0);
        SDL_RenderClear(renderer);
    }

    void quad(float x, float y, float w, float h, const SDL_FColor& color) {
        const int base = static_cast<int>(quads_.size());
        quads_.push_back({ { x, y }, color, { 0, 0 } });
        quads_.push_back({ { x + w, y }, color, { 1, 0 } });
        quads_.push_back({ { x, y + h }, color, { 0, 1 } });
        quads_.push_back({ { x + w, y + h }, color, { 1, 1 } });
        for (int i : { 0, 1, 2, 2, 1, 3 }) indices_.push_back(base + i);
    }

    // A Gaussian in one direction. Each quad past the middle one lands
    // between two texels, so that the texture filter adds up both at once.
    void blur(SDL_Renderer* renderer, SDL_Texture* from, SDL_Texture* to, float sigma, bool across) {
        begin(renderer, to);
        SDL_SetTextureBlendMode(from, sum_alpha());
        const int reach = std::max(2, static_cast<int>(std::ceil(sigma * 2.5f)));
        auto weight = [&](int i) { return std::exp(-0.5f * i * i / (sigma * sigma)); };
        float total = weight(0);
        for (int i = 1; i <= reach + 1; ++i) total += 2.0f * weight(i);
        float w = 0.0f, h = 0.0f;
        SDL_GetTextureSize(from, &w, &h);
        quads_.clear();
        indices_.clear();
        quad(0, 0, w, h, { 1, 1, 1, weight(0) / total });
        for (int i = 1; i <= reach; i += 2) {
            const float a = weight(i), b = weight(i + 1);
            const float at = i + b / (a + b);
            for (float side : { -at, at }) {
                quad(across ? side : 0.0f, across ? 0.0f : side, w, h, { 1, 1, 1, (a + b) / total });
            }
        }
        SDL_RenderGeometry(renderer, from, quads_.data(), static_cast<int>(quads_.size()), indices_.data(),
                           static_cast<int>(indices_.size()));
    }
};
