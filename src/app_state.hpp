#pragma once

// Shared definitions of the app's core aggregates. Previously TerminalWindow
// and AppState were defined in main.cpp and *mirrored by hand* in
// sink_demo.cpp (a prefix copy that relied on layout compatibility); both
// files now include this single definition.

#include <SDL3/SDL.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <algorithm>
#include <string>
#include <thread>
#include <vector>

#include "ansi_parser.hpp"
#include "background_shader.hpp"
#include "shader_background.hpp"
#include "config_store.hpp"
#include "crt_shader.hpp"
#include "font_manager.hpp"
#include "hue_shift.hpp"
#include "pty_bridge.hpp"
#include "settings_ui.hpp"
#include "sync_output.hpp"
#include "terminal_grid.hpp"
#include "video_engine.hpp"
#include "key_bindings.hpp"
#include "keybindings.hpp"
#include "own_title_bar.hpp"
#if defined(SINK_OWN_TITLE_BAR)
#include "title_bar.hpp"
#endif

// One shell session: grid + PTY + parser and all the per-session input and
// pacing state that used to live directly on TerminalWindow. A window shows
// one or more panes arranged by a split tree.
struct Pane {
    // The grid and its parser are reached only through lock(), which holds
    // the pane's lock for as long as the returned guard lives:
    //
    //     pane.lock()->get_cols();             // one call
    //     auto g = pane.lock();                // several, consistently
    //     g->set_search_query(q); int n = g->get_search_match_count();
    //     g.parser().parse(g.grid(), data, n);
    //
    // Other threads touch a pane's grid -- sinkdemo's today, the pty reader's
    // once parsing moves off the drawing thread (docs/threading-plan.md) --
    // and the grid being private is what makes the compiler find every
    // access that would otherwise race. The lock is recursive, so a function
    // holding it can call one that takes it again.
    //
    // Don't let a reference or pointer into the grid (a string it returns,
    // a Cell*) outlive the guard: copy what's needed while it's held.
    class Locked {
    public:
        TerminalGrid* operator->() const { return &pane_->terminal_; }
        TerminalGrid& grid() const { return pane_->terminal_; }
        ANSIParser& parser() const { return pane_->parser_; }
        void parse(const char* data, size_t size) const { pane_->parser_.parse(pane_->terminal_, data, size); }
    private:
        friend struct Pane;
        explicit Locked(Pane& p) : pane_(&p), lock_(p.grid_mutex_) {}
        Pane* pane_;
        std::unique_lock<std::recursive_mutex> lock_;
    };
    Locked lock() { return Locked(*this); }

    // Stops the pty reader before anything it uses is destroyed. Members are
    // destroyed in reverse order of declaration, so without this the pending
    // output, the synchronized-output hold and the typewriter buffer below
    // would go before the reader thread was joined -- harmless while the
    // reader only fills PTYBridge's own buffer, a use-after-free once it
    // parses (docs/threading-plan.md, phase 3). A destructor's body runs
    // before any member is destroyed, so every way a pane is freed is
    // covered, not just the ones that remember to call shutdown().
    //
    // Never free a pane while holding its lock: once the reader parses under
    // it, the reader would wait for the lock while this waits for the reader.
    ~Pane() { pty.shutdown(); }
    Pane() = default;
    Pane(const Pane&) = delete;
    Pane& operator=(const Pane&) = delete;

private:
    TerminalGrid terminal_;
    ANSIParser parser_;
    std::recursive_mutex grid_mutex_;

public:
    PTYBridge pty;

    // Reused every frame to receive PTYBridge::read_pending()'s bytes. Held
    // across frames rather than declared at the call site so its storage and
    // the reader thread's trade places instead of being reallocated.
    std::vector<char> pty_output;

    // Bytes read from the pty and not yet parsed. Parsing is capped per frame
    // (kMaxParseBytesPerFrame), so a program dumping output faster than the
    // parser absorbs it leaves a backlog here rather than stretching the
    // frame until it is gone.
    std::vector<char> pty_pending;

    // How long a synchronized update (DECSET 2026) has held this pane's
    // output; see sync_output.hpp.
    sync_output::Hold sync_hold;

    // With the threaded parser (docs/threading-plan.md), what the reader
    // thread needs to know about its window: whether the typewriter is on,
    // set by the frame each frame, and whether sinkdemo owns the pane (its
    // output is dropped then), set the moment a demo starts and ends.
    // Atomics, because the window's own fields are the main thread's.
    std::atomic<bool> typing_animation{true};
    std::atomic<bool> demo_owned{false};
    // Whether this pane's pty reader thread parses its output (the threaded
    // parser) or the frame does. Fixed when the pane's shell starts, so
    // changing terminal.threaded_parser affects new panes only, and the
    // frame asks each pane rather than the setting. Main thread only.
    bool reader_parses = false;

