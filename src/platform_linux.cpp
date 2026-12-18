// The Linux implementation of macos_menu.h: the interface main.cpp and
// settings_ui.cpp use for the app's menus, window chrome and bundle.
//
// The request flags work as on macOS and Windows (main.cpp sets them from key
// bindings); links open through SDL_OpenURL (xdg-open, exec'd directly, never
// through a shell); full screen and zoom go through SDL; resources are found
// beside the binary in a build, or in share/sink in an install or the
// AppImage. Frosted glass asks the desktop for a blur (blur_linux.cpp), and
// printing goes through the desktop's print dialog (print_linux.cpp). The
// menus are to come (sink's own, behind the title bar's ☰) and the Dock badge
// has no Linux counterpart; tabs and the title bar are main.cpp's and
// title_bar.cpp's.

#include "macos_menu.h"
#include "print_linux.hpp"
#include "win_frame.hpp"

#include <unistd.h>

#include <atomic>
#include <cctype>
#include <climits>
#include <cstring>
#include <string>
#include <sys/stat.h>

namespace {

std::atomic<bool> g_settings{false}, g_cut{false}, g_copy{false}, g_paste{false}, g_select_all{false},
    g_new_window{false}, g_new_tab{false}, g_close_window{false}, g_print{false}, g_find{false},
    g_crt{false}, g_split_right{false}, g_split_down{false}, g_close_pane{false}, g_zoom_pane{false},
    g_clear_screen{false}, g_toggle_broadcast{false};
std::atomic<int> g_pane_focus{0}, g_pane_cycle{0}, g_font_size{0};

// The getters consume the pending request, as on macOS.
bool take(std::atomic<bool>& flag) { return flag.exchange(false); }
int take(std::atomic<int>& value) { return value.exchange(0); }

// The directory the running binary is in, symlinks resolved (so a
// /usr/bin/sink symlink, or the AppImage's mount, still finds its files).
std::string executable_dir() {
    char buf[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return ".";
    buf[n] = '\0';
    std::string path(buf);
    const size_t slash = path.rfind('/');
    return slash == std::string::npos ? "." : path.substr(0, slash);
}

bool exists(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0;
}

} // namespace

extern "C" {

// ---- menus: sink's own, behind the title bar's ☰, to come --------------------
void setup_macos_menu() {}
void stop_menu_render_timer() {}
void set_menu_shortcut(const char*, const char*, bool, bool, bool, bool) {}
void set_broadcast_menu_checked(bool) {}

// ---- tabs: a window's tabs share it, and main.cpp keeps them (TabGroup) --------
void add_window_as_tab(SDL_Window*, SDL_Window*) {}
void select_native_tab(SDL_Window*, int) {}
void select_adjacent_native_tab(SDL_Window*, int) {}

// sink draws its own title bar (as on Windows), so the desktop draws nothing
// above the content.
float get_native_content_top_inset(SDL_Window*) { return 0.0f; }

// ---- window ------------------------------------------------------------------
bool is_native_fullscreen(SDL_Window* sdl_win) {
    return sdl_win && (SDL_GetWindowFlags(sdl_win) & SDL_WINDOW_FULLSCREEN);
}

// Maximize, or restore: what a double-click on a title bar does on Linux.
void zoom_macos_window(SDL_Window* sdl_win) {
    if (!sdl_win) return;
    if (SDL_GetWindowFlags(sdl_win) & SDL_WINDOW_MAXIMIZED) SDL_RestoreWindow(sdl_win);
    else SDL_MaximizeWindow(sdl_win);
}

// The title bar's vibrancy is macOS's. Clear glass needs nothing here (the
// window is transparent and the frame is cleared to the tint); frosted glass
// asks the desktop to blur behind the window, as Windows does, and with no
// roughness is clear glass.
void enable_macos_window_vibrancy(SDL_Window*, bool) {}
void set_macos_window_backdrop(SDL_Window* window, int backdrop, float roughness) {
    win_frame::set_blur(window, backdrop == 1 && roughness > 0.0f);
}

// Linux has no standard dock badge.
void set_dock_badge(const char*) {}

// The desktop's print dialog, on its own thread (print_linux.cpp).
void trigger_print_dialog(const char* text_utf8) {
    if (text_utf8 && *text_utf8) print_linux::print(text_utf8);
}

// Same rule as macOS and Windows: only http, https and mailto, never through a
// shell. SDL_OpenURL execs xdg-open with the URL as one argument.
void open_url_if_safe(const char* uri) {
    if (!uri || std::strchr(uri, ':') == nullptr) return;
    std::string scheme;
    for (const char* p = uri; *p && *p != ':'; ++p) {
        scheme += static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
    }
    if (scheme != "http" && scheme != "https" && scheme != "mailto") return;
    SDL_OpenURL(uri);
}

// ---- request flags ------------------------------------------------------------
void set_settings_requested(bool r) { g_settings = r; }
bool get_settings_requested() { return take(g_settings); }
void set_cut_requested(bool r) { g_cut = r; }
bool get_cut_requested() { return take(g_cut); }
void set_copy_requested(bool r) { g_copy = r; }
bool get_copy_requested() { return take(g_copy); }
void set_paste_requested(bool r) { g_paste = r; }
bool get_paste_requested() { return take(g_paste); }
void set_select_all_requested(bool r) { g_select_all = r; }
bool get_select_all_requested() { return take(g_select_all); }
void set_new_window_requested(bool r) { g_new_window = r; }
bool get_new_window_requested() { return take(g_new_window); }
void set_new_tab_requested(bool r) { g_new_tab = r; }
bool get_new_tab_requested() { return take(g_new_tab); }
void set_close_window_requested(bool r) { g_close_window = r; }
bool get_close_window_requested() { return take(g_close_window); }
void set_print_requested(bool r) { g_print = r; }
bool get_print_requested() { return take(g_print); }
void set_find_requested(bool r) { g_find = r; }
bool get_find_requested() { return take(g_find); }
void set_crt_mode_requested(bool r) { g_crt = r; }
bool get_crt_mode_requested() { return take(g_crt); }
void set_split_pane_right_requested(bool r) { g_split_right = r; }
bool get_split_pane_right_requested() { return take(g_split_right); }
void set_split_pane_down_requested(bool r) { g_split_down = r; }
bool get_split_pane_down_requested() { return take(g_split_down); }
void set_close_pane_requested(bool r) { g_close_pane = r; }
bool get_close_pane_requested() { return take(g_close_pane); }
void set_pane_focus_requested(int d) { g_pane_focus = d; }
int get_pane_focus_requested() { return take(g_pane_focus); }
void set_pane_cycle_requested(int s) { g_pane_cycle = s; }
int get_pane_cycle_requested() { return take(g_pane_cycle); }
void set_zoom_pane_requested(bool r) { g_zoom_pane = r; }
bool get_zoom_pane_requested() { return take(g_zoom_pane); }
void set_clear_screen_requested(bool r) { g_clear_screen = r; }
bool get_clear_screen_requested() { return take(g_clear_screen); }
void set_font_size_requested(int c) { g_font_size = c; }
int get_font_size_requested() { return take(g_font_size); }
void set_toggle_broadcast_requested(bool r) { g_toggle_broadcast = r; }
bool get_toggle_broadcast_requested() { return take(g_toggle_broadcast); }

} // extern "C"

// The counterpart of the app bundle's Resources folder: `resources` beside the
// binary in a build (CMake copies it there, as on Windows), or ../share/sink
// in an install and in the AppImage (usr/bin/sink, usr/share/sink). The name
// as given if neither has it, as on macOS.
std::string get_bundle_resource_path(const std::string& filename) {
    const std::string dir = executable_dir();
    for (const std::string& base : {dir + "/resources/", dir + "/../share/sink/"}) {
        if (exists(base + filename)) return base + filename;
    }
    return filename;
}
