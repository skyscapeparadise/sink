#include "font_manager.hpp"
#include <iostream>
#include <cmath>
#include <algorithm>
#include <vector>
#include <climits>
#include <cstdlib>
#if defined(_WIN32)
#include <filesystem>
#endif

std::string FontManager::bundled_fallback_path_;
FontManager::FontLookup FontManager::font_lookup_;
FontManager::FallbackLookup FontManager::fallback_lookup_;

namespace {

// A font file and which face in it: .ttc collections hold several.
struct FaceFile {
    std::string path;
    int face = 0;
    FaceFile(std::string p, int f = 0) : path(std::move(p)), face(f) {}
    // The macOS list is plain string literals; to std::string and then to
    // FaceFile is two conversions, one more than a braced list will make.
    FaceFile(const char* p, int f = 0) : path(p), face(f) {}
};

TTF_Font* open_face(const FaceFile& f, float size) {
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, TTF_PROP_FONT_CREATE_FILENAME_STRING, f.path.c_str());
    SDL_SetFloatProperty(props, TTF_PROP_FONT_CREATE_SIZE_FLOAT, size);
    SDL_SetNumberProperty(props, TTF_PROP_FONT_CREATE_FACE_NUMBER, f.face);
    TTF_Font* font = TTF_OpenFontWithProperties(props);
    SDL_DestroyProperties(props);
    return font;
}

// Which face of `path` has this family and style: face 0 unless the file is a
// collection with a better match.
int face_index(const std::string& path, const std::string& family, const std::string& style) {
    TTF_Font* first = TTF_OpenFont(path.c_str(), 12.0f);
    if (!first) return 0;
    const int count = TTF_GetNumFontFaces(first);
    TTF_CloseFont(first);
    for (int i = 0; i < count; ++i) {
        TTF_Font* f = open_face({ path, i }, 12.0f);
        if (!f) continue;
        const char* fam = TTF_GetFontFamilyName(f);
        const char* sty = TTF_GetFontStyleName(f);
        const bool match = fam && sty && family == fam && style == sty;
        TTF_CloseFont(f);
        if (match) return i;
    }
    return 0;
}

bool is_path(const std::string& font) {
    return font.find_first_of("/\\") != std::string::npos;  // backslashes too, on Windows
}

} // namespace

namespace {
// Whether two paths name the same file, so the configured font is not also
// opened as its own fallback.
bool same_file(const std::string& a, const std::string& b) {
#if defined(_WIN32)
    std::error_code ec;
    const bool same = std::filesystem::equivalent(std::filesystem::path(std::u8string(a.begin(), a.end())),
                                                  std::filesystem::path(std::u8string(b.begin(), b.end())), ec);
    return ec ? a == b : same;
#else
    char ra[PATH_MAX], rb[PATH_MAX];
    if (!realpath(a.c_str(), ra) || !realpath(b.c_str(), rb)) return a == b;
    return std::string(ra) == rb;
#endif
}
}

// A path as is; a name through the lookup. Names found are remembered; ones
// not found are asked again, so a font installed while sink runs is picked up.
static std::optional<FaceFile> resolve_font(const std::string& font, const FontManager::FontLookup& lookup) {
    if (is_path(font)) return FaceFile{ font, 0 };
    static std::unordered_map<std::string, std::optional<FaceFile>> resolved;
    if (auto it = resolved.find(font); it != resolved.end()) return it->second;
    std::optional<FaceFile> result;
    if (lookup) {
        if (std::optional<FontManager::NamedFont> found = lookup(font)) {
            result = FaceFile{ found->path, found->face >= 0 ? found->face
                                                            : face_index(found->path, found->family, found->style) };
        }
    }
    if (result) resolved[font] = result;
    return result;
}

bool FontManager::can_open(const std::string& font) {
    return resolve_font(font, font_lookup_).has_value();
}

FontManager::FontManager() {}

FontManager::~FontManager() {
    cleanup();
}

bool FontManager::initialize() {
    if (!is_ttf_initialized_) {
        if (!TTF_Init()) {
            std::cerr << "Failed to initialize SDL_ttf: " << SDL_GetError() << std::endl;
            return false;
        }
        is_ttf_initialized_ = true;
    }
    return true;
}