    // Replies the reader thread couldn't write without waiting -- the shell's
    // input was full, or a paste held the write lock. Sent ahead of anything
    // newer on its next turn. Guarded by the pane's lock.
    std::string reply_backlog;

    // Typewriter-animation pacing
    std::vector<char> animation_buffer;
    Uint64 last_output_chunk_time = 0;
    int rapid_chunk_streak = 0;

    // Inertial scrollback state
    float scroll_accumulator = 0.0f;
    float scroll_velocity = 0.0f;
    Uint64 last_wheel_time = 0;

    // Native selection anchor
    int mouse_down_col = -1;
    int mouse_down_row = -1;
    // Lines owed to scrolling while a drag-selection is held past the pane's
    // top or bottom edge (see the frame loop).
    float drag_scroll_accumulator = 0.0f;

    // A PTY size held back while the window is still being resized; see
    // layout_pane_node(). Applied once it has stopped changing.
    bool pty_resize_pending = false;
    int pending_pty_cols = 0, pending_pty_rows = 0;
    int pending_pty_px_w = 0, pending_pty_px_h = 0;
    Uint64 pending_pty_since = 0;
    // When the held-back size was last sent; the cursor stays hidden briefly
    // after, until the shell's redraw has put it back on the text.
    Uint64 pty_resize_sent_at = 0;

    // Last cell sent as a mouse motion report; motion inside one cell is
    // pixel-level noise the app never wants repeated
    int last_mouse_report_col = -1;
    int last_mouse_report_row = -1;

    // Fractional wheel ticks carried between events while translating
    // alt-screen scrolling into arrow keys (trackpads emit tiny deltas)
    float alt_scroll_accum = 0.0f;

    // Content area in window points (excludes title bar), assigned by
    // layout_panes() whenever the window geometry or the split tree changes
    SDL_FRect rect = {0.0f, 0.0f, 0.0f, 0.0f};
};

// Binary split tree. A node is either a leaf (pane != nullptr) or an
// internal split with two children. `vertical` means the children sit side
// by side (the divider line runs vertically).
struct PaneNode {
    std::unique_ptr<Pane> pane;
    bool vertical = false;
    float ratio = 0.5f;
    std::unique_ptr<PaneNode> a;
    std::unique_ptr<PaneNode> b;

    // Layout rect this node occupied last layout pass (window points);
    // divider dragging derives the new split ratio from it
    SDL_FRect rect = {0.0f, 0.0f, 0.0f, 0.0f};

    bool is_leaf() const { return pane != nullptr; }
};

struct TerminalWindow;

// A window and its tabs. Every TerminalWindow (a tab) is in one. Where tabs
// share their window (SINK_SHARED_TAB_WINDOWS), the group's tabs all draw
// through the same SDL window and renderer, and only the selected one is
// drawn or gets the window's events. Elsewhere a group is one window with one
// tab: macOS groups its windows as native tabs, and Windows (for now) groups
// a window per tab in win_frame.
struct TabGroup {
    SDL_Window* window = nullptr;
    std::vector<TerminalWindow*> tabs;  // in the strip's order
    int selected = 0;
    std::string title;  // last given to the window

    TerminalWindow* shown() const {
        if (tabs.empty()) return nullptr;
        return tabs[static_cast<size_t>(std::clamp(selected, 0, static_cast<int>(tabs.size()) - 1))];
    }
};

struct TerminalWindow {
    // The window it draws into, and the renderer. Shared by every tab of the
    // window where tabs share one (see TabGroup); then the renderer goes
    // with the last of them.
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    std::shared_ptr<TabGroup> group;
    FontManager font_manager;
    VideoEngine video_engine;

    // Split tree; `focused` always points at a live leaf pane of `root`.
    // `demo_pane` pins which pane a running sinkdemo streams into, so focus
    // changes mid-demo can't redirect it.
    std::unique_ptr<PaneNode> root;
    Pane* focused = nullptr;
    Pane* demo_pane = nullptr;

    // Internal node whose divider is being dragged (null when not dragging)
    PaneNode* dragging_divider = nullptr;

    // The pane zoomed to fill the window (⇧⌘↩), or null. The others keep
    // running, and keep their size, but aren't laid out, drawn or clickable
    // until it's put back. Anything that changes which pane is focused or
    // how the tree is split puts it back first.
    Pane* zoomed = nullptr;

