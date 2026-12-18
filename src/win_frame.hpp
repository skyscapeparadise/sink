#pragma once

// sink's own title bar on Windows (win_frame.cpp) and Linux
// (win_frame_linux.cpp): the window's content runs
// up into the title bar, where sink draws its tabs, menu button and the
// minimize/maximize/close buttons (title_bar.cpp). Windows still does the
// window management -- dragging, double-click to maximize, Aero Snap, resize
// edges, the system menu, and Windows 11's snap layouts over the maximize
// button -- because hit-testing tells it which part of the strip is which.
//
// Also the tab groups: Windows has no tabbed windows, so sink groups its
// own. As on macOS, each tab is a window of its own; the group shows one at a
// time, at one position and size, and sink draws the strip of tabs.
//
// On Linux the window manager does the same through SDL's hit-test
// (xdg_toplevel move and resize on Wayland, _NET_WM_MOVERESIZE on X11):
// dragging, the resize edges (the window has no border of its own), and
// double-click to maximize (sink's SDL patch
// sdl3-draggable-double-click.patch). The window buttons are sink's to
// handle there (caption_event).
//
// Everything here runs on the main thread (SDL's window procedure does).

#include "own_title_bar.hpp"

#if defined(SINK_OWN_TITLE_BAR)

#include <SDL3/SDL.h>

#include <vector>

namespace win_frame {

enum Caption { kNone = 0, kMinimize, kMaximize, kClose };

// Takes over the title bar of `window`. Call once, before it's first shown.
void install(SDL_Window* window);

// For a window that keeps Windows' own title bar (Settings): makes it the
// dark one, whatever the system theme (sink's panels are dark), and keeps
// the window the same size in points when Windows' zoom changes, as install()
// does for sink's own windows.
void use_standard_frame(SDL_Window* window);

// Where things are in the strip, in window points. `strip_height` 0 (full
// screen) leaves the whole window to the content. `interactive` are the
// parts sink handles itself (tabs, the menu and new-tab buttons); the rest
// of the strip drags the window.
void set_layout(SDL_Window* window, float strip_height,
                const SDL_FRect& minimize, const SDL_FRect& maximize, const SDL_FRect& close,
                const std::vector<SDL_FRect>& interactive);

// The caption button under the pointer, and the one being pressed.
Caption hovered(SDL_Window* window);
Caption pressed(SDL_Window* window);
bool is_maximized(SDL_Window* window);

// A mouse event over `window`'s caption buttons, which sink handles itself
// on Linux: hover, press, and minimize/maximize/close on release over the
// pressed one. True when it was for them and goes no further. Always false
// on Windows, whose window manager handles them (hit-testing).
bool caption_event(SDL_Window* window, const SDL_Event& event);

// ---- tab groups ----------------------------------------------------------------

// Puts `child` in `parent`'s group, at the end, and shows it in the parent's
// place (once it has drawn: see presented()).
void add_tab(SDL_Window* parent, SDL_Window* child);
// The tabs in `window`'s group, in order (just `window` if it has none), and
// which of them is showing.
std::vector<SDL_Window*> tabs_of(SDL_Window* window, int* selected = nullptr);
// Shows the index-th tab (0-based) of `window`'s group.
void select_tab(SDL_Window* window, int index);
// Moves the tab at `from` to `to` (both 0-based) in `window`'s group; the
// one showing stays showing.
void move_tab(SDL_Window* window, int from, int to);
// Shows a window that isn't in a group yet (a new window, not a new tab).
void show_new_window(SDL_Window* window);

// Windows' warning icon over sink's taskbar buttons, or none: what macOS
// shows as a badge on the Dock icon (while input is broadcast).
void set_badge(bool warning);

// Call after each SDL_RenderPresent. New windows and tabs are shown only
// once they have drawn a frame (add_tab and show_new_window wait for it);
// shown any sooner, a window is white until its first frame arrives.
// Also puts the window's swapchain on screen (bind_swapchain).
void presented(SDL_Window* window);

// ---- see-through windows (the clear and frosted glass backgrounds) -------------

// sink's terminal windows are SDL_WINDOW_TRANSPARENT, which (with sink's SDL
// patch) gives them a Direct3D swapchain made for DirectComposition: the
// only kind whose alpha Windows honours. This shows it, in a visual over the
// window, and again whenever SDL makes a new one.
void bind_swapchain(SDL_Window* window);
// Takes the swapchain out of its visual. Call before destroying the window's
// renderer: the visual otherwise keeps the old Direct3D device alive.
void unbind_swapchain(SDL_Window* window);
// The frosted glass: Windows blurs what's behind the window's see-through
// parts. (macOS's glass also takes a roughness; Windows' blur has one
// strength.)
void set_blur(SDL_Window* window, bool on);

} // namespace win_frame

#endif // SINK_OWN_TITLE_BAR
