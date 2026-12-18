#pragma once

// Whether sink draws its own title bar: its tabs, the ☰ menu and the window
// buttons (title_bar.hpp), with win_frame.hpp doing the window management
// around them. On Windows (win_frame.cpp) and Linux (win_frame_linux.cpp);
// macOS has AppKit's title bar and tabs.
#if defined(_WIN32) || defined(__linux__)
#define SINK_OWN_TITLE_BAR 1
#endif

// Whether a window's tabs share its SDL window and renderer (TabGroup,
// app_state.hpp), only the selected one drawing, rather than being a window
// each. Linux, where Wayland can't put a window where the last tab was; Windows
// is moving to it too (docs/linux-port.md), and has a window per tab until then.
#if defined(__linux__)
#define SINK_SHARED_TAB_WINDOWS 1
#endif