// First fallback face that covers this codepoint, or nullptr. When none
// does, the system's fallback is asked (once per codepoint) and the font it
// names joins the chain.
TTF_Font* FontManager::first_fallback_with(char32_t codepoint) const {
    for (TTF_Font* f : fallback_fonts_) {
        if (f && TTF_FontHasGlyph(f, codepoint)) return f;
    }
    if (!fallback_lookup_ || fallback_size_ <= 0.0f || codepoint < 0x20 || fallback_misses_.count(codepoint)) {
        return nullptr;
    }
    fallback_misses_.insert(codepoint);  // whatever happens, not asked again
    // The emoji face has its own place in the chain, drawn in colour; the
    // system would name it too, and as a fallback it'd be drawn as text.
    if (emoji_font_ && TTF_FontHasGlyph(emoji_font_, codepoint)) return nullptr;
    std::optional<NamedFont> found = fallback_lookup_(codepoint);
    if (!found || fallback_files_.count(found->path + "#" + std::to_string(found->face))) return nullptr;
    fallback_files_.insert(found->path + "#" + std::to_string(found->face));
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, TTF_PROP_FONT_CREATE_FILENAME_STRING, found->path.c_str());
    SDL_SetFloatProperty(props, TTF_PROP_FONT_CREATE_SIZE_FLOAT, fallback_size_);
    SDL_SetNumberProperty(props, TTF_PROP_FONT_CREATE_FACE_NUMBER, std::max(0, found->face));
    TTF_Font* font = TTF_OpenFontWithProperties(props);
    SDL_DestroyProperties(props);
    if (!font) return nullptr;
    fallback_fonts_.push_back(font);
    return TTF_FontHasGlyph(font, codepoint) ? font : nullptr;
}

void FontManager::clear_fallbacks() {
    for (TTF_Font*& fb : fallback_fonts_) {
        if (fb) TTF_CloseFont(fb);
    }
    fallback_fonts_.clear();
    fallback_files_.clear();
    fallback_misses_.clear();
}

void FontManager::cleanup() {
    glow_.cleanup();
    if (atlas_texture_) {
        SDL_DestroyTexture(atlas_texture_);
        atlas_texture_ = nullptr;
    }
    if (dynamic_atlas_texture_) {
        SDL_DestroyTexture(dynamic_atlas_texture_);
        dynamic_atlas_texture_ = nullptr;
    }
    for (TTF_Font** f : { &font_, &font_bold_, &font_italic_, &font_bold_italic_ }) {
        if (*f) {
            TTF_CloseFont(*f);
            *f = nullptr;
        }
    }
    if (emoji_font_) {
        TTF_CloseFont(emoji_font_);
        emoji_font_ = nullptr;
    }
    clear_fallbacks();
    if (ligature_font_) {
        TTF_CloseFont(ligature_font_);
        ligature_font_ = nullptr;
    }
    if (is_ttf_initialized_) {
        TTF_Quit();
        is_ttf_initialized_ = false;
    }
    glyph_cache_.clear();
    for (auto& cache : dynamic_glyph_cache_) cache.clear();
    for (auto& cache : cluster_glyph_cache_) cache.clear();
    ligature_glyph_cache_.clear();
    std::fill_n(has_ascii_cache_, 128, false);
    dynamic_x_ = 0;
    dynamic_y_ = 0;
    dynamic_row_h_ = 0;
}

