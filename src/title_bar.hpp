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

// ---- the menu ------------------------------------------------------------------
//
// What the menu button opens: sink's menus (macOS's menu bar) in one list,
// drawn as a card under the button, in the strip's style. One level of
// submenus, for the presets. Driven entirely from main.cpp: it opens the
// menu with the items, hands it the pointer and keys while it's open, and
// runs the action of whatever is picked.

struct MenuItem {
    std::string label;     // empty: a separator
    std::string shortcut;  // as Windows shows it ("Ctrl+Shift+T"), or empty
    std::string action;    // what main.cpp runs when it's picked
    bool checked = false;
    bool enabled = true;
    std::vector<MenuItem> submenu;  // a submenu opens instead of an action
};

struct Menu {
    bool open = false;
    std::vector<MenuItem> items;
    SDL_FPoint anchor{};  // the card's top-left, in points
    int hovered = -1;     // row in items, -1 for none
    int sub_open = -1;    // the row whose submenu is showing
    int sub_hovered = -1;
    // Where things are, in points, from the last menu_layout().
    SDL_FRect box{}, sub_box{};
    std::vector<SDL_FRect> rows, sub_rows;
};

void open_menu(Menu& menu, std::vector<MenuItem> items, SDL_FPoint anchor);
void close_menu(Menu& menu);

// Sizes the card to its text and keeps it (and the submenu) inside the
// window; run before drawing and before hit-testing a new frame's events.
void menu_layout(Menu& menu, SDL_Renderer* renderer, FontManager& font, float scale, float window_w,
                 float window_h);
void draw_menu(SDL_Renderer* renderer, FontManager& font, const Menu& menu, float scale);

// Input while the menu is open. Each returns the action picked, if any;
// clicking outside the card closes the menu, as does Escape.
void menu_pointer(Menu& menu, float x, float y);
std::string menu_click(Menu& menu, float x, float y);
std::string menu_key(Menu& menu, SDL_Keycode key);

} // namespace title_bar
