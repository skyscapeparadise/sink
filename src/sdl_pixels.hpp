#pragma once

// sink lays everything out in points, as on macOS, and draws at the display's
// scale. SDL works in points on macOS and on Wayland -- window sizes, mouse
// positions -- with the scale as the window's pixel density. On Windows and
// X11 it works in pixels, at a density of 1, and the scale is the display's
// (Windows' "Scale"; X11's Xft.dpi over 96, which KDE and GNOME set for X11
// programs when they scale the desktop): there sink converts what goes to SDL
// and what comes back.

#include <SDL3/SDL.h>

// Whether SDL's window sizes and positions are pixels rather than points.
// Known once SDL's video has started.
inline bool sdl_works_in_pixels() {
#if defined(_WIN32)
    return true;
#elif defined(__linux__)
    const char* driver = SDL_GetCurrentVideoDriver();
    return driver && SDL_strcmp(driver, "x11") == 0;
#else
    return false;
#endif
}

// Pixels per point in `window`: what layout's points are multiplied by to
// land on the right pixels. 1 without a window.
inline float pixels_per_point(SDL_Window* window) {
    if (!window) return 1.0f;
    const float s = sdl_works_in_pixels() ? SDL_GetWindowDisplayScale(window) : SDL_GetWindowPixelDensity(window);
    return s > 0.0f ? s : 1.0f;
}
