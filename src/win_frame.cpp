// sink's title bar and tab groups on Windows; see win_frame.hpp.
//
// The technique is the one Windows Terminal uses. WM_NCCALCSIZE hands the
// title bar's height back to the client area, keeping the side and bottom
// resize frames, so sink draws where the caption was. WM_NCHITTEST then tells
// Windows what each part of that strip is: HTCAPTION where it's empty (drag,
// double-click, Aero Snap, the system menu), HTMINBUTTON/HTMAXBUTTON/HTCLOSE
// over sink's buttons (which is also what brings up Windows 11's snap layouts
// over maximize), HTTOP along the top edge, and HTCLIENT over tabs and the
// other things sink handles itself.
//
// Clicks on the caption buttons are handled here rather than passed on:
// Windows' default handling would paint the classic buttons over sink's.

#include "win_frame.hpp"

#include <windows.h>
#include <commctrl.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <windowsx.h>

#include <algorithm>
#include <memory>
#include <unordered_map>

namespace win_frame {
namespace {

constexpr UINT_PTR kSubclassId = 0x5157;  // any value unique to this subclass

struct Frame {
    SDL_Window* sdl = nullptr;
    // sink draws the title bar (install). False for a window that keeps
    // Windows' own (use_standard_frame), which only follows the zoom here.
    bool custom = true;
    float strip_height = 0.0f;  // points
    // Pixels per point: the display's scale, which sink draws the strip at
    // (main.cpp's window_pixel_density) and so what the hit test has to use.
    float scale = 1.0f;
    SDL_FRect minimize{}, maximize{}, close{};
    std::vector<SDL_FRect> interactive;
    Caption hovered = kNone;
    Caption pressed = kNone;
    bool tracking_leave = false;
    // The see-through window's picture (bind_swapchain): SDL's swapchain in
    // a DirectComposition visual over the window.
    IDCompositionDevice* dcomp = nullptr;
    IDCompositionTarget* target = nullptr;
    IDCompositionVisual* visual = nullptr;
    void* bound_swapchain = nullptr;
    bool blur = false;

    void release_composition() {
        if (visual) visual->Release();
        if (target) target->Release();
        if (dcomp) dcomp->Release();
        visual = nullptr;
        target = nullptr;
        dcomp = nullptr;
        bound_swapchain = nullptr;
    }
};

struct Group {
    std::vector<SDL_Window*> tabs;
    int selected = 0;
    // The whole window is closing: tabs go without bringing each other up.
    bool closing = false;
};

std::unordered_map<HWND, Frame> g_frames;
std::unordered_map<SDL_Window*, std::shared_ptr<Group>> g_groups;

// Windows waiting for their first frame before they're shown (see
// presented()): each with the window it takes the place of, if it's a tab.
// Shown straight away, a window is white until its swap chain has a frame.
struct PendingShow {
    SDL_Window* window;
    HWND replaces;  // null for a window of its own
};
std::vector<PendingShow> g_pending;

HWND hwnd_of(SDL_Window* window) {
    if (!window) return nullptr;
    return static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                                    SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
}

Frame* frame_of(SDL_Window* window) {
    auto it = g_frames.find(hwnd_of(window));
    return it == g_frames.end() ? nullptr : &it->second;
}

// The resize border's thickness, which is also how far a maximized window
// hangs off the screen on each side.
int frame_thickness(HWND hwnd) {
    const UINT dpi = GetDpiForWindow(hwnd);
    return GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
}

bool contains(const SDL_FRect& r, float x, float y) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

// What's at a point in the window, in client pixels.
LRESULT hit_test(HWND hwnd, const Frame& f, POINT client_px) {
    if (f.strip_height <= 0.0f) return HTCLIENT;
    const float scale = f.scale > 0.0f ? f.scale : 1.0f;
    const float x = client_px.x / scale, y = client_px.y / scale;
    if (!IsZoomed(hwnd) && client_px.y < frame_thickness(hwnd)) {
        RECT rc;
        GetClientRect(hwnd, &rc);
        const int corner = frame_thickness(hwnd) * 2;
        if (client_px.x < corner) return HTTOPLEFT;
        if (client_px.x >= rc.right - corner) return HTTOPRIGHT;
        return HTTOP;
    }
    if (y >= f.strip_height) return HTCLIENT;
    if (contains(f.close, x, y)) return HTCLOSE;
    if (contains(f.maximize, x, y)) return HTMAXBUTTON;
    if (contains(f.minimize, x, y)) return HTMINBUTTON;
    for (const SDL_FRect& r : f.interactive) {
        if (contains(r, x, y)) return HTCLIENT;
    }
    return HTCAPTION;
}

Caption caption_for(WPARAM hit) {
    switch (hit) {
        case HTMINBUTTON: return kMinimize;
        case HTMAXBUTTON: return kMaximize;
        case HTCLOSE: return kClose;
        default: return kNone;
    }
}

// Shows `target` where `from` is, in the same state, then hides `from`: a
// tab switch. Win32 rather than SDL calls, since this also runs from inside
// the window procedure while a window is being destroyed.
// ---- the taskbar badge ----
// Windows' own warning icon over the taskbar button while input is
// broadcast (macOS badges the Dock icon the same way).
bool g_badge = false;

UINT taskbar_button_created() {
    static const UINT msg = RegisterWindowMessageW(L"TaskbarButtonCreated");
    return msg;
}

void apply_badge(HWND hwnd) {
    static ITaskbarList3* taskbar = [] {
        ITaskbarList3* t = nullptr;
        if (FAILED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&t)))) return t;
        if (FAILED(t->HrInit())) { t->Release(); t = nullptr; }
        return t;
    }();
    static HICON warning = [] {
        SHSTOCKICONINFO info{};
        info.cbSize = sizeof(info);
        return SUCCEEDED(SHGetStockIconInfo(SIID_WARNING, SHGSI_ICON | SHGSI_SMALLICON, &info)) ? info.hIcon : nullptr;
    }();
    if (!taskbar || !hwnd) return;
    taskbar->SetOverlayIcon(hwnd, g_badge ? warning : nullptr, g_badge ? L"Broadcasting input" : nullptr);
}