bool FontManager::load_font(SDL_Renderer* renderer, const std::string& font, float font_size, bool bold,
                            int named_instance) {
    if (!initialize()) {
        return false;
    }
    std::optional<FaceFile> file = resolve_font(font, font_lookup_);
    if (!file) {
        std::cerr << "Font not found: " << font << std::endl;
        return false;
    }
    const std::string& font_path = file->path;

    for (TTF_Font** f : { &font_, &font_bold_, &font_italic_, &font_bold_italic_ }) {
        if (*f) {
            TTF_CloseFont(*f);
            *f = nullptr;
        }
    }
    if (emoji_font_) {
        TTF_CloseFont(emoji_font_);
        emoji_font_ = nullptr;
    }
    clear_fallbacks();
    if (ligature_font_) {
        TTF_CloseFont(ligature_font_);
        ligature_font_ = nullptr;
    }
    glow_.cleanup();
    if (atlas_texture_) {
        SDL_DestroyTexture(atlas_texture_);
        atlas_texture_ = nullptr;
    }
    if (dynamic_atlas_texture_) {
        SDL_DestroyTexture(dynamic_atlas_texture_);
        dynamic_atlas_texture_ = nullptr;
    }
    glyph_cache_.clear();
    for (auto& cache : dynamic_glyph_cache_) cache.clear();
    for (auto& cache : cluster_glyph_cache_) cache.clear();
    ligature_glyph_cache_.clear();
    dynamic_x_ = 0;
    dynamic_y_ = 0;
    dynamic_row_h_ = 0;

    // FreeType takes a named instance in the face number's upper 16 bits.
    if (named_instance > 0) {
        const FaceFile styled = { file->path, (named_instance << 16) | file->face };
        if (TTF_Font* probe = open_face(styled, font_size)) {
            TTF_CloseFont(probe);
            file = styled;
        }
    }
    font_ = open_face(*file, font_size);
    if (!font_) {
        std::cerr << "Failed to open font " << font_path << ": " << SDL_GetError() << std::endl;
        return false;
    }

    if (bold) {
        TTF_SetFontStyle(font_, TTF_STYLE_BOLD);
    }

    // Bold/italic/bold-italic variants for per-cell SGR attribute
    // rendering. Opened from the same file: sink takes one font path, not
    // a family of weight-specific files, so these rely on SDL_ttf/FreeType
    // synthesizing the style (embolden strokes, apply an oblique skew) when
    // the font itself doesn't carry a dedicated bold/italic face. A failed
    // open here just means that style falls back to the regular face (see
    // font_for_style) -- not fatal, unlike the regular face failing above.
    font_bold_ = open_face(*file, font_size);
    if (font_bold_) TTF_SetFontStyle(font_bold_, TTF_STYLE_BOLD);

    font_italic_ = open_face(*file, font_size);
    if (font_italic_) TTF_SetFontStyle(font_italic_, TTF_STYLE_ITALIC);

    font_bold_italic_ = open_face(*file, font_size);
    if (font_bold_italic_) TTF_SetFontStyle(font_bold_italic_, TTF_STYLE_BOLD | TTF_STYLE_ITALIC);

    // The system's own faces, for what the configured font doesn't cover.
    struct FallbackGroup {
        const char* purpose;
        std::vector<FaceFile> paths;  // alternatives: the first that opens wins
    };
#if defined(_WIN32)
    // Windows keeps them all in one folder; WINDIR is ASCII in practice.
    const char* windir = std::getenv("WINDIR");
    const std::string fonts = std::string(windir && *windir ? windir : "C:\\Windows") + "\\Fonts\\";
    const char* emoji_name = "Segoe UI Emoji";
    const std::optional<FaceFile> emoji_file = FaceFile{ fonts + "seguiemj.ttf" };
    const FallbackGroup kFallbacks[] = {
        // Box drawing, blocks, arrows: Consolas, the console's own face, so
        // they're cell-shaped. Then Segoe UI Symbol for braille and the
        // rest; Microsoft YaHei for CJK (DirectWrite's fallback finds the
        // rest -- Hangul, other scripts -- as they turn up).
        { "symbols/box-drawing", { fonts + "consola.ttf", fonts + "cour.ttf" } },
        { "symbols", { fonts + "seguisym.ttf" } },
        { "CJK", { fonts + "msyh.ttc", fonts + "YuGothR.ttc", fonts + "meiryo.ttc" } },
    };
#elif defined(__linux__)
    // What fontconfig picks (system_fonts.cpp): the desktop's monospaced face
    // for box drawing, blocks and arrows, so they're cell-shaped, and its
    // emoji face. Symbols, CJK and other scripts come from fontconfig's
    // fallback as they turn up (fallback_lookup_), in the order it prefers.
    const std::optional<FaceFile> emoji_file = resolve_font("emoji", font_lookup_);
    const char* emoji_name = "an emoji font (fontconfig's \"emoji\")";
    std::vector<FallbackGroup> kFallbacks;
    if (std::optional<FaceFile> mono = resolve_font("monospace", font_lookup_)) {
        kFallbacks.push_back({ "symbols/box-drawing", { *mono } });
    }
#else
    const std::optional<FaceFile> emoji_file = FaceFile{ "/System/Library/Fonts/Apple Color Emoji.ttc" };
    const char* emoji_name = "Apple Color Emoji";
    // Each group lists alternatives because the exact files differ across
    // macOS releases. Missing entries are not fatal -- a codepoint no face
    // covers still ends up as a space, as before.
    const FallbackGroup kFallbacks[] = {
        // Box-drawing, block elements, geometric shapes, arrows, technical
        // symbols: what ncurses frames and ESC ( 0 line drawing need.
        { "symbols/box-drawing", {
            "/System/Library/Fonts/Menlo.ttc",
            "/System/Library/Fonts/SFNSMono.ttf",
            "/System/Library/Fonts/Monaco.ttf" } },
        // Braille (spinners, plots) and the math, arrow and technical
        // symbols the faces above still miss.
        { "symbols", {
            "/System/Library/Fonts/Apple Symbols.ttf" } },
        // CJK ideographs and kana.
        { "CJK", {
            "/System/Library/Fonts/PingFang.ttc",
            "/System/Library/Fonts/Hiragino Sans GB.ttc",
            "/System/Library/Fonts/STHeiti Light.ttc" } },
    };
#endif

    emoji_font_ = emoji_file ? open_face(*emoji_file, font_size) : nullptr;
    if (!emoji_font_) {
        std::cerr << "Warning: Failed to open " << emoji_name << ". Emoji support may be degraded." << std::endl;
    }
    fallback_size_ = font_size;  // for the system fallback (first_fallback_with)
    if (!bundled_fallback_path_.empty() && !same_file(bundled_fallback_path_, font_path)) {
        if (TTF_Font* neon = TTF_OpenFont(bundled_fallback_path_.c_str(), font_size)) {
            fallback_fonts_.push_back(neon);
        } else {
            std::cerr << "Warning: failed to open bundled fallback font "
                      << bundled_fallback_path_ << std::endl;
        }
    }
    for (const FallbackGroup& group : kFallbacks) {
        TTF_Font* opened = nullptr;
        for (size_t i = 0; i < group.paths.size() && !opened; ++i) {
            const FaceFile& candidate = group.paths[i];
            opened = open_face(candidate, font_size);
            if (opened) fallback_files_.insert(candidate.path + "#" + std::to_string(candidate.face));
        }
        if (opened) {
            fallback_fonts_.push_back(opened);
        } else {
            std::cerr << "Warning: no " << group.purpose
                      << " fallback font found; those codepoints will render blank."
                      << std::endl;
        }
    }

    // Same face, ~2x point size -- see get_ligature_glyph().
    ligature_font_ = open_face(*file, font_size * 2.0f);
    if (!ligature_font_) {
        std::cerr << "Warning: Failed to open ligature-size font instance; ligatures will fall back to the softer upscaled rendering." << std::endl;
    } else if (bold) {
        TTF_SetFontStyle(ligature_font_, TTF_STYLE_BOLD);
    }

    // The dynamic atlas, at whatever size this window has grown it to.
    if (!create_dynamic_atlas(renderer, dynamic_atlas_size_)) {
        std::cerr << "Failed to create dynamic atlas texture: " << SDL_GetError() << std::endl;
        return false;
    }

    // Row height: line_height_ ems. Not the font's own line height, which
    // varies from font to font -- and from version to version: Monaspace Neon
    // 1.400's is 15% taller than 1.101's, which is how sink's rows grew in
    // 0.11. Glyphs are centered in the row (TerminalGrid::render).
    cell_height_ = line_height_ > 0.0f ? std::round(font_size * line_height_)
                                        : static_cast<float>(TTF_GetFontHeight(font_));
    
    // Query glyph metrics for 'n' to establish cell width
    int advance = 0;
    if (TTF_GetGlyphMetrics(font_, 'n', nullptr, nullptr, nullptr, nullptr, &advance)) {
        cell_width_ = static_cast<float>(advance);
    } else {
        // Fallback: render 'n' and check width
        SDL_Color white = {255, 255, 255, 255};
        SDL_Surface* surf = TTF_RenderGlyph_Blended(font_, 'n', white);
        if (surf) {
            cell_width_ = static_cast<float>(surf->w);
            SDL_DestroySurface(surf);
        } else {
            cell_width_ = font_size * 0.6f; // rough estimate
        }
    }

    if (cell_width_ <= 0.0f) {
        cell_width_ = font_size * 0.6f;
    }

    return build_atlas(renderer);
}

