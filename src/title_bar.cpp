#include "title_bar.hpp"

#include <algorithm>
#include <cmath>

namespace title_bar {
namespace {

// Settings' palette (settings_ui.cpp), so the strip reads as part of sink.
constexpr SDL_FColor kCard      = { 0.06f, 0.08f, 0.10f, 0.85f };
constexpr SDL_FColor kTeal      = { 0.0f, 0.8f, 0.8f, 0.55f };
constexpr SDL_FColor kHover     = { 1.0f, 1.0f, 1.0f, 0.08f };
constexpr SDL_FColor kPress     = { 1.0f, 1.0f, 1.0f, 0.05f };
constexpr SDL_FColor kHairline  = { 1.0f, 1.0f, 1.0f, 0.12f };
// The one colour taken from Windows rather than sink: a close button that
// turns red under the pointer is too ingrained to change.
constexpr SDL_FColor kCloseRed  = { 0.77f, 0.11f, 0.11f, 1.0f };
// Over the background, so the strip stays legible on a bright video.
constexpr SDL_FColor kVeil      = { 0.02f, 0.03f, 0.05f, 0.35f };

constexpr float kCaptionW = 46.0f;   // Windows' own caption button width
constexpr float kMenuW = 34.0f;
constexpr float kNewTabW = 30.0f;
constexpr float kTabMin = 90.0f, kTabMax = 220.0f;
constexpr float kTabInset = 5.0f;    // tabs sit this far in from the strip's top and bottom
constexpr float kDragReserve = 48.0f;  // always some empty strip to drag by

bool contains(const SDL_FRect& r, float x, float y) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

SDL_FColor with_alpha(SDL_FColor c, float a) { c.a *= a; return c; }

SDL_FRect px(const SDL_FRect& r, float s) { return { r.x * s, r.y * s, r.w * s, r.h * s }; }

void fill_rect(SDL_Renderer* r, const SDL_FRect& rect, SDL_FColor c) {
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColorFloat(r, c.r, c.g, c.b, c.a);
    SDL_RenderFillRect(r, &rect);
}

// A filled rectangle with rounded corners: a triangle fan, as Settings draws them.
void fill_rounded(SDL_Renderer* r, const SDL_FRect& rect, SDL_FColor c, float radius) {
    radius = std::min(radius, std::min(rect.w, rect.h) / 2.0f);
    if (radius <= 0.5f) { fill_rect(r, rect, c); return; }
    const SDL_FPoint corners[4] = {
        { rect.x + radius, rect.y + radius }, { rect.x + rect.w - radius, rect.y + radius },
        { rect.x + rect.w - radius, rect.y + rect.h - radius }, { rect.x + radius, rect.y + rect.h - radius } };
    const float start[4] = { SDL_PI_F, 1.5f * SDL_PI_F, 0.0f, 0.5f * SDL_PI_F };
    std::vector<SDL_Vertex> v;
    v.push_back({ { rect.x + rect.w / 2, rect.y + rect.h / 2 }, c, { 0, 0 } });
    constexpr int kSegments = 6;
    for (int k = 0; k < 4; ++k) {
        for (int s = 0; s <= kSegments; ++s) {
            const float t = start[k] + (float(s) / kSegments) * 0.5f * SDL_PI_F;
            v.push_back({ { corners[k].x + radius * std::cos(t), corners[k].y + radius * std::sin(t) }, c, { 0, 0 } });
        }
    }
    std::vector<int> idx;
    const int n = static_cast<int>(v.size()) - 1;
    for (int i = 1; i <= n; ++i) { idx.push_back(0); idx.push_back(i); idx.push_back(i == n ? 1 : i + 1); }
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_RenderGeometry(r, nullptr, v.data(), static_cast<int>(v.size()), idx.data(), static_cast<int>(idx.size()));
}

// A rounded outline: the filled shape, less the same shape inset.
void outline_rounded(SDL_Renderer* r, const SDL_FRect& rect, SDL_FColor c, float radius, float width) {
    // Four edge strips and four corner arcs, built as one strip of quads.
    radius = std::min(radius, std::min(rect.w, rect.h) / 2.0f);
    const SDL_FPoint corners[4] = {
        { rect.x + radius, rect.y + radius }, { rect.x + rect.w - radius, rect.y + radius },
        { rect.x + rect.w - radius, rect.y + rect.h - radius }, { rect.x + radius, rect.y + rect.h - radius } };
    const float start[4] = { SDL_PI_F, 1.5f * SDL_PI_F, 0.0f, 0.5f * SDL_PI_F };
    std::vector<SDL_FPoint> outer, inner;
    constexpr int kSegments = 6;
    for (int k = 0; k < 4; ++k) {
        for (int s = 0; s <= kSegments; ++s) {
            const float t = start[k] + (float(s) / kSegments) * 0.5f * SDL_PI_F;
            outer.push_back({ corners[k].x + radius * std::cos(t), corners[k].y + radius * std::sin(t) });
            const float ri = std::max(0.0f, radius - width);
            inner.push_back({ corners[k].x + ri * std::cos(t), corners[k].y + ri * std::sin(t) });
        }
    }
    std::vector<SDL_Vertex> v;
    std::vector<int> idx;
    const int n = static_cast<int>(outer.size());
    for (int i = 0; i < n; ++i) {
        v.push_back({ outer[i], c, { 0, 0 } });
        v.push_back({ inner[i], c, { 0, 0 } });
    }
    for (int i = 0; i < n; ++i) {
        const int a = 2 * i, b = 2 * ((i + 1) % n);
        idx.insert(idx.end(), { a, a + 1, b, b, a + 1, b + 1 });
    }
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_RenderGeometry(r, nullptr, v.data(), static_cast<int>(v.size()), idx.data(), static_cast<int>(idx.size()));
}

// A line `width` pixels thick, as a quad: SDL_RenderLine is one pixel and
// aliased, which shows on the close button's diagonals.
void line(SDL_Renderer* r, float x1, float y1, float x2, float y2, float width, SDL_FColor c) {
    const float dx = x2 - x1, dy = y2 - y1;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len <= 0.0f) return;
    const float nx = -dy / len * width / 2, ny = dx / len * width / 2;
    const SDL_Vertex v[4] = { { { x1 + nx, y1 + ny }, c, {} }, { { x1 - nx, y1 - ny }, c, {} },
                              { { x2 + nx, y2 + ny }, c, {} }, { { x2 - nx, y2 - ny }, c, {} } };
    const int idx[6] = { 0, 1, 2, 2, 1, 3 };
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_RenderGeometry(r, nullptr, v, 4, idx, 6);
}

void outline_box(SDL_Renderer* r, float x, float y, float w, float h, float t, SDL_FColor c) {
    fill_rect(r, { x, y, w, t }, c);
    fill_rect(r, { x, y + h - t, w, t }, c);
    fill_rect(r, { x, y, t, h }, c);
    fill_rect(r, { x + w - t, y, t, h }, c);
}

// UTF-8 to code points; a bad byte becomes U+FFFD and decoding goes on.
std::u32string decode(const std::string& s) {
    std::u32string out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (len == 0 || i + len > s.size()) { out.push_back(0xFFFD); ++i; continue; }
        char32_t cp = len == 1 ? c : c & (0x7F >> len);
        for (int k = 1; k < len; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        out.push_back(cp);
        i += static_cast<size_t>(len);
    }
    return out;
}

// How much to scale a glyph to fit the line: only emoji need it, whose fonts
// may come in one size, far bigger than the text.
float fit(const FontManager& font, const GlyphInfo& g) {
    const float line = font.get_cell_height();
    return g.is_color && g.src_rect.h > line ? line / g.src_rect.h : 1.0f;
}

float advance_of(const FontManager& font, const GlyphInfo& g) {
    return std::max(g.advance, g.src_rect.w) * fit(font, g);
}

float advance_of(SDL_Renderer* r, FontManager& font, char32_t cp) {
    const GlyphInfo* g = font.get_glyph(r, cp);
    return g ? advance_of(font, *g) : 0.0f;
}

// Draws `text` from (x, y) in pixels, cut short with an ellipsis to fit
// `max_w` pixels.
void draw_text(SDL_Renderer* r, FontManager& font, const std::string& text, float x, float y, float max_w,
               SDL_FColor c) {
    std::u32string cps = decode(text);
    float w = 0.0f;
    for (char32_t cp : cps) w += advance_of(r, font, cp);
    if (w > max_w) {
        // An ellipsis, or three dots in a font without one (which gives the
        // ASCII atlas's space for it).
        const GlyphInfo* dots = font.get_glyph(r, U'…');
        const std::u32string ellipsis = dots && dots->in_dynamic_atlas ? U"…" : U"...";
        float ell = 0.0f;
        for (char32_t cp : ellipsis) ell += advance_of(r, font, cp);
        while (!cps.empty() && w + ell > max_w) { w -= advance_of(r, font, cps.back()); cps.pop_back(); }
        cps += ellipsis;
    }
    // Glyph lookups can re-pack the atlas, so the texture is fetched per glyph.
    for (char32_t cp : cps) {
        const GlyphInfo* g = font.get_glyph(r, cp);
        if (!g) continue;
        SDL_Texture* atlas = g->in_dynamic_atlas ? font.get_dynamic_atlas_texture() : font.get_atlas_texture();
        if (!atlas) return;
        if (!g->is_color) SDL_SetTextureColorModFloat(atlas, c.r, c.g, c.b);
        SDL_SetTextureAlphaModFloat(atlas, c.a);
        const float k = fit(font, *g);
        const SDL_FRect dst = { x, y, g->src_rect.w * k, g->src_rect.h * k };
        SDL_RenderTexture(r, atlas, &g->src_rect, &dst);
        SDL_SetTextureColorModFloat(atlas, 1, 1, 1);
        SDL_SetTextureAlphaModFloat(atlas, 1);
        x += advance_of(font, *g);
    }
}

} // namespace

