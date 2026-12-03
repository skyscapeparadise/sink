#pragma once

// The strip across the top of a sink window on Windows, drawn by sink in its
// own style (the dark cards and teal of Settings): the menu button, the tabs,
// a new-tab button, and minimize/maximize/close. Windows doesn't draw a title
// bar for sink at all (see win_frame.hpp); this is it.
//
// Plain SDL drawing and geometry, in window points. main.cpp supplies what's
// in it each frame and acts on what's clicked.

#include "font_manager.hpp"

#include <SDL3/SDL.h>

#include <string>
#include <vector>

namespace title_bar {

struct Model {
    std::vector<std::string> tab_titles;
    int selected = 0;
    float width = 0.0f;        // window width, points
    float height = 0.0f;       // strip height, points
    bool focused = true;       // the window has keyboard focus
    bool maximized = false;
    int caption_hovered = 0;   // win_frame::Caption
    int caption_pressed = 0;
};

struct Layout {
    SDL_FRect menu{}, new_tab{}, minimize{}, maximize{}, close{};
    std::vector<SDL_FRect> tabs, tab_closes;
};

enum class Hit { None, Menu, NewTab, Tab, TabClose };

Layout layout(const Model& model);

// What's at (x, y), in points. `tab` is set for Tab and TabClose.
Hit hit(const Layout& layout, float x, float y, int* tab = nullptr);

// Draws the strip. `scale` is pixels per point; (mouse_x, mouse_y) is the
// pointer in points, or negative when it's elsewhere. `font` is the strip's
// own font (Mona Sans, like Settings), loaded at 12pt times `scale`.
void draw(SDL_Renderer* renderer, FontManager& font, const Model& model, const Layout& layout,
          float scale, float mouse_x, float mouse_y);

} // namespace title_bar