bool FontManager::build_atlas(SDL_Renderer* renderer) {
    // We will render ASCII characters 32 to 126
    const char32_t start_char = 32;
    const char32_t end_char = 126;
    const int num_chars = end_char - start_char + 1;

    // Grid layout: 16 columns
    const int cols = 16;
    const int rows = (num_chars + cols - 1) / cols;

    SDL_Color white = {255, 255, 255, 255};

    // Render every glyph up front so cells can be sized from the *actual*
    // widest/tallest glyph in this font, not just 'n' (cell_width_'s basis).
    // In a proportional font, wide letters like 'm' can render wider than
    // that nominal cell; packing them into an undersized cell then bleeds
    // their pixels into the next glyph's region of the atlas texture, which
    // permanently corrupts that glyph (most visible on repeated wide
    // letters, e.g. "mm", but not limited to them).
    std::vector<SDL_Surface*> glyph_surfaces(num_chars, nullptr);
    int max_glyph_w = static_cast<int>(cell_width_);
    int max_glyph_h = static_cast<int>(cell_height_);
    for (int i = 0; i < num_chars; ++i) {
        SDL_Surface* glyph_surf = TTF_RenderGlyph_Blended(font_, start_char + i, white);
        glyph_surfaces[i] = glyph_surf;
        if (glyph_surf) {
            max_glyph_w = std::max(max_glyph_w, glyph_surf->w);
            max_glyph_h = std::max(max_glyph_h, glyph_surf->h);
        }
    }

    // Add spacing (padding) between cells to prevent bilinear bleeding artifacts
    const int spacing = 4;
    int cell_w_spaced = max_glyph_w + spacing;
    int cell_h_spaced = max_glyph_h + spacing;

    int atlas_w = cols * cell_w_spaced;
    int atlas_h = rows * cell_h_spaced;

    // Align to power of two for optimal GPU performance
    int pow2_w = 1;
    while (pow2_w < atlas_w) pow2_w *= 2;
    int pow2_h = 1;
    while (pow2_h < atlas_h) pow2_h *= 2;

    SDL_Surface* atlas_surface = SDL_CreateSurface(pow2_w, pow2_h, SDL_PIXELFORMAT_RGBA32);
    if (!atlas_surface) {
        std::cerr << "Failed to create atlas surface: " << SDL_GetError() << std::endl;
        for (SDL_Surface* s : glyph_surfaces) {
            if (s) SDL_DestroySurface(s);
        }
        return false;
    }

    // Set blend mode on atlas surface to preserve transparency during blits
    SDL_SetSurfaceBlendMode(atlas_surface, SDL_BLENDMODE_BLEND);

    for (int i = 0; i < num_chars; ++i) {
        char32_t codepoint = start_char + i;
        SDL_Surface* glyph_surf = glyph_surfaces[i];

        int col = i % cols;
        int row = i / cols;

        float x = col * cell_w_spaced;
        float y = row * cell_h_spaced;

        if (glyph_surf) {
            // Find advance metric
            int adv = 0;
            TTF_GetGlyphMetrics(font_, codepoint, nullptr, nullptr, nullptr, nullptr, &adv);
            float actual_advance = adv > 0 ? static_cast<float>(adv) : static_cast<float>(glyph_surf->w);

            // Disable surface blending on the glyph to perform a raw copy of color and alpha channels
            SDL_SetSurfaceBlendMode(glyph_surf, SDL_BLENDMODE_NONE);

            // Blit glyph to the atlas
            SDL_Rect dst_rect = {
                static_cast<int>(x),
                static_cast<int>(y),
                glyph_surf->w,
                glyph_surf->h
            };
            
            SDL_BlitSurface(glyph_surf, nullptr, atlas_surface, &dst_rect);

            // Store mapping info
            GlyphInfo info;
            info.src_rect = {
                x,
                y,
                static_cast<float>(glyph_surf->w),
                static_cast<float>(glyph_surf->h)
            };
            info.advance = actual_advance;
            glyph_cache_[codepoint] = info;
            if (codepoint < 128) {
                ascii_cache_[codepoint] = info;
                has_ascii_cache_[codepoint] = true;
            }

            SDL_DestroySurface(glyph_surf);
        } else {
            // Fallback for missing/empty glyphs (e.g. space character)
            GlyphInfo info;
            info.src_rect = { x, y, 0.0f, 0.0f };
            info.advance = cell_width_;
            glyph_cache_[codepoint] = info;
            if (codepoint < 128) {
                ascii_cache_[codepoint] = info;
                has_ascii_cache_[codepoint] = true;
            }
        }
    }

    atlas_texture_ = SDL_CreateTextureFromSurface(renderer, atlas_surface);
    SDL_DestroySurface(atlas_surface);

    if (!atlas_texture_) {
        std::cerr << "Failed to create atlas texture: " << SDL_GetError() << std::endl;
        return false;
    }

    // Set texture blending
    SDL_SetTextureBlendMode(atlas_texture_, SDL_BLENDMODE_BLEND);

    // Apply linear scaling filtering to enable GPU hardware bilinear anti-aliasing
    SDL_SetTextureScaleMode(atlas_texture_, SDL_SCALEMODE_LINEAR);

    return true;
}