Layout layout(const Model& m) {
    Layout l;
    const float h = m.height;
    l.close    = { m.width - kCaptionW, 0, kCaptionW, h };
    l.maximize = { m.width - 2 * kCaptionW, 0, kCaptionW, h };
    l.minimize = { m.width - 3 * kCaptionW, 0, kCaptionW, h };
    l.menu = { 6, kTabInset, kMenuW - 6, h - 2 * kTabInset };

    const int n = std::max<int>(1, static_cast<int>(m.tab_titles.size()));
    const float tabs_x = kMenuW + 6;
    const float avail = l.minimize.x - tabs_x - kNewTabW - kDragReserve;
    const float tab_w = std::clamp(avail / n, kTabMin, kTabMax);
    for (int i = 0; i < n; ++i) {
        const SDL_FRect tab = { tabs_x + i * tab_w, kTabInset, tab_w - 2, h - 2 * kTabInset };
        l.tabs.push_back(tab);
        const float s = std::min(16.0f, tab.h - 6);
        l.tab_closes.push_back({ tab.x + tab.w - s - 5, tab.y + (tab.h - s) / 2, s, s });
    }
    const float after = tabs_x + n * tab_w;
    l.new_tab = { after + 2, kTabInset, kNewTabW - 4, h - 2 * kTabInset };
    return l;
}

