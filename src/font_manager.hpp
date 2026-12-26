#pragma once

#include "text_glow.hpp"

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct GlyphInfo {
    SDL_FRect src_rect;  // Location of the glyph on the atlas texture
    float advance;       // Horizontal spacing
    bool is_color = false; // True if this is a color emoji (no foreground tint)
    // Which texture src_rect is in: get_dynamic_atlas_texture(), or
    // get_atlas_texture(). Not to be guessed from the character: one no font
    // has comes back as the ASCII atlas's space.
    bool in_dynamic_atlas = false;
};

class FontManager {
public:
    FontManager();
    ~FontManager();

    bool initialize();
    void cleanup();

    // `font` is a path or a font name (see set_font_lookup).
    // `named_instance` picks one of a variable font's named styles, counting
    // from 1 in the font's own order (Mona Sans: 1 ExtraLight ... 4 Medium ...
    // 8 Black). 0 takes the file's default, which for a variable font is
    // whatever its designer put first. A font without that style opens at its
    // default instead.
    bool load_font(SDL_Renderer* renderer, const std::string& font, float font_size, bool bold = false,
                   int named_instance = 0);

    // Row height as a multiple of the font size: 1.0 is one em, the compact
    // spacing terminals default to; fonts whose own line height is taller
    // (Monaspace Neon 1.400's is 1.145 em) are centered in it. 0, the
    // default, uses the font's own line height -- what the Settings window
    // lays its text out by. Takes effect at the next load_font.
    void set_line_height(float multiple) { line_height_ = multiple; }
    float line_height() const { return line_height_; }

    // The bundled Monaspace Neon, consulted first when the configured font
    // has no glyph for a codepoint, so a user's own typeface borrows sink's
    // before any system face. Set once at startup, before any load_font();
    // an empty path (nothing bundled) just leaves it out of the chain.
    static void set_bundled_fallback_path(const std::string& path) { bundled_fallback_path_ = path; }

    // Fonts can be given by name as well as by path. A lookup turns a name
    // into the file and the face within it (system_fonts.hpp); set
    // once at startup. Without one, only paths open.
    struct NamedFont {
        std::string path;
        std::string family;  // the face to use when the file holds several
        std::string style;
        int face = -1;       // or its index, when the lookup knows it
    };
    using FontLookup = std::function<std::optional<NamedFont>(const std::string& name)>;
    static void set_font_lookup(FontLookup lookup) { font_lookup_ = std::move(lookup); }

    // The system's own fallback: a font that has a codepoint nothing in the
    // chain below covers (DirectWrite's on Windows, fontconfig's on Linux). Asked once per such
    // codepoint; what it finds joins the chain. Optional.
    using FallbackLookup = std::function<std::optional<NamedFont>(char32_t codepoint)>;
    static void set_fallback_lookup(FallbackLookup lookup) { fallback_lookup_ = std::move(lookup); }

    // Whether `font` -- a path, or a name the lookup knows -- can be opened.
    static bool can_open(const std::string& font);

    SDL_Texture* get_atlas_texture() const { return atlas_texture_; }
    SDL_Texture* get_dynamic_atlas_texture() const { return dynamic_atlas_texture_; }

    // `cell_bold`/`cell_italic` select which of the 4 synthetic style
    // variants (regular/bold/italic/bold-italic) to rasterize from -- all
    // opened from the same font file the user configured, styled via
    // TTF_SetFontStyle, since sink only takes one font path rather than a
    // family of weight-specific files.
    const GlyphInfo* get_glyph(SDL_Renderer* renderer, char32_t codepoint, bool cell_bold = false, bool cell_italic = false) const;

    // A grapheme cluster -- several codepoints that form one visible character
    // -- rasterized as a unit. TTF_RenderText_Blended shapes the whole UTF-8
    // string through HarfBuzz, which is what puts a combining mark over its
    // base and turns a ZWJ sequence into the single emoji it denotes. Doing
    // that per codepoint, which is all get_glyph() can do, produces the pieces
    // side by side instead.
    //
    // Cached by the cluster's bytes rather than a codepoint, since that is the
    // identity here. Returns null if the cluster will not rasterize, and the
    // caller falls back to drawing the base character alone.
    const GlyphInfo* get_cluster_glyph(SDL_Renderer* renderer, const std::string& utf8,
                                       bool cell_bold = false, bool cell_italic = false) const;