void swap_in(HWND target, HWND from) {
    if (!target) return;
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (from && GetWindowPlacement(from, &wp)) {
        wp.flags = 0;
        wp.showCmd = IsZoomed(from) ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
        SetWindowPlacement(target, &wp);
    } else {
        ShowWindow(target, SW_SHOWNORMAL);
    }
    SetForegroundWindow(target);
    if (from && from != target) ShowWindow(from, SW_HIDE);
}

// A tab's window is going away: take it out of its group and, if it was the
// one showing, show its neighbour in its place.
void leave_group(SDL_Window* window, HWND hwnd) {
    auto it = g_groups.find(window);
    if (it == g_groups.end()) return;
    std::shared_ptr<Group> group = it->second;
    g_groups.erase(it);
    auto& tabs = group->tabs;
    const auto pos = std::find(tabs.begin(), tabs.end(), window);
    if (pos == tabs.end()) return;
    const int index = static_cast<int>(pos - tabs.begin());
    const bool was_showing = index == group->selected;
    tabs.erase(pos);
    if (tabs.empty()) return;
    if (group->selected > index || group->selected >= static_cast<int>(tabs.size())) {
        group->selected = std::max(0, group->selected - 1);
    }
    if (was_showing && !group->closing) {
        // The tab to its right, as browsers do; the last one if it was last.
        group->selected = std::min(index, static_cast<int>(tabs.size()) - 1);
        swap_in(hwnd_of(tabs[group->selected]), hwnd);
    }
}