static bool is_emoji_codepoint(char32_t cp) {
    if (cp >= 0x1F000 && cp <= 0x1FBF8) return true;
    if (cp >= 0x2600 && cp <= 0x27BF) return true;
    if (cp >= 0x2300 && cp <= 0x23FF) return true;
    if (cp == 0x2B50) return true; // Star
    return false;
}

const GlyphInfo* FontManager::get_glyph(SDL_Renderer* renderer, char32_t codepoint, bool cell_bold, bool cell_italic) const {
    int style = style_index(cell_bold, cell_italic);

    // 1. Fast O(1) ASCII Cache Lookup -- regular style only
    if (style == 0 && codepoint < 128 && has_ascii_cache_[codepoint]) {
        return &ascii_cache_[codepoint];
    }

    // 2. Dynamic Cache Lookup
    auto dyn_it = dynamic_glyph_cache_[style].find(codepoint);
    if (dyn_it != dynamic_glyph_cache_[style].end()) {
        return &dyn_it->second;
    }

    // 3. Fallback/Ignored checks
    if (codepoint == 0 || codepoint == 32) {
        // Return space fallback
        if (has_ascii_cache_[32]) {
            return &ascii_cache_[32];
        }
        return nullptr;
    }

    if (!renderer || !dynamic_atlas_texture_) {
        // Return space fallback
        if (has_ascii_cache_[32]) {
            return &ascii_cache_[32];
        }
        return nullptr;
    }

    // 4. Determine font source & render. Emoji are never styled (no
    // bold/italic Apple Color Emoji face to speak of); everything else
    // uses whichever style face is available, falling back to regular.
    bool is_color = false;
    SDL_Surface* glyph_surf = nullptr;
    SDL_Color white = {255, 255, 255, 255};
    TTF_Font* styled_font = font_for_style(style);

    // A single cascade rather than an emoji branch and a text branch.
    // is_emoji_codepoint() claims U+2600-27BF and U+2300-23FF wholesale, but
    // Apple Color Emoji covers only part of those: U+2713 checkmark and
    // U+276F -- the arrow Starship and powerlevel10k prompts are built from --
    // both live in that range and are absent from it. The old shape gave up
    // when the emoji face missed, so those rendered blank however good the
    // rest of the chain was. Now anything the emoji face lacks keeps
    // descending.
    if (is_emoji_codepoint(codepoint) && emoji_font_ &&
        TTF_FontHasGlyph(emoji_font_, codepoint)) {
        glyph_surf = TTF_RenderGlyph_Blended(emoji_font_, codepoint, white);
        is_color = true;
    } else if (styled_font && TTF_FontHasGlyph(styled_font, codepoint)) {
        glyph_surf = TTF_RenderGlyph_Blended(styled_font, codepoint, white);
    } else if (TTF_Font* fb = first_fallback_with(codepoint)) {
        // Fallback faces are used unstyled: they are separate families, so
        // synthesising bold/italic on them would diverge from the configured
        // font rather than match it.
        glyph_surf = TTF_RenderGlyph_Blended(fb, codepoint, white);
    } else if (emoji_font_ && TTF_FontHasGlyph(emoji_font_, codepoint)) {
        // Colour emoji outside the ranges is_emoji_codepoint() knows about.
        glyph_surf = TTF_RenderGlyph_Blended(emoji_font_, codepoint, white);
        is_color = true;
    }

    if (!glyph_surf) {
        // Return space fallback
        if (has_ascii_cache_[32]) {
            return &ascii_cache_[32];
        }
        return nullptr;
    }

    // 5. Pack glyph into the dynamic atlas
    int w = glyph_surf->w;
    int h = glyph_surf->h;

    // Check if we need to wrap to next row
    if (dynamic_x_ + w + 4 > dynamic_atlas_size_) {
        dynamic_x_ = 0;
        dynamic_y_ += dynamic_row_h_ + 4;
        dynamic_row_h_ = 0;
    }

    // Check if atlas is full
    if (dynamic_y_ + h + 4 > dynamic_atlas_size_ && !reset_dynamic_atlas()) {
        // Out of atlas for this frame. Leave the cell blank for now rather
        // than thrashing; the glyph is rasterized on a later frame once the
        // reset budget is back.
        SDL_DestroySurface(glyph_surf);
        return nullptr;
    }

    // Copy surface pixels to dynamic texture. TTF_RenderGlyph_Blended does not
    // guarantee its surface is already in the atlas's RGBA32 layout (it commonly
    // returns ARGB8888), so a raw byte copy can swap color channels -- most
    // visible on color emoji glyphs. Convert to match first, as SDL_BlitSurface
    // already does implicitly for the static ASCII atlas path in build_atlas().
    SDL_Rect dst_rect = { dynamic_x_, dynamic_y_, w, h };
    SDL_Surface* converted_surf = SDL_ConvertSurface(glyph_surf, SDL_PIXELFORMAT_RGBA32);
    if (converted_surf) {
        SDL_UpdateTexture(dynamic_atlas_texture_, &dst_rect, converted_surf->pixels, converted_surf->pitch);
        SDL_DestroySurface(converted_surf);
    } else {
        SDL_UpdateTexture(dynamic_atlas_texture_, &dst_rect, glyph_surf->pixels, glyph_surf->pitch);
    }

    // Get advance metric
    int adv = 0;
    if (is_color) {
        TTF_GetGlyphMetrics(emoji_font_, codepoint, nullptr, nullptr, nullptr, nullptr, &adv);
    } else {
        TTF_GetGlyphMetrics(styled_font, codepoint, nullptr, nullptr, nullptr, nullptr, &adv);
    }
    float actual_advance = adv > 0 ? static_cast<float>(adv) : static_cast<float>(w);

    // Create GlyphInfo
    GlyphInfo info;
    info.src_rect = {
        static_cast<float>(dynamic_x_),
        static_cast<float>(dynamic_y_),
        static_cast<float>(w),
        static_cast<float>(h)
    };
    info.advance = actual_advance;
    info.is_color = is_color;
    info.in_dynamic_atlas = true;

    // Cache it
    dynamic_glyph_cache_[style][codepoint] = info;

    // Advance packer coordinates
    dynamic_x_ += w + 4;
    dynamic_row_h_ = std::max(dynamic_row_h_, h);

    SDL_DestroySurface(glyph_surf);

    return &dynamic_glyph_cache_[style][codepoint];
}

