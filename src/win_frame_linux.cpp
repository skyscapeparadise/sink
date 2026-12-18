// sink's own title bar on Linux: the Linux side of win_frame.hpp.
//
// The window has no border or title bar from the desktop (SDL draws none
// once it's borderless); sink draws its own (title_bar.cpp) and tells the
// window manager, through SDL's hit-test, which parts of the window are
// which: the strip drags the window, a band round the edges resizes it, and
// sink's own controls and the window buttons are left to sink. SDL turns
// those into xdg_toplevel move/resize on Wayland and _NET_WM_MOVERESIZE on
// X11, so the compositor does the dragging, snapping and resizing as it does
// for any window.
//
// The tabs aren't here: on Linux a window's tabs share it (TabGroup,
// app_state.hpp), and main.cpp keeps them. The tab functions below are what
// win_frame.hpp asks of every platform, for a window that's its own only tab.

#include "win_frame.hpp"
#include "sdl_pixels.hpp"
#include "blur_linux.hpp"

#if defined(__linux__)

#include <unordered_map>

namespace win_frame {

namespace {

// The band round the window's edges that resizes it, in points. Inside the
// window, since there's no border outside it to grab.
constexpr float kResizeBand = 6.0f;

struct Frame {
    float strip = 0.0f;  // 0: full screen, the content has the whole window
    SDL_FRect buttons[4] = {};  // indexed by Caption; [kNone] unused
    std::vector<SDL_FRect> interactive;
    Caption hovered = kNone;
    Caption pressed = kNone;
};

// By window id. A closed window's entry stays (SDL doesn't reuse ids): a few
// dozen bytes a window, until the tab rework gives frames to tab groups.
std::unordered_map<SDL_WindowID, Frame> g_frames;

Frame* frame_of(SDL_Window* window) {
    if (!window) return nullptr;
    auto it = g_frames.find(SDL_GetWindowID(window));
    return it == g_frames.end() ? nullptr : &it->second;
}

bool inside(const SDL_FRect& r, float x, float y) {
    return r.w > 0.0f && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

Caption caption_at(const Frame& f, float x, float y) {
    for (Caption c : { kMinimize, kMaximize, kClose }) {
        if (inside(f.buttons[c], x, y)) return c;
    }
    return kNone;
}

// SDL asks on every pointer move; the answer for where the pointer is now
// decides what a left press there does. Coordinates are the window's own:
// points on Wayland, as set_layout's are, and pixels on X11, which are
// brought to points here (sdl_pixels.hpp).
SDL_HitTestResult SDLCALL hit_test(SDL_Window* window, const SDL_Point* point, void*) {
    const Frame* f = frame_of(window);
    if (!f) return SDL_HITTEST_NORMAL;
    const float s = sdl_works_in_pixels() ? pixels_per_point(window) : 1.0f;
    const float x = static_cast<float>(point->x) / s;
    const float y = static_cast<float>(point->y) / s;

    const SDL_WindowFlags flags = SDL_GetWindowFlags(window);
    if (!(flags & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN))) {
        int pw = 0, ph = 0;
        SDL_GetWindowSize(window, &pw, &ph);
        const float w = pw / s, h = ph / s;
        const bool left = x < kResizeBand, right = x >= w - kResizeBand;
        const bool top = y < kResizeBand, bottom = y >= h - kResizeBand;
        if (top && left) return SDL_HITTEST_RESIZE_TOPLEFT;
        if (top && right) return SDL_HITTEST_RESIZE_TOPRIGHT;
        if (bottom && left) return SDL_HITTEST_RESIZE_BOTTOMLEFT;
        if (bottom && right) return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
        if (left) return SDL_HITTEST_RESIZE_LEFT;
        if (right) return SDL_HITTEST_RESIZE_RIGHT;
        if (bottom) return SDL_HITTEST_RESIZE_BOTTOM;
        // The top edge, but not over the window buttons, which run up to it.
        if (top && caption_at(*f, x, y) == kNone) return SDL_HITTEST_RESIZE_TOP;
    }

    if (y >= f->strip) return SDL_HITTEST_NORMAL;
    if (caption_at(*f, x, y) != kNone) return SDL_HITTEST_NORMAL;
    for (const SDL_FRect& r : f->interactive) {
        if (inside(r, x, y)) return SDL_HITTEST_NORMAL;
    }
    return SDL_HITTEST_DRAGGABLE;
}

} // namespace

void install(SDL_Window* window) {
    if (!window) return;
    g_frames[SDL_GetWindowID(window)] = Frame{};
    SDL_SetWindowBordered(window, false);
    SDL_SetWindowHitTest(window, hit_test, nullptr);
}

// Settings keeps the desktop's own title bar, as on macOS.
void use_standard_frame(SDL_Window*) {}

void set_layout(SDL_Window* window, float strip_height,
                const SDL_FRect& minimize, const SDL_FRect& maximize, const SDL_FRect& close,
                const std::vector<SDL_FRect>& interactive) {
    Frame* f = frame_of(window);
    if (!f) return;
    f->strip = strip_height;
    f->buttons[kMinimize] = minimize;
    f->buttons[kMaximize] = maximize;
    f->buttons[kClose] = close;
    f->interactive = interactive;
}

Caption hovered(SDL_Window* window) {
    const Frame* f = frame_of(window);
    return f ? f->hovered : kNone;
}

Caption pressed(SDL_Window* window) {
    const Frame* f = frame_of(window);
    return f ? f->pressed : kNone;
}

bool is_maximized(SDL_Window* window) {
    return window && (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED);
}

// As on Windows: a button acts when it's released over, having been pressed
// there; let go anywhere else and nothing happens.
bool caption_event(SDL_Window* window, const SDL_Event& event) {
    Frame* f = frame_of(window);
    if (!f) return false;
    switch (event.type) {
    case SDL_EVENT_MOUSE_MOTION:
        f->hovered = caption_at(*f, event.motion.x, event.motion.y);
        return f->pressed != kNone;  // a press on a button keeps the pointer
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        f->hovered = kNone;
        return false;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (event.button.button != SDL_BUTTON_LEFT) return caption_at(*f, event.button.x, event.button.y) != kNone;
        f->pressed = caption_at(*f, event.button.x, event.button.y);
        return f->pressed != kNone;
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (event.button.button != SDL_BUTTON_LEFT || f->pressed == kNone) return false;
        const Caption was = f->pressed;
        f->pressed = kNone;
        if (caption_at(*f, event.button.x, event.button.y) != was) return true;
        switch (was) {
        case kMinimize:
            SDL_MinimizeWindow(window);
            break;
        case kMaximize:
            if (is_maximized(window)) SDL_RestoreWindow(window);
            else SDL_MaximizeWindow(window);
            break;
        case kClose: {
            // The same event as any other close, so it goes the same way.
            SDL_Event e{};
            e.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
            e.window.windowID = SDL_GetWindowID(window);
            SDL_PushEvent(&e);
            break;
        }
        case kNone:
            break;
        }
        return true;
    }
    default:
        return false;
    }
}