LRESULT CALLBACK frame_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR) {
    auto it = g_frames.find(hwnd);
    if (it == g_frames.end()) return DefSubclassProc(hwnd, msg, wparam, lparam);
    Frame& f = it->second;

    // A window with Windows' own title bar only needs the zoom handling.
    if (!f.custom && msg != WM_GETDPISCALEDSIZE && msg != WM_DPICHANGED && msg != WM_NCDESTROY) {
        return DefSubclassProc(hwnd, msg, wparam, lparam);
    }

    // Every time a tab is shown it gets a new taskbar button, without the
    // badge the last one had.
    if (msg == taskbar_button_created()) {
        apply_badge(hwnd);
        return DefSubclassProc(hwnd, msg, wparam, lparam);
    }

    switch (msg) {
    case WM_NCCALCSIZE:
        if (wparam == TRUE) {
            // Let Windows work out the frame, then give the caption back to
            // the client area. A maximized window hangs its frame off the
            // edges of the screen, so the top needs that much taken off again.
            auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam);
            const LONG top = params->rgrc[0].top;
            const LRESULT r = DefSubclassProc(hwnd, msg, wparam, lparam);
            if (r != 0) return r;
            params->rgrc[0].top = top;
            if (IsZoomed(hwnd)) params->rgrc[0].top += frame_thickness(hwnd);
            return 0;
        }
        break;

    case WM_NCHITTEST: {
        // Inside the client area -- which now includes the old caption --
        // sink decides. Windows' own answer there can't be used: it still
        // places its (now invisible) caption buttons top right and answers
        // HTNOWHERE over them. Outside it, the side and bottom resize edges
        // are still Windows' frame.
        POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
        ScreenToClient(hwnd, &pt);
        RECT rc;
        GetClientRect(hwnd, &rc);
        if (pt.x >= rc.left && pt.x < rc.right && pt.y >= rc.top && pt.y < rc.bottom) {
            return hit_test(hwnd, f, pt);
        }
        return DefSubclassProc(hwnd, msg, wparam, lparam);
    }

    case WM_NCMOUSEMOVE: {
        f.hovered = caption_for(wparam);
        if (!f.tracking_leave) {
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE | TME_NONCLIENT, hwnd, 0 };
            f.tracking_leave = TrackMouseEvent(&tme);
        }
        break;
    }
    case WM_NCMOUSELEAVE:
        f.hovered = kNone;
        f.pressed = kNone;
        f.tracking_leave = false;
        break;
    case WM_MOUSEMOVE:
        f.hovered = kNone;
        break;

    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
        if (caption_for(wparam) != kNone) {
            f.pressed = caption_for(wparam);
            return 0;
        }
        break;
    case WM_NCLBUTTONUP:
        if (caption_for(wparam) != kNone) {
            const Caption released = caption_for(wparam);
            const bool act = released == f.pressed;
            f.pressed = kNone;
            if (act) {
                const WPARAM cmd = released == kMinimize ? SC_MINIMIZE
                                 : released == kClose    ? SC_CLOSE
                                 : IsZoomed(hwnd)        ? SC_RESTORE : SC_MAXIMIZE;
                PostMessageW(hwnd, WM_SYSCOMMAND, cmd, 0);
            }
            return 0;
        }
        break;

    // Windows' zoom changed, or the window moved to a display with another
    // scale. SDL's own handling keeps the window the same size in pixels, so
    // a 1000-point window would shrink on screen as the zoom went up. Windows'
    // default keeps it the same size in points -- what scaling is supposed to
    // do -- so both messages bypass SDL. Resizing the window is what tells SDL
    // the scale changed (SDL_CheckWindowPixelSizeChanged), and sink follows
    // that in refresh_display_scale.
    case WM_GETDPISCALEDSIZE:
        return FALSE;  // scale the window linearly with the DPI
    case WM_DPICHANGED: {
        const RECT* r = reinterpret_cast<const RECT*>(lparam);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }

    case WM_SYSCOMMAND:
        // The window's close (its button, Alt+F4, the system menu) closes
        // the whole window, every tab in it, as it does in every tabbed
        // Windows app; a tab's own x closes just that tab. Each tab goes
        // through SDL's close event like any other window.
        if ((wparam & 0xFFF0) == SC_CLOSE) {
            auto g = g_groups.find(f.sdl);
            if (g != g_groups.end()) {
                g->second->closing = true;
                const std::vector<SDL_Window*> tabs = g->second->tabs;  // a copy: closing edits the group
                for (SDL_Window* tab : tabs) {
                    if (HWND other = hwnd_of(tab); other && other != hwnd) PostMessageW(other, WM_CLOSE, 0, 0);
                }
            }
        }
        break;

    case WM_DESTROY:
        leave_group(f.sdl, hwnd);
        // A window gone before its first frame is never shown; one waiting
        // to take this window's place is shown where it is instead.
        g_pending.erase(std::remove_if(g_pending.begin(), g_pending.end(),
                                       [&](const PendingShow& p) { return p.window == f.sdl; }),
                        g_pending.end());
        for (PendingShow& p : g_pending) {
            if (p.replaces == hwnd) p.replaces = nullptr;
        }
        break;

    case WM_NCDESTROY: {
        RemoveWindowSubclass(hwnd, frame_proc, kSubclassId);
        it->second.release_composition();
        g_frames.erase(it);
        return DefSubclassProc(hwnd, msg, wparam, lparam);
    }
    }
    return DefSubclassProc(hwnd, msg, wparam, lparam);
}