// Rewinds the dynamic packer to the top-left and drops every glyph cached in
// it. Returns false when this frame has already spent its one reset, in which
// case the caller must not pack: resetting twice in a frame means the glyphs
// the frame needs don't all fit at once, and continuing would re-rasterize the
// whole screen on every frame from then on -- a screenful of distinct CJK
// measured at 152ms/frame, indefinitely, because nothing stayed cached long
// enough to be reused.
const GlyphInfo* FontManager::get_cluster_glyph(SDL_Renderer* renderer, const std::string& utf8,
                                                bool cell_bold, bool cell_italic) const {
    const int style = style_index(cell_bold, cell_italic);
    auto it = cluster_glyph_cache_[style].find(utf8);
    if (it != cluster_glyph_cache_[style].end()) return &it->second;

    if (!renderer || !dynamic_atlas_texture_ || utf8.empty()) return nullptr;

    // Decoded up front: if the configured font lacks the base character it
    // would still shape the cluster, as a missing-glyph box, so that case has
    // to go straight to the fallback chain rather than waiting for a failure.
    unsigned char b = static_cast<unsigned char>(utf8[0]);
    char32_t base = b;
    if (b >= 0xF0 && utf8.size() >= 4) {
        base = ((b & 0x07u) << 18) | ((utf8[1] & 0x3Fu) << 12) |
               ((utf8[2] & 0x3Fu) << 6) | (utf8[3] & 0x3Fu);
    } else if (b >= 0xE0 && utf8.size() >= 3) {
        base = ((b & 0x0Fu) << 12) | ((utf8[1] & 0x3Fu) << 6) | (utf8[2] & 0x3Fu);
    } else if (b >= 0xC0 && utf8.size() >= 2) {
        base = ((b & 0x1Fu) << 6) | (utf8[1] & 0x3Fu);
    }

    // Shaped by whichever face has the base character, so a cluster whose base
    // came from a fallback is rendered by that same fallback rather than being
    // dropped by the configured font.
    TTF_Font* font = font_for_style(style);
    SDL_Color white = {255, 255, 255, 255};
    SDL_Surface* surf = TTF_FontHasGlyph(font, base)
        ? TTF_RenderText_Blended(font, utf8.data(), utf8.size(), white)
        : nullptr;
    if (!surf || surf->w <= 0 || surf->h <= 0) {
        if (surf) SDL_DestroySurface(surf);
        // Try the fallback chain on the cluster's base character. Emoji ZWJ
        // sequences in particular will not come from the text face.
        TTF_Font* alt = nullptr;
        if (is_emoji_codepoint(base) && emoji_font_ && TTF_FontHasGlyph(emoji_font_, base)) {
            alt = emoji_font_;
        } else {
            alt = first_fallback_with(base);
        }
        if (!alt) return nullptr;
        surf = TTF_RenderText_Blended(alt, utf8.data(), utf8.size(), white);
        if (!surf || surf->w <= 0 || surf->h <= 0) {
            if (surf) SDL_DestroySurface(surf);
            return nullptr;
        }
        font = alt;
    }

    int w = surf->w;
    int h = surf->h;
    if (dynamic_x_ + w + 4 > dynamic_atlas_size_) {
        dynamic_x_ = 0;
        dynamic_y_ += dynamic_row_h_ + 4;
        dynamic_row_h_ = 0;
    }
    if (dynamic_y_ + h + 4 > dynamic_atlas_size_ && !reset_dynamic_atlas()) {
        SDL_DestroySurface(surf);
        return nullptr;
    }

    SDL_Rect dst_rect = { dynamic_x_, dynamic_y_, w, h };
    SDL_Surface* converted = SDL_ConvertSurface(surf, SDL_PIXELFORMAT_RGBA32);
    if (converted) {
        SDL_UpdateTexture(dynamic_atlas_texture_, &dst_rect, converted->pixels, converted->pitch);
        SDL_DestroySurface(converted);
    } else {
        SDL_UpdateTexture(dynamic_atlas_texture_, &dst_rect, surf->pixels, surf->pitch);
    }

    GlyphInfo info;
    info.src_rect = { static_cast<float>(dynamic_x_), static_cast<float>(dynamic_y_),
                      static_cast<float>(w), static_cast<float>(h) };
    info.advance = static_cast<float>(w);
    // Colour faces are the emoji ones, and their glyphs must not be tinted.
    info.is_color = (font == emoji_font_);
    info.in_dynamic_atlas = true;

    dynamic_x_ += w + 4;
    dynamic_row_h_ = std::max(dynamic_row_h_, h);
    SDL_DestroySurface(surf);

    cluster_glyph_cache_[style][utf8] = info;
    return &cluster_glyph_cache_[style][utf8];
}