    // Same codepoint, rasterized from a font instance loaded at ~2x point
    // size, for ligature substitute glyphs (e.g. "->" drawn as a single
    // arrow) that need to visually span two character cells. Terminal_grid
    // stretches whatever glyph it gets to fit that 2-cell span; feeding it
    // one that's already roughly the right size means that stretch is a
    // near-1:1 blit instead of a ~2x upscale, which is what was making
    // ligatures look soft/blurry compared to normal glyphs.
    const GlyphInfo* get_ligature_glyph(SDL_Renderer* renderer, char32_t codepoint) const;

    // Whether the configured font itself draws this ligature substitute.
    // Without it the pair is left as its two characters: a substitute from a
    // fallback face would not match, and the regular face has nothing but a
    // missing-glyph box (Monaspace Neon has no U+226B, so Python's ">>>"
    // showed one).
    bool has_ligature_glyph(char32_t codepoint) const;

    // Opens a frame for the glyph atlas. Only the reset budget is per-frame;
    // cached glyphs are untouched and survive across frames as before --
    // unless the last frame wanted more distinct glyphs than the atlas holds,
    // in which case the atlas grows here, before this frame's drawing takes
    // hold of the texture (see grow_pending_).
    void begin_frame(SDL_Renderer* renderer) const;
    int dynamic_atlas_size() const { return dynamic_atlas_size_; }

    // The shadow improve_contrast draws behind text. Here because its
    // textures come and go with the renderer, as the atlases do.
    TextGlow& glow() const { return glow_; }

    float get_cell_width() const { return cell_width_; }
    float get_cell_height() const { return cell_height_; }

private:
    // 4 style variants, all opened from the same font file/size the user
    // configured (styled via TTF_SetFontStyle) since sink takes one font
    // path rather than a family of weight-specific files. font_ (regular)
    // is what cell metrics, the emoji fallback, and the ligature companion
    // instance are all still keyed off of.
    TTF_Font* font_ = nullptr;
    TTF_Font* font_bold_ = nullptr;
    TTF_Font* font_italic_ = nullptr;
    TTF_Font* font_bold_italic_ = nullptr;
    TTF_Font* emoji_font_ = nullptr;

    // Faces consulted, in order, when the configured font has no glyph for a
    // codepoint. Before this existed the chain was just the configured
    // font then Apple Color Emoji, and anything neither covered fell back to a
    // space -- so with the bundled Monaspace Neon (779 glyphs, no box-drawing
    // block) every ncurses frame, every DEC Special Graphics line and all CJK
    // rendered as blank cells.
    //
    // The bundled Monaspace Neon comes first (unless it is the configured
    // font): it is what sink is designed around and covers box drawing,
    // powerline and most symbols. Menlo follows: monospaced, metrically
    // close, with the arrows Neon lacks. Apple Symbols fills in braille and
    // the remaining math and technical symbols. The CJK face follows, then emoji, which stays last because it is the only
    // colour font and the only one whose glyphs are square rather than
    // cell-shaped.
    //
    // On Windows the chain is Consolas, Segoe UI Symbol and Microsoft YaHei
    // for the same purposes, Segoe UI Emoji for emoji, and then whatever
    // DirectWrite's fallback finds (fallback_lookup_), added as it's needed.
    //
    // On Linux it's fontconfig's monospace face and its emoji face, then
    // whatever fontconfig's fallback finds, the same way.
    mutable std::vector<TTF_Font*> fallback_fonts_;
    TTF_Font* first_fallback_with(char32_t codepoint) const;
    // For the system fallback: the size the faces are opened at, the files
    // already in the chain, and codepoints it had nothing for.
    float fallback_size_ = 0.0f;
    mutable std::unordered_set<std::string> fallback_files_;
    mutable std::unordered_set<char32_t> fallback_misses_;
    void clear_fallbacks();
    static std::string bundled_fallback_path_;
    static FontLookup font_lookup_;
    static FallbackLookup fallback_lookup_;
    TTF_Font* ligature_font_ = nullptr; // same face as font_, ~2x point size
    SDL_Texture* atlas_texture_ = nullptr;
    mutable SDL_Texture* dynamic_atlas_texture_ = nullptr;
    mutable TextGlow glow_;
    std::unordered_map<char32_t, GlyphInfo> glyph_cache_;
    // One dynamic cache per style, since a bold/italic glyph rasterizes to
    // different pixels than its regular counterpart and both must be able
    // to live in the atlas at once (e.g. mixed bold/regular text on
    // screen). Styles 1-3 (anything with bold and/or italic) always go
    // through here, even for ASCII -- only plain regular text gets the
    // static-atlas fast path below, since it's the overwhelmingly common
    // case and the dynamic path (already handling arbitrary non-ASCII
    // content) generalizes to the rest without a second bespoke atlas
    // builder. Indexed by style_index(bold, italic); index 0 unused here
    // since regular goes through dynamic_glyph_cache_[0] only as a
    // non-ASCII fallback, same as before this feature existed.
    mutable std::unordered_map<char32_t, GlyphInfo> dynamic_glyph_cache_[4];
    // Separate from dynamic_glyph_cache_ (though they share the same atlas
    // texture/packer) since a ligature symbol could in principle also want
    // its normal-size rendering, and the two must not collide under the
    // same codepoint key. Ligatures are only ever rasterized from the
    // regular face (see get_ligature_glyph).
    mutable std::unordered_map<char32_t, GlyphInfo> ligature_glyph_cache_;
    // One per style, like dynamic_glyph_cache_, and cleared with it whenever
    // the shared atlas is reset.
    mutable std::unordered_map<std::string, GlyphInfo> cluster_glyph_cache_[4];