std::shared_ptr<Group> group_of(SDL_Window* window) {
    auto it = g_groups.find(window);
    if (it != g_groups.end()) return it->second;
    auto group = std::make_shared<Group>();
    group->tabs.push_back(window);
    g_groups[window] = group;
    return group;
}

} // namespace

void install(SDL_Window* window) {
    HWND hwnd = hwnd_of(window);
    if (!hwnd || g_frames.count(hwnd)) return;
    Frame& f = g_frames[hwnd];
    f.sdl = window;
    // Dark window chrome where Windows still draws any (the resize frame's
    // shadow, the system menu): sink is dark whatever the theme.
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    SetWindowSubclass(hwnd, frame_proc, kSubclassId, 0);
    // Have Windows recompute the frame now that WM_NCCALCSIZE answers differently.
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void use_standard_frame(SDL_Window* window) {
    HWND hwnd = hwnd_of(window);
    if (!hwnd || g_frames.count(hwnd)) return;
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    Frame& f = g_frames[hwnd];
    f.sdl = window;
    f.custom = false;
    SetWindowSubclass(hwnd, frame_proc, kSubclassId, 0);
}

void set_layout(SDL_Window* window, float strip_height,
                const SDL_FRect& minimize, const SDL_FRect& maximize, const SDL_FRect& close,
                const std::vector<SDL_FRect>& interactive) {
    Frame* f = frame_of(window);
    if (!f) return;
    f->strip_height = strip_height;
    const float density = SDL_GetWindowDisplayScale(window);
    f->scale = density > 0.0f ? density : 1.0f;
    f->minimize = minimize;
    f->maximize = maximize;
    f->close = close;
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
    HWND hwnd = hwnd_of(window);
    return hwnd && IsZoomed(hwnd);
}

// Windows handles the caption buttons itself (WM_NCHITTEST says where they are).
bool caption_event(SDL_Window*, const SDL_Event&) { return false; }

void add_tab(SDL_Window* parent, SDL_Window* child) {
    if (!parent || !child) return;
    std::shared_ptr<Group> group = group_of(parent);
    group->tabs.push_back(child);
    g_groups[child] = group;
    HWND from = hwnd_of(group->tabs[group->selected]);
    group->selected = static_cast<int>(group->tabs.size()) - 1;
    // Its size now, while it's hidden, so the frame it draws before it's
    // shown is already laid out for where it's going.
    RECT rc;
    if (from && GetWindowRect(from, &rc)) {
        SetWindowPos(hwnd_of(child), nullptr, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    g_pending.push_back({ child, from });  // swapped in once it has drawn (presented())
}

std::vector<SDL_Window*> tabs_of(SDL_Window* window, int* selected) {
    auto it = g_groups.find(window);
    if (it == g_groups.end()) {
        if (selected) *selected = 0;
        return { window };
    }
    if (selected) *selected = it->second->selected;
    return it->second->tabs;
}

void select_tab(SDL_Window* window, int index) {
    auto it = g_groups.find(window);
    if (it == g_groups.end()) return;
    Group& group = *it->second;
    if (index < 0 || index >= static_cast<int>(group.tabs.size()) || index == group.selected) return;
    HWND from = hwnd_of(group.tabs[group.selected]);
    group.selected = index;
    swap_in(hwnd_of(group.tabs[index]), from);
}

void move_tab(SDL_Window* window, int from, int to) {
    auto it = g_groups.find(window);
    if (it == g_groups.end()) return;
    Group& group = *it->second;
    const int n = static_cast<int>(group.tabs.size());
    if (from < 0 || from >= n || to < 0 || to >= n || from == to) return;
    SDL_Window* showing = group.tabs[group.selected];
    SDL_Window* moved = group.tabs[from];
    group.tabs.erase(group.tabs.begin() + from);
    group.tabs.insert(group.tabs.begin() + to, moved);
    group.selected = static_cast<int>(std::find(group.tabs.begin(), group.tabs.end(), showing) - group.tabs.begin());
}

void set_badge(bool warning) {
    g_badge = warning;
    for (const auto& [hwnd, frame] : g_frames) {
        if (frame.custom && IsWindowVisible(hwnd)) apply_badge(hwnd);
    }
}

void show_new_window(SDL_Window* window) {
    g_pending.push_back({ window, nullptr });  // shown once it has drawn (presented())
}

void bind_swapchain(SDL_Window* window) {
    Frame* f = frame_of(window);
    if (!f) return;
    // SDL publishes it in its D3D12 backend (vendor/patches/
    // sdl3-d3d12-transparent-window.patch), and makes a new one when the
    // renderer is made again (hdr console) or the swapchain's mode changes.
    void* swapchain = SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                             "SDL.window.d3d12.composition_swapchain", nullptr);
    if (swapchain == f->bound_swapchain) return;
    f->release_composition();
    if (!swapchain) return;
    HWND hwnd = hwnd_of(window);
    // Topmost: over the window's own (GDI) surface, which stays empty.
    if (FAILED(DCompositionCreateDevice(nullptr, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(&f->dcomp))) ||
        FAILED(f->dcomp->CreateTargetForHwnd(hwnd, TRUE, &f->target)) ||
        FAILED(f->dcomp->CreateVisual(&f->visual)) ||
        FAILED(f->visual->SetContent(static_cast<IUnknown*>(swapchain))) ||
        FAILED(f->target->SetRoot(f->visual)) ||
        FAILED(f->dcomp->Commit())) {
        f->release_composition();
        return;
    }
    f->bound_swapchain = swapchain;
}

void unbind_swapchain(SDL_Window* window) {
    Frame* f = frame_of(window);
    if (!f || !f->visual) return;
    // The visual holds the swapchain, which holds SDL's queue and so its
    // Direct3D device. Let go of it, and wait until composition has too, so
    // the device goes with the renderer rather than at some later commit,
    // after SDL has unloaded Direct3D: the next D3D12CreateDevice then
    // crashed in D3D12Core (hdr console's renderer swap).
    f->visual->SetContent(nullptr);
    if (SUCCEEDED(f->dcomp->Commit())) f->dcomp->WaitForCommitCompletion();
    f->release_composition();
}

void set_blur(SDL_Window* window, bool on) {
    Frame* f = frame_of(window);
    if (!f || f->blur == on) return;
    f->blur = on;
    // SetWindowCompositionAttribute's accent policy: the blur Windows
    // Terminal and the taskbar have used since Windows 10, behind whatever
    // the window leaves see-through. Undocumented, so looked up rather than
    // linked; without it the glass is just clear.
    struct AccentPolicy { int state; int flags; DWORD gradient; int animation; };
    struct CompositionData { int attribute; void* data; SIZE_T size; };
    using SetAttribute = BOOL(WINAPI*)(HWND, CompositionData*);
    static const auto set_attribute = reinterpret_cast<SetAttribute>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    if (!set_attribute) return;
    AccentPolicy accent = { on ? 3 /* ACCENT_ENABLE_BLURBEHIND */ : 0 /* ACCENT_DISABLED */, 0, 0, 0 };
    CompositionData data = { 19 /* WCA_ACCENT_POLICY */, &accent, sizeof(accent) };
    set_attribute(hwnd_of(window), &data);
}

void presented(SDL_Window* window) {
    bind_swapchain(window);
    if (g_pending.empty()) return;
    for (auto it = g_pending.begin(); it != g_pending.end(); ++it) {
        if (it->window != window) continue;
        const HWND replaces = it->replaces;
        g_pending.erase(it);
        if (replaces) {
            // The tab it was opened from may have closed in the meantime.
            swap_in(hwnd_of(window), IsWindow(replaces) ? replaces : nullptr);
        } else {
            SDL_ShowWindow(window);
            SDL_RaiseWindow(window);
        }
        return;
    }
}

} // namespace win_frame