Hit hit(const Layout& l, float x, float y, int* tab) {
    if (contains(l.menu, x, y)) return Hit::Menu;
    if (contains(l.new_tab, x, y)) return Hit::NewTab;
    for (size_t i = 0; i < l.tabs.size(); ++i) {
        if (!contains(l.tabs[i], x, y)) continue;
        if (tab) *tab = static_cast<int>(i);
        // Only a tab with more than itself to fall back on can be closed
        // from its strip; the last one closes with the window.
        return l.tabs.size() > 1 && contains(l.tab_closes[i], x, y) ? Hit::TabClose : Hit::Tab;
    }
    return Hit::None;
}

void draw(SDL_Renderer* r, FontManager& font, const Model& m, const Layout& l,
          float s, float mx, float my) {
    font.begin_frame(r);  // the strip's font is its own, so nothing else does
    const float text_alpha = m.focused ? 1.0f : 0.6f;
    const float t = std::max(1.0f, std::round(s));  // a 1pt stroke, in whole pixels

    fill_rect(r, px({ 0, 0, m.width, m.height }, s), kVeil);

    // ---- menu button: three bars
    {
        const bool hot = contains(l.menu, mx, my);
        if (hot) fill_rounded(r, px(l.menu, s), kHover, 6 * s);
        const float cx = (l.menu.x + l.menu.w / 2) * s, cy = (l.menu.y + l.menu.h / 2) * s;
        const SDL_FColor c = with_alpha({ 1, 1, 1, 0.85f }, text_alpha);
        for (int i = -1; i <= 1; ++i) fill_rect(r, { cx - 6 * s, cy + i * 4 * s - t / 2, 12 * s, t }, c);
    }

    // ---- tabs
    const float text_h = font.get_cell_height();
    const int n = static_cast<int>(l.tabs.size());
    for (int i = 0; i < n; ++i) {
        const SDL_FRect tab = l.tabs[i];
        const bool selected = i == m.selected;
        const bool hot = contains(tab, mx, my);
        if (selected) {
            fill_rounded(r, px(tab, s), kCard, 6 * s);
            outline_rounded(r, px(tab, s), with_alpha(kTeal, m.focused ? 1.0f : 0.5f), 6 * s, t);
        } else if (hot) {
            fill_rounded(r, px(tab, s), kHover, 6 * s);
        } else if (i + 1 < n && i + 1 != m.selected && !contains(l.tabs[i + 1], mx, my)) {
            // A hairline between two quiet tabs, so they read as separate.
            fill_rect(r, { (tab.x + tab.w + 1) * s - t / 2, (tab.y + 6) * s, t, (tab.h - 12) * s }, kHairline);
        }
        const bool show_close = n > 1 && (selected || hot);
        const float text_x = (tab.x + 10) * s;
        const float text_max = (tab.w - 20 - (show_close ? l.tab_closes[i].w + 4 : 0)) * s;
        const std::string& title = i < static_cast<int>(m.tab_titles.size()) ? m.tab_titles[i] : std::string();
        const SDL_FColor tc = with_alpha({ 1, 1, 1, selected ? 0.95f : 0.6f }, text_alpha);
        draw_text(r, font, title, text_x, (tab.y + tab.h / 2) * s - text_h / 2, text_max, tc);

        if (show_close) {
            const SDL_FRect x = l.tab_closes[i];
            if (contains(x, mx, my)) fill_rounded(r, px(x, s), { 1, 1, 1, 0.15f }, 4 * s);
            const float cx = (x.x + x.w / 2) * s, cy = (x.y + x.h / 2) * s, a = 3.5f * s;
            const SDL_FColor xc = with_alpha({ 1, 1, 1, 0.8f }, text_alpha);
            line(r, cx - a, cy - a, cx + a, cy + a, t, xc);
            line(r, cx - a, cy + a, cx + a, cy - a, t, xc);
        }
    }

    // ---- new tab: a plus
    {
        if (contains(l.new_tab, mx, my)) fill_rounded(r, px(l.new_tab, s), kHover, 6 * s);
        const float cx = (l.new_tab.x + l.new_tab.w / 2) * s, cy = (l.new_tab.y + l.new_tab.h / 2) * s;
        const SDL_FColor c = with_alpha({ 1, 1, 1, 0.8f }, text_alpha);
        fill_rect(r, { cx - 5 * s, cy - t / 2, 10 * s, t }, c);
        fill_rect(r, { cx - t / 2, cy - 5 * s, t, 10 * s }, c);
    }

    // ---- minimize, maximize/restore, close. Windows reports the hover and
    // press here (they're non-client areas, so SDL never sees the pointer).
    const SDL_FRect* buttons[3] = { &l.minimize, &l.maximize, &l.close };
    for (int b = 0; b < 3; ++b) {
        const SDL_FRect box = px(*buttons[b], s);
        const bool hot = m.caption_hovered == b + 1, down = m.caption_pressed == b + 1;
        const bool is_close = b == 2;
        if (hot || down) fill_rect(r, box, is_close ? kCloseRed : (down ? kPress : kHover));
        const float cx = box.x + box.w / 2, cy = box.y + box.h / 2, a = 5 * s;
        const SDL_FColor c = with_alpha({ 1, 1, 1, (hot && is_close) ? 1.0f : 0.85f }, text_alpha);
        if (b == 0) {
            fill_rect(r, { cx - a, cy - t / 2, 2 * a, t }, c);
        } else if (b == 1) {
            if (m.maximized) {
                // Restore: a box with another behind it.
                const float o = 2 * s;
                outline_box(r, cx - a, cy - a + o, 2 * a - o, 2 * a - o, t, c);
                fill_rect(r, { cx - a + o, cy - a, 2 * a - o, t }, c);
                fill_rect(r, { cx + a - t, cy - a, t, 2 * a - o }, c);
            } else {
                outline_box(r, cx - a, cy - a, 2 * a, 2 * a, t, c);
            }
        } else {
            line(r, cx - a, cy - a, cx + a, cy + a, t, c);
            line(r, cx - a, cy + a, cx + a, cy - a, t, c);
        }
    }
}