    // The title the focused pane's program asked for (OSC 0/2), and the one
    // last given to the window -- which differs while broadcasting, when a
    // warning goes in front of it. See sync_window_title().
    std::string shell_title = "sink";
    std::string shown_title;

    // Font size in points. Per window, like Terminal's View > Bigger and
    // Smaller; every window starts at its preset's font_size, which Default
    // Size returns to.
    float font_size = 15.0f;
    float base_font_size = 15.0f;

    std::atomic<bool> demo_running{false};
    std::atomic<bool> demo_skip_requested{false};
    std::atomic<bool> demo_abort{false};
    std::thread demo_thread;

    bool has_video = false;
    // After a GPU reset, while no new renderer could be made yet: the video
    // to reopen once one is (main.cpp's recover_from_gpu_reset).
    bool restore_video = false;
    std::string restore_video_path;
    // The preset this window shows, and its background and font. Usually
    // the active preset, but a window opened with File > New Window with
    // Preset has its own -- kept when its font is reloaded for a new
    // display, and the one it follows when sink.toml changes.
    std::string preset_name;
    std::string video_path;
    std::string font_path;
    // Its preset's theme, given to every pane, including ones split off later.
    ColorScheme color_scheme;

    // What's behind the text (`background` in sink.toml); see apply_background.
    enum class Backdrop { Video, Color, Gradient, Gel, Clear, Frosted, Shader, Image };
    Backdrop backdrop = Backdrop::Video;
    std::string background;              // the setting, as written
    BackgroundShader background_shader;  // gradient and gel
    ShaderBackground user_shader;        // the user's own (background = "shader")
    // background = "image": the picture, uploaded for this window's renderer.
    SDL_Texture* image_texture = nullptr;
    std::string image_path;              // what image_texture holds
    std::string image_error;             // why it isn't there, when it isn't
    float user_shader_time = 0.0f;
    int user_shader_frame = 0;
    BackgroundShader::Params backdrop_params;
    SDL_FColor backdrop_color{0, 0, 0, 1};  // solid, and the tint over glass
    float glass_tint = 0.3f;
    float glass_roughness = 0.5f;  // frosted glass: how blurred, 0..1
    float gel_speed = 1.0f;
    float exposure = 0.7f;
    float hue_shift_degrees = 0.0f;
    std::string background_fit = "stretch";  // video and image: "stretch", "fill" or "fit"
    HueShiftEffect hue_shift;
    CrtShaderEffect crt_shader;

    // Text against the background (improve_contrast, minimum_contrast). The
    // background's luminance is measured now and then while there's a
    // minimum, and eased toward, so text doesn't flicker with a video: see
    // main.cpp's follow_background_luminance.
    bool improve_contrast = false;
    float minimum_contrast = 1.0f;
    float background_luminance = -1.0f;   // -1 until it's been measured
    float measured_luminance = 0.0f;
    float measured_exposure = 0.0f;       // what it was measured at
    Uint64 measured_at = 0;
    SDL_Texture* measure_texture = nullptr;
    bool animated_typing = true;

    // Dissolve state
    enum FadeState { FADE_HOLD_BLACK, FADE_OUT, FADE_DONE };
    FadeState fade_state = FADE_HOLD_BLACK;
    float fade_opacity = 1.0f;
    // When the current FADE_HOLD_BLACK started (0 = not yet stamped). The
    // hold waits on the video's first decoded frame, and that frame can
    // legitimately never arrive (decode failure, a file that stopped being
    // readable) -- without a deadline the full-window black overlay in
    // stage E just stays up forever over an otherwise live terminal.
    Uint64 fade_hold_start_time = 0;

    // Feature states
    bool search_drawer_open = false;
    std::string search_input_text;
    bool crt_mode_enabled = false;
    bool vibrancy_enabled = true;
    bool hdr_console_enabled = false;

    float cell_w = 0.0f;
    float cell_h = 0.0f;

    // Pixels per point of the display this window is on -- 2 on a Retina
    // screen, 1 on most external ones. Layout works in points and rendering
    // in pixels, so every point is multiplied by this on the way to the
    // screen, and the font is rasterized at base size times this. Per window,
    // because two windows can be on displays with different densities, and
    // kept current (refresh_display_scale) because a window can move between
    // them -- including by going full screen on another display.
    float display_scale = 1.0f;