bool FontManager::reset_dynamic_atlas() const {
    if (dynamic_resets_this_frame_ > 0) {
        // This frame's glyphs don't all fit even in an empty atlas. Grow it,
        // next frame (see grow_pending_), if it isn't as big as it goes.
        if (dynamic_atlas_size_ < kDynamicAtlasMaxSize && !grow_failed_) grow_pending_ = true;
        return false;
    }
    dynamic_resets_this_frame_++;

    // All dynamic caches (every style, plus ligatures) share this one atlas
    // texture and packer, so they all go stale together.
    dynamic_x_ = 0;
    dynamic_y_ = 0;
    dynamic_row_h_ = 0;
    for (auto& cache : dynamic_glyph_cache_) cache.clear();
    for (auto& cache : cluster_glyph_cache_) cache.clear();
    ligature_glyph_cache_.clear();

    std::vector<uint32_t> empty_pixels(static_cast<size_t>(dynamic_atlas_size_) * dynamic_atlas_size_, 0);
    SDL_UpdateTexture(dynamic_atlas_texture_, nullptr, empty_pixels.data(), dynamic_atlas_size_ * sizeof(uint32_t));
    return true;
}

bool FontManager::create_dynamic_atlas(SDL_Renderer* renderer, int size) const {
    SDL_Texture* tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, size, size);
    if (!tex) return false;
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_LINEAR);
    // Transparent to start: the padding between glyphs is sampled at their
    // edges by linear filtering, so it must not hold garbage.
    std::vector<uint32_t> empty_pixels(static_cast<size_t>(size) * size, 0);
    SDL_UpdateTexture(tex, nullptr, empty_pixels.data(), size * static_cast<int>(sizeof(uint32_t)));
    if (dynamic_atlas_texture_) SDL_DestroyTexture(dynamic_atlas_texture_);
    dynamic_atlas_texture_ = tex;
    dynamic_atlas_size_ = size;
    return true;
}