// ---- the menu ------------------------------------------------------------------

namespace {

constexpr float kRowH = 26.0f;       // an item's height, points
constexpr float kSepH = 9.0f;        // a separator's
constexpr float kCardPad = 5.0f;     // inside the card, around the rows
constexpr float kTextLeft = 28.0f;   // where labels start: room for a check
constexpr float kShortcutGap = 36.0f;
constexpr float kArrowRoom = 18.0f;  // a submenu's chevron
constexpr float kMenuMinW = 220.0f;
constexpr SDL_FColor kMenuCard  = { 0.05f, 0.06f, 0.08f, 1.0f };  // opaque: text behind showed through
constexpr SDL_FColor kMenuEdge  = { 0.0f, 0.8f, 0.8f, 0.35f };
constexpr SDL_FColor kMenuHover = { 0.0f, 0.8f, 0.8f, 0.20f };

float text_width(SDL_Renderer* r, FontManager& font, const std::string& text) {
    float w = 0.0f;
    for (char32_t cp : decode(text)) w += advance_of(r, font, cp);
    return w;
}

bool selectable(const MenuItem& item) { return !item.label.empty() && item.enabled; }

// The rows of `items` from `top`, at `x` and `w` wide.
std::vector<SDL_FRect> rows_of(const std::vector<MenuItem>& items, float x, float top, float w) {
    std::vector<SDL_FRect> rows;
    float y = top + kCardPad;
    for (const MenuItem& item : items) {
        const float h = item.label.empty() ? kSepH : kRowH;
        rows.push_back({ x + kCardPad, y, w - 2 * kCardPad, h });
        y += h;
    }
    return rows;
}

float height_of(const std::vector<MenuItem>& items) {
    float h = 2 * kCardPad;
    for (const MenuItem& item : items) h += item.label.empty() ? kSepH : kRowH;
    return h;
}

float width_of(SDL_Renderer* r, FontManager& font, const std::vector<MenuItem>& items, float s) {
    float w = kMenuMinW;
    for (const MenuItem& item : items) {
        if (item.label.empty()) continue;
        float row = kTextLeft + text_width(r, font, item.label) / s + 16;
        if (!item.shortcut.empty()) row += kShortcutGap + text_width(r, font, item.shortcut) / s;
        if (!item.submenu.empty()) row += kArrowRoom;
        w = std::max(w, row + 2 * kCardPad);
    }
    return std::ceil(w);
}

int row_at(const std::vector<SDL_FRect>& rows, float x, float y) {
    for (size_t i = 0; i < rows.size(); ++i) {
        if (contains(rows[i], x, y)) return static_cast<int>(i);
    }
    return -1;
}

// The next selectable row from `from` in direction `step`, wrapping round;
// `from` itself if there's none.
int step_row(const std::vector<MenuItem>& items, int from, int step) {
    const int n = static_cast<int>(items.size());
    if (n == 0) return -1;
    int i = from;
    for (int k = 0; k < n; ++k) {
        i = i < 0 ? (step > 0 ? 0 : n - 1) : ((i + step) % n + n) % n;
        if (selectable(items[i])) return i;
    }
    return from;
}

void draw_card(SDL_Renderer* r, FontManager& font, const std::vector<MenuItem>& items, const SDL_FRect& box,
               const std::vector<SDL_FRect>& rows, int hovered, int open_row, float s) {
    const float t = std::max(1.0f, std::round(s));
    fill_rounded(r, px(box, s), kMenuCard, 8 * s);
    outline_rounded(r, px(box, s), kMenuEdge, 8 * s, t);
    const float text_h = font.get_cell_height();
    for (size_t i = 0; i < items.size() && i < rows.size(); ++i) {
        const MenuItem& item = items[i];
        const SDL_FRect row = rows[i];
        if (item.label.empty()) {
            fill_rect(r, { (row.x + 8) * s, (row.y + row.h / 2) * s - t / 2, (row.w - 16) * s, t }, kHairline);
            continue;
        }
        const bool hot = static_cast<int>(i) == hovered || static_cast<int>(i) == open_row;
        if (hot && item.enabled) fill_rounded(r, px(row, s), kMenuHover, 5 * s);
        const float alpha = item.enabled ? 0.92f : 0.35f;
        const float text_y = (row.y + row.h / 2) * s - text_h / 2;
        if (item.checked) {
            // A tick, drawn: Mona Sans has no check mark.
            const float cx = (row.x + 13) * s, cy = (row.y + row.h / 2) * s;
            const SDL_FColor c = { 0.0f, 0.85f, 0.85f, alpha };
            line(r, cx - 4 * s, cy, cx - 1.5f * s, cy + 3 * s, 1.5f * t, c);
            line(r, cx - 1.5f * s, cy + 3 * s, cx + 4 * s, cy - 3.5f * s, 1.5f * t, c);
        }
        draw_text(r, font, item.label, (row.x + kTextLeft - kCardPad) * s, text_y, (row.w - kTextLeft) * s,
                  { 1, 1, 1, alpha });
        if (!item.shortcut.empty()) {
            const float w = text_width(r, font, item.shortcut);
            draw_text(r, font, item.shortcut, (row.x + row.w - 10) * s - w, text_y, w + 1,
                      { 1, 1, 1, alpha * 0.55f });
        }
        if (!item.submenu.empty()) {
            const float cx = (row.x + row.w - 12) * s, cy = (row.y + row.h / 2) * s, a = 3.5f * s;
            const SDL_FColor c = { 1, 1, 1, alpha * 0.8f };
            line(r, cx - a / 2, cy - a, cx + a / 2, cy, t, c);
            line(r, cx + a / 2, cy, cx - a / 2, cy + a, t, c);
        }
    }
}

} // namespace