    // Fast O(1) ASCII glyph cache -- regular style only (see above)
    GlyphInfo ascii_cache_[128];
    bool has_ascii_cache_[128] = {false};

    // Dynamic atlas edge, in pixels. Everything non-ASCII and every styled
    // glyph packs in here, so the size that matters is how many *distinct*
    // glyphs one screen can want at once: exceed it and the packer resets,
    // dropping every cached glyph, and the screen re-rasterizes from scratch
    // on every frame from then on. At 1024 a 200x50 grid of CJK blew past it
    // and rendered at 7fps indefinitely.
    //
    // 2048 (16MB) holds 3,480 distinct CJK glyphs at 15pt on a 2x display,
    // and a full window of real Chinese text uses around 1,300. Only a screen
    // of nearly all-different glyphs -- a character table, a Unicode dump --
    // wants more, and then this window's atlas grows once to 4096 (64MB,
    // about 13,900 such glyphs) instead of every window paying for that up
    // front.
    static constexpr int kDynamicAtlasSize = 2048;
    static constexpr int kDynamicAtlasMaxSize = 4096;
    mutable int dynamic_atlas_size_ = kDynamicAtlasSize;
    // Set when a frame needed a second reset: its glyphs don't all fit at
    // once. Acted on by the next begin_frame(), never mid-frame, because
    // render() holds the texture and its size for the whole pass.
    mutable bool grow_pending_ = false;
    mutable bool grow_failed_ = false;  // couldn't allocate the bigger one; stay put
    bool create_dynamic_atlas(SDL_Renderer* renderer, int size) const;

    static int style_index(bool bold, bool italic) { return (bold ? 1 : 0) | (italic ? 2 : 0); }
    TTF_Font* font_for_style(int idx) const {
        switch (idx) {
            case 1: return font_bold_ ? font_bold_ : font_;
            case 2: return font_italic_ ? font_italic_ : font_;
            case 3: return font_bold_italic_ ? font_bold_italic_ : font_;
            default: return font_;
        }
    }
    
    float cell_width_ = 0.0f;
    float cell_height_ = 0.0f;
    float line_height_ = 0.0f;
    bool is_ttf_initialized_ = false;

    // Dynamic packer coordinates
    mutable int dynamic_x_ = 0;
    mutable int dynamic_y_ = 0;
    mutable int dynamic_row_h_ = 0;
    // Resets performed since the last begin_frame(). A reset invalidates every
    // glyph cached so far, so a frame that needs more glyphs than the atlas
    // holds would otherwise reset repeatedly and re-rasterize the whole screen
    // every frame forever. One reset per frame is the cap; misses past it are
    // left undrawn for that frame instead.
    mutable int dynamic_resets_this_frame_ = 0;

    // Rewinds the packer and drops every glyph cached in the atlas. Returns
    // false if this frame has already used its one reset, in which case the
    // caller must not pack.
    bool reset_dynamic_atlas() const;

    bool build_atlas(SDL_Renderer* renderer);
};
