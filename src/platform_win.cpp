// The Windows implementation of macos_menu.h: the interface main.cpp and
// settings_ui.cpp use for the app's menus, window chrome and bundle.
//
// The request flags work the same as on macOS (main.cpp sets them from key
// bindings and sink's own menu); links open through the shell; full screen
// and zoom go through SDL; resources come from the `resources` folder beside
// sink.exe. Tabs, the title bar and the backdrops are win_frame's; printing
// is here. What's still a no-op is marked below and listed in
// docs/windows-port.md.

#include "macos_menu.h"
#include "print_win.hpp"
#include "win_frame.hpp"
#include "win_util.hpp"

#include <objbase.h>  // before commdlg.h: PrintDlgEx is declared only with COM
#include <commdlg.h>
#include <shellapi.h>


#include <atomic>
#include <cctype>
#include <cstring>
#include <string>

namespace {

std::atomic<bool> g_settings{false}, g_cut{false}, g_copy{false}, g_paste{false}, g_select_all{false},
    g_new_window{false}, g_new_tab{false}, g_close_window{false}, g_print{false}, g_find{false},
    g_crt{false}, g_split_right{false}, g_split_down{false}, g_close_pane{false}, g_zoom_pane{false},
    g_clear_screen{false}, g_toggle_broadcast{false};
std::atomic<int> g_pane_focus{0}, g_pane_cycle{0}, g_font_size{0};

// The getters consume the pending request, as on macOS.
bool take(std::atomic<bool>& flag) { return flag.exchange(false); }
int take(std::atomic<int>& value) { return value.exchange(0); }

} // namespace

extern "C" {

// ---- menus: none yet (see the top of this file) ------------------------------
void setup_macos_menu() {}
void stop_menu_render_timer() {}
void set_menu_shortcut(const char*, const char*, bool, bool, bool, bool) {}
void set_broadcast_menu_checked(bool) {}

// ---- tabs: sink's own tab groups (win_frame.cpp) -------------------------------
void add_window_as_tab(SDL_Window* parent, SDL_Window* child) { win_frame::add_tab(parent, child); }

// 1-based; 9 or more is the last tab, as on macOS.
void select_native_tab(SDL_Window* sdl_win, int index) {
    const int count = static_cast<int>(win_frame::tabs_of(sdl_win).size());
    win_frame::select_tab(sdl_win, index >= 9 ? count - 1 : index - 1);
}

void select_adjacent_native_tab(SDL_Window* sdl_win, int delta) {
    int selected = 0;
    const int count = static_cast<int>(win_frame::tabs_of(sdl_win, &selected).size());
    if (count < 2) return;
    win_frame::select_tab(sdl_win, ((selected + delta) % count + count) % count);
}

// The tab strip is part of sink's title bar, which main.cpp already makes
// room for; Windows itself draws nothing above the content.
float get_native_content_top_inset(SDL_Window*) { return 0.0f; }

// ---- window ------------------------------------------------------------------
bool is_native_fullscreen(SDL_Window* sdl_win) {
    return sdl_win && (SDL_GetWindowFlags(sdl_win) & SDL_WINDOW_FULLSCREEN);
}

// Maximize, or restore: what a double-click on a Windows title bar does.
void zoom_macos_window(SDL_Window* sdl_win) {
    if (!sdl_win) return;
    if (SDL_GetWindowFlags(sdl_win) & SDL_WINDOW_MAXIMIZED) SDL_RestoreWindow(sdl_win);
    else SDL_MaximizeWindow(sdl_win);
}

// The frosted title bar (Mica on Windows 11) to come.
void enable_macos_window_vibrancy(SDL_Window*, bool) {}

// The windows are always see-through on Windows (win_frame's
// bind_swapchain); the clear background just draws less than opaque. The
// frosted glass adds Windows' blur behind, which, unlike macOS's, has one
// strength: any roughness above none turns it on.
void set_macos_window_backdrop(SDL_Window* sdl_win, int backdrop, float roughness) {
    win_frame::set_blur(sdl_win, backdrop == 1 && roughness > 0.0f);
}

// macOS badges the Dock icon only with the broadcast warning; Windows shows
// its own warning icon over the taskbar buttons instead of the text.
void set_dock_badge(const char* label) { win_frame::set_badge(label && *label); }

// The terminal's text (or the selection) through the Windows print dialog;
// print_win.cpp lays it out as macOS does.
void trigger_print_dialog(const char* text_utf8) {
    if (!text_utf8) return;
    PRINTDLGEXW pd{};
    pd.lStructSize = sizeof(pd);
    pd.hwndOwner = GetForegroundWindow();  // the dialog needs one; sink's window is in front
    pd.Flags = PD_RETURNDC | PD_NOPAGENUMS | PD_NOSELECTION | PD_NOCURRENTPAGE | PD_USEDEVMODECOPIESANDCOLLATE;
    pd.nStartPage = START_PAGE_GENERAL;
    pd.nCopies = 1;
    if (SUCCEEDED(PrintDlgExW(&pd)) && pd.dwResultAction == PD_RESULT_PRINT && pd.hDC) {
        print_win::print_text(pd.hDC, text_utf8);
    }
    if (pd.hDC) DeleteDC(pd.hDC);
    if (pd.hDevMode) GlobalFree(pd.hDevMode);
    if (pd.hDevNames) GlobalFree(pd.hDevNames);
}

// Same rule as macOS: only http, https and mailto, never through a shell.
// ShellExecuteW hands the URL to its registered handler directly.
void open_url_if_safe(const char* uri) {
    if (!uri) return;
    std::string scheme;
    for (const char* p = uri; *p && *p != ':'; ++p) {
        scheme += static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
    }
    if (std::strchr(uri, ':') == nullptr) return;
    if (scheme != "http" && scheme != "https" && scheme != "mailto") return;
    const std::wstring wuri = win::widen(uri);
    ShellExecuteW(nullptr, L"open", wuri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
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

// The counterpart of the app bundle's Resources folder: `resources` beside
// sink.exe (CMake copies it there in a build; the installer will too). The
// name as given if it isn't there, as on macOS.
std::string get_bundle_resource_path(const std::string& filename) {
    const std::string path = win::executable_dir() + "/resources/" + filename;
    const DWORD attrs = GetFileAttributesW(win::widen(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES ? path : filename;
}