// ---- tab groups: main.cpp's own on Linux (see the top of this file) ---------------

void add_tab(SDL_Window*, SDL_Window* child) {
    if (child) SDL_ShowWindow(child);
}

std::vector<SDL_Window*> tabs_of(SDL_Window* window, int* selected) {
    if (selected) *selected = 0;
    return window ? std::vector<SDL_Window*>{ window } : std::vector<SDL_Window*>{};
}

void select_tab(SDL_Window*, int) {}
void move_tab(SDL_Window*, int, int) {}

void show_new_window(SDL_Window* window) {
    if (window) SDL_ShowWindow(window);
}

// Linux has no standard badge for a window's taskbar entry.
void set_badge(bool) {}

void presented(SDL_Window*) {}

// ---- see-through windows ----------------------------------------------------
// The window is made transparent (main.cpp) and SDL's swapchain keeps its
// alpha, so there's no swapchain of sink's own to bind. The frosted glass's
// blur is the desktop's (blur_linux.cpp); the window lets go of it before it
// goes, as Windows' unbinds its swapchain.
void bind_swapchain(SDL_Window*) {}
void unbind_swapchain(SDL_Window* window) { linux_blur::forget(window); }
void set_blur(SDL_Window* window, bool on) { linux_blur::set(window, on); }

} // namespace win_frame

#endif // __linux__