void open_menu(Menu& menu, std::vector<MenuItem> items, SDL_FPoint anchor) {
    menu = Menu{};
    menu.open = true;
    menu.items = std::move(items);
    menu.anchor = anchor;
}

void close_menu(Menu& menu) { menu = Menu{}; }

void menu_layout(Menu& menu, SDL_Renderer* r, FontManager& font, float s, float window_w, float window_h) {
    if (!menu.open) return;
    const float w = width_of(r, font, menu.items, s);
    const float h = height_of(menu.items);
    float x = std::min(menu.anchor.x, window_w - w - 4);
    float y = std::min(menu.anchor.y, window_h - h - 4);
    menu.box = { std::max(4.0f, x), std::max(4.0f, y), w, h };
    menu.rows = rows_of(menu.items, menu.box.x, menu.box.y, w);

    menu.sub_rows.clear();
    menu.sub_box = {};
    if (menu.sub_open >= 0 && menu.sub_open < static_cast<int>(menu.items.size())) {
        const std::vector<MenuItem>& sub = menu.items[menu.sub_open].submenu;
        const float sw = width_of(r, font, sub, s), sh = height_of(sub);
        const SDL_FRect row = menu.rows[menu.sub_open];
        // To the right of the card, or its left when there's no room.
        float sx = menu.box.x + menu.box.w - 4;
        if (sx + sw > window_w - 4) sx = menu.box.x - sw + 4;
        float sy = std::min(row.y - kCardPad, window_h - sh - 4);
        menu.sub_box = { std::max(4.0f, sx), std::max(4.0f, sy), sw, sh };
        menu.sub_rows = rows_of(sub, menu.sub_box.x, menu.sub_box.y, sw);
    }
}

