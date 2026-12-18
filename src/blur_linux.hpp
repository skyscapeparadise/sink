#pragma once

// Frosted glass on Linux: the desktop blurring what's behind a see-through
// window, where it can (KWin, on Wayland and X11). See blur_linux.cpp.

#include <SDL3/SDL.h>

namespace linux_blur {

// Blurs what's behind `window`, or stops.
void set(SDL_Window* window, bool on);

// Lets go of the window's blur before the window goes.
void forget(SDL_Window* window);

} // namespace linux_blur