    // A resize in progress: a window edge being dragged, a zoom animation,
    // or a pane divider being dragged. The grids follow it live, throttled
    // by what reflowing costs -- see the layout step in SDL_AppIterate.
    //
    // This used to wait for the resize to stop before reflowing at all,
    // because reflowing per frame corrupted the shell's prompt redraw. That
    // corruption is fixed at its source now (TerminalGrid::resize keeps the
    // cursor where the shell will look, and a shell editing a line is told
    // the size only once it settles), so the wait went, and with it text that
    // stayed unwrapped until the mouse was released.
    bool has_pending_resize = false;
    int pending_w = 0;
    int pending_h = 0;
    Uint64 last_resize_event_time = 0;
    Uint64 last_live_layout_tick = 0;
    Uint64 live_layout_gap_ms = 0;  // twice what the last layout took, capped

    // Detects a native tab bar appearing/disappearing (see
    // get_top_offset_pts): unlike an actual window resize, that doesn't
    // fire SDL_EVENT_WINDOW_RESIZED, so it's polled once a frame instead.
    float last_top_offset_pts = -1.0f;

#if defined(SINK_OWN_TITLE_BAR)
    // sink's own title bar (title_bar.hpp): its font, kept for the renderer
    // and size it was loaded for, and where everything in it was last laid
    // out, for clicks.
    FontManager title_font;
    SDL_Renderer* title_font_renderer = nullptr;
    float title_font_px = 0.0f;
    title_bar::Layout title_layout;
    title_bar::Menu menu;  // the menu button's, while it's open
#endif

    // Focused-pane accessor. The vast majority of call sites (keyboard
    // input, clipboard, prompt editing) act on the focused pane; mouse and
    // per-pane frame work resolve their pane explicitly instead.
    Pane& fpane() { return *focused; }

    // The pane a running demo streams into (falls back to focused so the
    // accessor is always safe to call).
    Pane& demo_target() { return demo_pane ? *demo_pane : *focused; }
};

inline void collect_panes(PaneNode* node, std::vector<Pane*>& out) {
    if (!node) return;
    if (node->is_leaf()) {
        out.push_back(node->pane.get());
        return;
    }
    collect_panes(node->a.get(), out);
    collect_panes(node->b.get(), out);
}

inline std::vector<Pane*> all_panes(TerminalWindow* tw) {
    std::vector<Pane*> panes;
    collect_panes(tw->root.get(), panes);
    return panes;
}

// AppState holds the application global coordinates and window pointers
struct AppState {
    std::vector<TerminalWindow*> windows;
    TerminalWindow* active_window = nullptr;
    SettingsUI settings_ui;

    // sink.toml. Read at startup, edited by the Settings window, and saved
    // a moment after the last change (see ConfigStore).
    ConfigStore config;
    // The active preset's theme, for new windows.
    ColorScheme color_scheme;
    std::string theme_name = "sink";
    std::string background = "pool";    // the active preset's, as written
    std::vector<keybindings::Binding> bindings;  // [keybindings] over the defaults
    bool menus_ready = false;

    std::string video_path;
    std::string font_path;
    std::string active_preset_name = "pool";
    float padding = 2.0f;
    float base_font_size = 15.0f;
    float line_height = 1.0f;  // the active preset's; see FontManager::set_line_height
    Uint64 last_tick = 0;
    bool input_broadcasting = false;
    // Set when a keypad press was already answered with an SS3 sequence, so
    // the text-input event SDL sends for the same key is dropped rather than
    // reaching the shell twice. Armed and cleared within one key press.
    bool suppress_next_text_input = false;
    // sink.toml's option_as_meta (see key_bindings.hpp).
    key_bindings::OptionAsMeta option_as_meta = key_bindings::OptionAsMeta::None;
    float exposure = 0.7f;
    float hue_shift = 0.0f;
    std::string background_color;              // colors.background: "" for the theme's
    std::string text_color;                    // colors.foreground: "" for the theme's
    config::StringList gradient_colors;        // gradient.colors: empty for the theme's
    double gradient_angle = 45;
    float glass_roughness = 0.5f;
    std::string background_fit = "stretch";
    bool animated_typing = true;
    bool vibrancy_enabled = true;
    bool crt_mode_enabled = false;
    bool ligatures_enabled = true;
    bool improve_contrast = false;
    float minimum_contrast = 1.0f;
    std::string video_file;   // background = "video": the video, as a full path
    std::string image_file;   // background = "image": the picture, as a full path
    std::string shader_file;  // background = "shader": the .frag, as a full path
    bool hdr_console_enabled = false;
    int scrollback_lines = 10000;
};