void draw_menu(SDL_Renderer* r, FontManager& font, const Menu& menu, float s) {
    if (!menu.open) return;
    draw_card(r, font, menu.items, menu.box, menu.rows, menu.hovered, menu.sub_open, s);
    if (menu.sub_open >= 0 && !menu.sub_rows.empty()) {
        draw_card(r, font, menu.items[menu.sub_open].submenu, menu.sub_box, menu.sub_rows, menu.sub_hovered, -1, s);
    }
}

void menu_pointer(Menu& menu, float x, float y) {
    if (!menu.open) return;
    if (menu.sub_open >= 0 && contains(menu.sub_box, x, y)) {
        const int i = row_at(menu.sub_rows, x, y);
        const auto& sub = menu.items[menu.sub_open].submenu;
        menu.sub_hovered = i >= 0 && selectable(sub[i]) ? i : -1;
        menu.hovered = menu.sub_open;
        return;
    }
    if (!contains(menu.box, x, y)) {
        // Off the cards, the open submenu stays, so the pointer can cross
        // a corner on its way to it.
        if (menu.sub_open < 0) menu.hovered = -1;
        return;
    }
    const int i = row_at(menu.rows, x, y);
    menu.hovered = i >= 0 && selectable(menu.items[i]) ? i : -1;
    if (menu.hovered >= 0 && !menu.items[menu.hovered].submenu.empty()) {
        if (menu.sub_open != menu.hovered) {
            menu.sub_open = menu.hovered;
            menu.sub_hovered = -1;
        }
    } else if (menu.hovered >= 0) {
        menu.sub_open = -1;
        menu.sub_hovered = -1;
    }
}