void FontManager::begin_frame(SDL_Renderer* renderer) const {
    dynamic_resets_this_frame_ = 0;
    if (!grow_pending_) return;
    grow_pending_ = false;
    // A bigger atlas starts empty, like a reset.
    if (!renderer || !create_dynamic_atlas(renderer, kDynamicAtlasMaxSize)) {
        grow_failed_ = true;  // the 2048 atlas is still there and still used
        return;
    }
    dynamic_x_ = 0;
    dynamic_y_ = 0;
    dynamic_row_h_ = 0;
    for (auto& cache : dynamic_glyph_cache_) cache.clear();
    for (auto& cache : cluster_glyph_cache_) cache.clear();
    ligature_glyph_cache_.clear();
}

bool FontManager::has_ligature_glyph(char32_t codepoint) const {
    return font_ && TTF_FontHasGlyph(font_, codepoint);
}

const GlyphInfo* FontManager::get_ligature_glyph(SDL_Renderer* renderer, char32_t codepoint) const {
    auto it = ligature_glyph_cache_.find(codepoint);
    if (it != ligature_glyph_cache_.end()) {
        return &it->second;
    }

    if (!renderer || !dynamic_atlas_texture_ || !ligature_font_) {
        // No ligature-size font instance available (e.g. it failed to
        // load) -- fall back to the normal-size glyph rather than nothing;
        // terminal_grid's existing upscale still makes it fill the cell
        // span, just softer.
        return get_glyph(renderer, codepoint);
    }

    SDL_Color white = {255, 255, 255, 255};
    SDL_Surface* glyph_surf = TTF_RenderGlyph_Blended(ligature_font_, codepoint, white);
    if (!glyph_surf) {
        return get_glyph(renderer, codepoint);
    }

    int w = glyph_surf->w;
    int h = glyph_surf->h;

    if (dynamic_x_ + w + 4 > dynamic_atlas_size_) {
        dynamic_x_ = 0;
        dynamic_y_ += dynamic_row_h_ + 4;
        dynamic_row_h_ = 0;
    }

    if (dynamic_y_ + h + 4 > dynamic_atlas_size_ && !reset_dynamic_atlas()) {
        SDL_DestroySurface(glyph_surf);
        return nullptr;
    }

    SDL_Rect dst_rect = { dynamic_x_, dynamic_y_, w, h };
    SDL_Surface* converted_surf = SDL_ConvertSurface(glyph_surf, SDL_PIXELFORMAT_RGBA32);
    if (converted_surf) {
        SDL_UpdateTexture(dynamic_atlas_texture_, &dst_rect, converted_surf->pixels, converted_surf->pitch);
        SDL_DestroySurface(converted_surf);
    } else {
        SDL_UpdateTexture(dynamic_atlas_texture_, &dst_rect, glyph_surf->pixels, glyph_surf->pitch);
    }

    int adv = 0;
    TTF_GetGlyphMetrics(ligature_font_, codepoint, nullptr, nullptr, nullptr, nullptr, &adv);
    float actual_advance = adv > 0 ? static_cast<float>(adv) : static_cast<float>(w);

    GlyphInfo info;
    info.src_rect = {
        static_cast<float>(dynamic_x_),
        static_cast<float>(dynamic_y_),
        static_cast<float>(w),
        static_cast<float>(h)
    };
    info.advance = actual_advance;
    info.is_color = false;
    info.in_dynamic_atlas = true;

    ligature_glyph_cache_[codepoint] = info;

    dynamic_x_ += w + 4;
    dynamic_row_h_ = std::max(dynamic_row_h_, h);

    SDL_DestroySurface(glyph_surf);

    return &ligature_glyph_cache_[codepoint];
}