std::string menu_click(Menu& menu, float x, float y) {
    if (!menu.open) return {};
    if (menu.sub_open >= 0 && contains(menu.sub_box, x, y)) {
        const int i = row_at(menu.sub_rows, x, y);
        const auto& sub = menu.items[menu.sub_open].submenu;
        if (i < 0 || !selectable(sub[i])) return {};
        std::string action = sub[i].action;
        close_menu(menu);
        return action;
    }
    if (!contains(menu.box, x, y)) {
        close_menu(menu);
        return {};
    }
    const int i = row_at(menu.rows, x, y);
    if (i < 0 || !selectable(menu.items[i])) return {};
    if (!menu.items[i].submenu.empty()) {
        menu.sub_open = i;
        menu.hovered = i;
        return {};
    }
    std::string action = menu.items[i].action;
    close_menu(menu);
    return action;
}

std::string menu_key(Menu& menu, SDL_Keycode key) {
    if (!menu.open) return {};
    const bool in_sub = menu.sub_open >= 0 && menu.sub_hovered >= 0;
    switch (key) {
    case SDLK_ESCAPE:
        if (in_sub) { menu.sub_hovered = -1; menu.sub_open = -1; }
        else close_menu(menu);
        return {};
    case SDLK_DOWN:
    case SDLK_UP: {
        const int step = key == SDLK_DOWN ? 1 : -1;
        if (in_sub) {
            menu.sub_hovered = step_row(menu.items[menu.sub_open].submenu, menu.sub_hovered, step);
        } else {
            menu.hovered = step_row(menu.items, menu.hovered, step);
            menu.sub_open = -1;
        }
        return {};
    }
    case SDLK_RIGHT:
        if (!in_sub && menu.hovered >= 0 && !menu.items[menu.hovered].submenu.empty()) {
            menu.sub_open = menu.hovered;
            menu.sub_hovered = step_row(menu.items[menu.hovered].submenu, -1, 1);
        }
        return {};
    case SDLK_LEFT:
        if (in_sub) { menu.sub_hovered = -1; menu.sub_open = -1; }
        return {};
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
    case SDLK_SPACE: {
        if (in_sub) {
            std::string action = menu.items[menu.sub_open].submenu[menu.sub_hovered].action;
            close_menu(menu);
            return action;
        }
        if (menu.hovered < 0 || !selectable(menu.items[menu.hovered])) return {};
        if (!menu.items[menu.hovered].submenu.empty()) return menu_key(menu, SDLK_RIGHT);
        std::string action = menu.items[menu.hovered].action;
        close_menu(menu);
        return action;
    }
    default:
        return {};
    }
}

} // namespace title_bar
