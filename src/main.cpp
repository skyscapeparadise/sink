#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <iostream>
#include <vector>
#include <string>
#include <cmath>
#include <algorithm>
#include <mutex>
#include <thread>
#include <functional>
#include <queue>
#include <fstream>
#include <sstream>
#include <optional>
#include <cstring>
#include <strings.h>
#include <sys/stat.h>
#include "terminal_grid.hpp"
#include "pty_bridge.hpp"
#include "prompt_editing.hpp"
#include "ansi_parser.hpp"
#include "video_engine.hpp"
#include "demo_clock.hpp"
#include "dropped_path.hpp"
#include "settings_ui.hpp"
#include "sink_demo.hpp"
#include "app_state.hpp"
#include "pane_output.hpp"
#include "config_store.hpp"
#include "system_fonts.hpp"
#include "themes.hpp"
#include "background_shader.hpp"
#include "keybindings.hpp"
#include "kitty_keyboard.hpp"
#include "hue_shift.hpp"
#include "contrast.hpp"
#include "gpu_shader.hpp"
#include "hlg_video.hpp"
#include "crt_shader.hpp"
#include "sinkview.hpp"
#include "appimage.hpp"
#include "picture.hpp"

#include "macos_menu.h"  // platform_win.cpp on Windows, platform_linux.cpp on Linux
#include "own_title_bar.hpp"
#include "sdl_pixels.hpp"
#if defined(_WIN32)
#include <windows.h>  // AttachConsole, for the command-line options
#include "win_update.hpp"
#include "crash_log_win.hpp"
#include <d3d12.h>  // the GPU device, to notice a driver reset
#include "private_files.hpp"
#endif
#if defined(SINK_OWN_TITLE_BAR)
#include "win_frame.hpp"
#include "title_bar.hpp"
static void render_title_bar(AppState* state, TerminalWindow* tw);
static bool tab_is_shown(const TerminalWindow* tw);
static void click_title_bar(AppState* state, TerminalWindow* tw, float x, float y);
static bool route_menu_event(AppState* state, TerminalWindow* tw, SDL_Event* event, SDL_WindowID win_id);
static std::vector<title_bar::MenuItem> menu_items(AppState* state);
static std::vector<title_bar::MenuItem> shell_menu_items();
static bool tab_strip_event(AppState* state, TerminalWindow* tw, SDL_Event* event);
#endif

static void paste_into_pane(Pane& pane, const std::string& text);

// Forward declaration of loop iteration handler
SDL_AppResult SDL_AppIterate(void* appstate);

// Global AppState reference for menu timer callbacks
static void* g_app_state = nullptr;

// Woken by any pty reader thread when output arrives; see wait_for_next_frame.
// Never destroyed: a reader thread can still be finishing as the app quits,
// and signalling a freed semaphore would be worse than leaking one at exit.
static SDL_Semaphore* g_pty_wake = nullptr;

// Whether new panes parse on their pty reader thread instead of in the frame
// (pane_output::parse_on_reader, docs/threading-plan.md). sink.toml's
// terminal.threaded_parser, on by default; SINK_THREADED_PARSER=0 or 1
// overrides it, for development. Each pane keeps the mode it started with
// (Pane::reader_parses).
static bool g_threaded_parse = true;

// Frame capture, for making video of a sink window (development only, not a
// setting). With SINK_CAPTURE_DIR set, sink runs as usual for three seconds,
// so the font, the prompt and the dissolve have settled, then starts the
// video background over and saves the first window's next frames, one per
// video frame, as frame_000.bmp and on into that directory, then quits.
// SINK_CAPTURE_FRAMES says how many (default 96, the pool video's length).
// Each frame shows the next frame of the video whatever the clock says (see
// VideoEngine::set_step_frames), so frame N of the capture is frame N of the
// video and a capture as long as the video loops with it.
//
// With SINK_CAPTURE_DEMO set too, it captures a run of sinkdemo instead:
// typed at the prompt, played through, and two seconds of the prompt it
// leaves. The demo keeps time by demo_clock, which moves one frame per frame
// captured, so it comes out at its real pace. Frames assume a
// 23.976 fps video background, as the pool's is.
struct FrameCapture {
    std::string dir;
    int frames = 96;
    int written = 0;
    Uint64 started = 0;
    bool stepping = false;
    bool demo = false;
};
static constexpr Sint64 kCaptureFrameNum = 1001;     // a frame lasts 1001/24000 s
static constexpr Sint64 kCaptureFrameDen = 24000;
static constexpr int kCaptureDemoTailFrames = 48;  // the prompt after, ~2s
static FrameCapture g_capture;
// The shell the next new tab runs, when one was picked for it (the menu's
// New Tab with Shell); empty for [shell]'s. Taken by create_terminal_window.
static PTYBridge::ShellChoice g_next_shell;

// The SDL_EVENT_USER code for closing one tab (data1: its TerminalWindow),
// where tabs share a window and closing the window would close them all.
static constexpr Sint32 kCloseTabEvent = 27;

static void signal_pty_wake() {
    if (g_pty_wake) SDL_SignalSemaphore(g_pty_wake);
}


// How long the black dissolve overlay will wait on the video background's
// first decoded frame before giving up and revealing the terminal anyway.
// See the FADE_HOLD_BLACK handling in SDL_AppIterate for why this deadline
// exists at all.
static constexpr Uint64 kFadeHoldTimeoutMs = 3000;

// How much brighter than normal (1.0) "hdr console" text renders. Values
// above 1.0 only actually look brighter than SDR white -- rather than just
// clamping to white -- because every renderer is created with the
// linear/extended colorspace (see the renderer-creation comment in
// create_terminal_window).
static const float kHdrConsoleTextBoost = 1.6f;

// Ceiling on the time one frame may spend parsing shell output, per pane, and
// the granularity the ceiling is checked at.
//
// A time budget rather than a byte budget because the parser's throughput is
// not a constant to predict against: it holds 180-196 MB/s on sink_bench's
// 120-column grid but roughly 120 MB/s at 200 columns, since a wider grid
// moves more per scrolled line. A byte cap chosen from the first figure
// overshoots by 3x at the second. This measures instead.
//
// 8ms is half a 60Hz frame: enough left over for rendering, presenting and
// event handling with room for variance, and measured to hold end-to-end
// throughput at 57 MB/s against 100 MB/s uncapped. The trade is linear across
// the range (5ms buys 32 MB/s, 14ms buys 89 MB/s) and this is the midpoint
// where a frame still has as much time outside the parser as inside it.
//
// The parse slice (sync_output::kSliceBytes) is large enough that the clock
// read is noise and small enough that overshoot past the budget is bounded to
// one slice -- measured at 0.65ms over, on an 8ms budget.
static constexpr Uint64 kParseBudgetNs = sync_output::kFrameParseBudgetNs;

// Parses as much of `data` as the budget allows and returns how much that was;
// the rest waits for the next frame. Splitting a burst across frames is safe
// because ANSIParser carries its state between calls -- a half-built CSI, a
// partial UTF-8 sequence and a pending charset designation all survive the
// boundary. Output inside a synchronized update is held until the update
// closes (see sync_output.hpp).

// A key event as the kitty keyboard encoder sees it.
static kitty_keyboard::Key kitty_key(const AppState* state, const SDL_KeyboardEvent& e, bool is_press) {
    kitty_keyboard::Key k;
    k.sym = e.key;
    k.scancode = e.scancode;
    k.mod = e.mod;
    k.is_press = is_press;
    k.is_repeat = is_press && e.repeat;
    k.option_types_text = !key_bindings::option_is_meta(state->option_as_meta, e.mod);
    // What the key types with Shift, from the layout itself. SDL's own
    // keycode swaps in a Latin letter on layouts like Russian, so the layout's
    // shifted letter (Ф) would no longer go with it (a); the uppercase of the
    // letter SDL reported does.
    const SDL_Keycode plain = SDL_GetKeyFromScancode(e.scancode, SDL_KMOD_NONE, false);
    if (plain == e.key) {
        k.shifted = SDL_GetKeyFromScancode(e.scancode, SDL_KMOD_SHIFT, false);
    } else if (e.key >= 'a' && e.key <= 'z') {
        k.shifted = e.key - 'a' + 'A';
    }
    return k;
}

// Scrolls a pane while a drag-selection is held past its top or bottom edge,
// and keeps the selection's end on the row now at that edge.
static void mouse_state_pts(float* x, float* y);

static void drag_select_autoscroll(AppState* state, TerminalWindow* tw, Pane* pane, float dt) {
    // In points, as the pane's rect is: SDL's own position is in pixels on
    // Windows, which puts the edges and the column off by the display scale.
    float mx = 0.0f, my = 0.0f;
    const SDL_MouseButtonFlags buttons = SDL_GetMouseState(nullptr, nullptr);
    mouse_state_pts(&mx, &my);
    bool held = (buttons & SDL_BUTTON_LMASK) && SDL_GetMouseFocus() == tw->window;
    auto g = pane->lock();
    if (!held || !g->is_selecting()) {
        pane->drag_scroll_accumulator = 0.0f;
        return;
    }
    const float top = pane->rect.y + state->padding;
    const float bottom = top + g->get_rows() * tw->cell_h;
    float past = 0.0f;  // points past the edge: up is positive, toward history
    if (my < top) past = top - my;
    else if (my > bottom) past = -(my - bottom);
    if (past == 0.0f) {
        pane->drag_scroll_accumulator = 0.0f;
        return;
    }
    // Lines a second: a few right at the edge, up to about a screenful a
    // second a few rows out.
    const float rows_past = std::abs(past) / tw->cell_h;
    const float speed = std::min(4.0f + rows_past * 12.0f, 80.0f);
    pane->drag_scroll_accumulator += (past > 0.0f ? speed : -speed) * dt;
    const int lines = static_cast<int>(pane->drag_scroll_accumulator);  // toward zero
    if (lines == 0) return;
    pane->drag_scroll_accumulator -= static_cast<float>(lines);
    g->scroll_view(lines);
    const int col = static_cast<int>((mx - pane->rect.x - state->padding) / tw->cell_w);
    g->update_selection(col, past > 0.0f ? 0 : g->get_rows() - 1);
}

// Application keypad mode (DECKPAM). The final byte each keypad key sends as
// an SS3 sequence, which is how a full-screen app tells a keypad 1 from the 1
// on the number row. Numeric mode sends the plain character instead, which is
// what SDL_EVENT_TEXT_INPUT already delivers.
static char app_keypad_final(SDL_Keycode sym) {
    switch (sym) {
        case SDLK_KP_0: return 'p';
        case SDLK_KP_1: return 'q';
        case SDLK_KP_2: return 'r';
        case SDLK_KP_3: return 's';
        case SDLK_KP_4: return 't';
        case SDLK_KP_5: return 'u';
        case SDLK_KP_6: return 'v';
        case SDLK_KP_7: return 'w';
        case SDLK_KP_8: return 'x';
        case SDLK_KP_9: return 'y';
        case SDLK_KP_PERIOD:   return 'n';
        case SDLK_KP_ENTER:    return 'M';
        case SDLK_KP_PLUS:     return 'k';
        case SDLK_KP_MINUS:    return 'm';
        case SDLK_KP_MULTIPLY: return 'j';
        case SDLK_KP_DIVIDE:   return 'o';
        case SDLK_KP_COMMA:    return 'l';
        case SDLK_KP_EQUALS:   return 'X';
        default: return 0;
    }
}

extern "C" void trigger_menu_render_tick() {
    if (g_app_state) {
        SDL_AppIterate(g_app_state);
    }
}

// TerminalWindow struct contains all state properties for a single tab/window

static std::string resolve_default_video_path() {
    std::string default_video = "sinkpool.mp4";
    std::string resolved_video = get_bundle_resource_path(default_video);
    FILE* f_vid = fopen(resolved_video.c_str(), "r");
    if (f_vid) {
        fclose(f_vid);
        return resolved_video;
    }
    
    // Check fallback locations
    const char* fallbacks[] = {
        "backgrounds/sinkpool.mp4",
        "../backgrounds/sinkpool.mp4"
    };
    for (const char* fb : fallbacks) {
        FILE* f_fb = fopen(fb, "r");
        if (f_fb) {
            fclose(f_fb);
            return fb;
        }
    }
    return default_video;
}

// The bundled Monaspace Neon: the app bundle's copy, else the source tree's
// when run from a build directory. Empty if neither is there.
static std::string resolve_bundled_font_path() {
    const std::string candidates[] = {
        get_bundle_resource_path("MonaspaceNeon-Regular.otf"),
        "fonts/MonaspaceNeon-Regular.otf",
        "../fonts/MonaspaceNeon-Regular.otf",
    };
    for (const std::string& path : candidates) {
        FILE* f = fopen(path.c_str(), "r");
        if (f) {
            fclose(f);
            return path;
        }
    }
    return "";
}

static std::string resolve_default_font_path() {
    std::string bundled = resolve_bundled_font_path();
    if (!bundled.empty()) return bundled;
    const char* fallbacks[] = {
        "/System/Library/Fonts/SFNSMono.ttf",
        "/System/Library/Fonts/Supplemental/Courier New.ttf"
    };
    for (const char* path : fallbacks) {
        FILE* f_fb = fopen(path, "r");
        if (f_fb) {
            fclose(f_fb);
            return path;
        }
    }
    return "Courier New.ttf";
}

// The bundled background and font are "pool" and "Monaspace Neon" in
// sink.toml; anything else is a path. A name sink doesn't know (from a newer
// config, or a typo) falls back to the bundled file rather than nothing.
static std::string resolve_background(const std::string& value) {
    return config::is_path(value) ? value : resolve_default_video_path();
}

// The video a preset plays: [video] file for background = "video" (none
// picked yet: none), the background itself when it's a path, else pool.
static std::string video_path_of(const config::PresetValues& p) {
    if (strcasecmp(p.background.c_str(), "video") == 0) return p.video_file;
    return resolve_background(p.background);
}

// The bundled font's name in sink.toml.
static bool is_bundled_font_name(const std::string& value) {
    return strcasecmp(value.c_str(), "Monaspace Neon") == 0;
}

// A font as FontManager takes it: a path, or the name of an installed font.
// One that isn't installed falls back to the bundled font, and Settings says
// so (update_config_notice).
static std::string resolve_font(const std::string& value) {
    if (config::is_path(value)) return value;
    if (is_bundled_font_name(value) || !FontManager::can_open(value)) return resolve_default_font_path();
    return value;
}

static std::string font_setting(const std::string& resolved_path) {
    return resolved_path.find("MonaspaceNeon-Regular.otf") != std::string::npos ? std::string("Monaspace Neon")
                                                                                : resolved_path;
}

static void refresh_settings_ui_presets(AppState* state);

// A preset's colors: its theme (sink's own if the name isn't one), with any
// [presets.<name>.colors] overrides on top.
static ColorScheme scheme_for(const config::PresetValues& p) {
    const themes::Theme* t = themes::find(p.theme);
    if (!t) t = &themes::all().front();
    auto color = [](const themes::Rgb& c, float alpha = 1.0f) {
        return SDL_FColor{ c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, alpha };
    };
    auto pick = [&](const std::string& override_hex, const themes::Rgb& theme_color) {
        themes::Rgb rgb;
        return (!override_hex.empty() && themes::parse_hex(override_hex, rgb)) ? rgb : theme_color;
    };
    ColorScheme s;
    s.foreground = color(pick(p.foreground, t->foreground));
    s.background = color(pick(p.background_color, t->background));
    s.cursor = color(pick(p.cursor, t->cursor));
    s.selection = color(pick(p.selection, t->selection), t->selection_alpha);
    const std::vector<themes::Rgb> readable = themes::readable_palette(*t);
    s.has_text_palette = p.improve_contrast;
    for (int i = 0; i < 16; ++i) {
        const std::string own = i < static_cast<int>(p.palette.size()) ? p.palette[i] : std::string();
        s.palette[i] = color(pick(own, t->palette[i]));
        s.text_palette[i] = color(pick(own, readable[i]));
    }
    return s;
}

using Backdrop = TerminalWindow::Backdrop;

// `background` as a kind. Anything not named here is a video: a path, or a
// built-in one such as "pool".
static Backdrop backdrop_of(const std::string& background) {
    static const std::pair<const char*, Backdrop> kinds[] = {
        { "color", Backdrop::Color },           { "gradient", Backdrop::Gradient },
        { "gel", Backdrop::Gel },               { "clear", Backdrop::Clear },
        { "frosted glass", Backdrop::Frosted },
        { "shader", Backdrop::Shader },           { "image", Backdrop::Image },
        { "video", Backdrop::Video },
    };
    // A path is a video -- or a picture, by its extension, as a picture
    // picked as a video used to be saved.
    if (config::is_path(background)) return picture::looks_like_picture(background) ? Backdrop::Image : Backdrop::Video;
    for (const auto& [name, kind] : kinds) {
        if (strcasecmp(name, background.c_str()) == 0) return kind;
    }
    return Backdrop::Video;
}

// What Settings shows for the background: the kind's name, or the video.
static std::string background_display(const AppState* state) {
    const Backdrop kind = backdrop_of(state->background);
    if (kind == Backdrop::Image) return "image";
    if (kind == Backdrop::Video) return strcasecmp(state->background.c_str(), "pool") == 0 ? "pool" : "video";
    return state->background;
}

// The picture an image background shows: the background itself when it's a
// path to one, otherwise [image] file.
static std::string image_path_of(const config::PresetValues& p) {
    return config::is_path(p.background) ? p.background : p.image_file;
}

static void release_image_background(TerminalWindow* tw) {
    if (tw->image_texture) SDL_DestroyTexture(tw->image_texture);
    tw->image_texture = nullptr;
    tw->image_path.clear();
}

// Decodes `path` into this window's image background. Pictures past 8192
// pixels a side are shrunk to it: no window is bigger, and the GPU's
// textures stop not far past that.
static void load_image_background(TerminalWindow* tw, const std::string& path) {
    release_image_background(tw);
    tw->image_error.clear();
    if (path.empty()) return;
    tw->image_path = path;
    const std::string name = path.substr(path.rfind('/') == std::string::npos ? 0 : path.rfind('/') + 1);
    picture::Pixels px;
    picture::Source src = picture::Source::from_file(path);
    if (!src.ok()) {
        tw->image_error = name + " isn't a picture this computer can open";
        return;
    }
    if (!src.decode(8192, px)) {
        tw->image_error = "couldn't read " + name;
        return;
    }
    tw->image_texture = SDL_CreateTexture(tw->renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, px.w, px.h);
    if (!tw->image_texture) {
        tw->image_error = name + ": " + SDL_GetError();
        return;
    }
    SDL_UpdateTexture(tw->image_texture, nullptr, px.rgba.data(), px.w * 4);
    SDL_SetTextureBlendMode(tw->image_texture, SDL_BLENDMODE_BLEND);
}

// HDR text asks for a linear, extended-range output: SDL's GPU renderer
// draws in linear light into a 16-bit float swap chain, which the system
// shows brighter than white. Where the display can't take one -- Windows with
// HDR off, which is most Windows displays -- SDL leaves the swap chain as it
// was, plain 8-bit sRGB, and goes on drawing linear values into it: every
// color came out far too dark (mid-grey #808080 as #373737). The SDR-linear
// swap chain is the same 8-bit one with an sRGB view, which encodes the linear
// values as they're written, so the colors come out right; above-white text
// just stops at white, all an SDR display can show anyway. macOS always takes
// the extended-range one. Call after SDL_SetRenderVSync: SDL sets the swap
// chain again only when the present mode changes.
static void keep_linear_output_encoded(SDL_Renderer* renderer, SDL_Window* window) {
    SDL_PropertiesID props = SDL_GetRendererProperties(renderer);
    if (SDL_GetNumberProperty(props, SDL_PROP_RENDERER_OUTPUT_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB) !=
        SDL_COLORSPACE_SRGB_LINEAR) {
        return;
    }
    auto* device = static_cast<SDL_GPUDevice*>(SDL_GetPointerProperty(props, SDL_PROP_RENDERER_GPU_DEVICE_POINTER, nullptr));
    if (!device ||
        SDL_WindowSupportsGPUSwapchainComposition(device, window, SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR) ||
        !SDL_WindowSupportsGPUSwapchainComposition(device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR_LINEAR)) {
        return;
    }
    if (!SDL_SetGPUSwapchainParameters(device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR_LINEAR,
                                       SDL_GPU_PRESENTMODE_VSYNC)) {
        std::cerr << "hdr text: couldn't set an sRGB swap chain: " << SDL_GetError() << std::endl;
    }
}

// The glass backgrounds' tint, premultiplied, which is how the system lays a
// see-through window over the desktop (macOS's layer compositing; on Windows,
// the premultiplied swap chain sink's SDL patch binds to DirectComposition).
// Straight color came out as the full color added on top of the desktop
// rather than covering `alpha` of it: invisible with the themes' near-black
// backgrounds, garish with a tint picked in settings.
//
// Where the scaling happens depends on what the system blends. SDL takes draw
// colors as sRGB, and with HDR text converts them to linear light itself.
// With the extended-range swap chain (macOS; Windows with HDR on) the system
// blends in linear light too, so the color is taken to linear, scaled there
// and brought back, for SDL's conversion to land on the right value. With the
// 8-bit one (keep_linear_output_encoded: Windows with HDR off) what reaches
// the system is sRGB again and it blends that, so the sRGB value is scaled,
// as without HDR text.
static SDL_FColor premultiplied_tint(SDL_Renderer* renderer, SDL_Window* window, const SDL_FColor& c, float alpha) {
    SDL_PropertiesID props = SDL_GetRendererProperties(renderer);
    auto* device = static_cast<SDL_GPUDevice*>(SDL_GetPointerProperty(props, SDL_PROP_RENDERER_GPU_DEVICE_POINTER, nullptr));
    const bool linear =
        SDL_GetNumberProperty(props, SDL_PROP_RENDERER_OUTPUT_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB) ==
            SDL_COLORSPACE_SRGB_LINEAR &&
        device && SDL_GetGPUSwapchainTextureFormat(device, window) == SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    auto scale = [&](float v) {
        if (!linear) return v * alpha;
        const float lin = v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
        const float out = lin * alpha;
        return out <= 0.0031308f ? out * 12.92f : 1.055f * std::pow(out, 1.0f / 2.4f) - 0.055f;
    };
    return { scale(c.r), scale(c.g), scale(c.b), alpha };
}

// Draws a video frame or picture as the window's background, as
// background_fit says: stretched to the window; filling it in proportion,
// centered and cropped; or all of it in proportion, centered, with the
// theme's background (already drawn) showing around it.
static void draw_fitted_background(TerminalWindow* tw, SDL_Texture* tex, int out_w, int out_h,
                                   HlgVideo* hlg = nullptr) {
    float w = 0.0f, h = 0.0f;
    SDL_GetTextureSize(tex, &w, &h);
    if (w <= 0.0f || h <= 0.0f || out_w <= 0 || out_h <= 0) return;
    const float ow = static_cast<float>(out_w), oh = static_cast<float>(out_h);
    SDL_FRect src{}, dst{};
    const SDL_FRect* src_p = nullptr;
    const SDL_FRect* dst_p = nullptr;
    // Pool is a scene, not a picture to frame: it always fills the window.
    const bool pool = strcasecmp(tw->background.c_str(), "pool") == 0;
    if (pool) {
    } else if (tw->background_fit == "fill") {
        const float scale = std::max(ow / w, oh / h);
        src = { (w - ow / scale) / 2.0f, (h - oh / scale) / 2.0f, ow / scale, oh / scale };
        src_p = &src;
    } else if (tw->background_fit == "fit") {
        const float scale = std::min(ow / w, oh / h);
        dst = { (ow - w * scale) / 2.0f, (oh - h * scale) / 2.0f, w * scale, h * scale };
        dst_p = &dst;
    }
    tw->hue_shift.draw(tw->renderer, tex, tw->hue_shift_degrees, tw->exposure, tw->crt_mode_enabled, src_p, dst_p, hlg);
}

static contrast::Color to_contrast_color(const SDL_FColor& c) {
    const PackedColor p = pack_color(c);
    return { p.r, p.g, p.b };
}

// How much of the background's light the glow behind text lets through.
static constexpr float kGlowLeaves = 0.5f;

// The luminance most of the background is under (three quarters of it), as
// minimum_contrast needs it: the background drawn again, tiny, and read back.
// Reading waits for the GPU, so this is done about once a second and only
// while there's a minimum. False when there's nothing to go by yet.
static bool measure_background(TerminalWindow* tw, float& luminance) {
    const float plain = contrast::luminance(to_contrast_color(tw->backdrop_color));
    switch (tw->backdrop) {
        case Backdrop::Color:
            luminance = plain;
            return true;
        case Backdrop::Clear:
        case Backdrop::Frosted:
            // The desktop is anyone's guess: something middling, tinted.
            luminance = 0.2f * (1.0f - tw->glass_tint) + plain * tw->glass_tint;
            return true;
        default:
            break;
    }
    SDL_Texture* picture = tw->backdrop == Backdrop::Image ? tw->image_texture
                         : tw->has_video                    ? tw->video_engine.get_texture() : nullptr;
    const bool shaded = ((tw->backdrop == Backdrop::Gradient || tw->backdrop == Backdrop::Gel) &&
                         tw->background_shader.is_ready()) ||
                        (tw->backdrop == Backdrop::Shader && tw->user_shader.is_ready());
    if (!picture && !shaded) {
        if (tw->has_video) return false;  // its first frame is on the way
        luminance = plain * tw->exposure;
        return true;
    }

    constexpr int kW = 64, kH = 36;
    SDL_Renderer* r = tw->renderer;
    if (!tw->measure_texture) {
        // The renderer's own colorspace: the shaders write for it.
        SDL_PropertiesID props = SDL_CreateProperties();
        const bool linear = tw->hdr_console_enabled;
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER,
                              linear ? SDL_PIXELFORMAT_RGBA64_FLOAT : SDL_PIXELFORMAT_RGBA32);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER,
                              linear ? SDL_COLORSPACE_SRGB_LINEAR : SDL_COLORSPACE_SRGB);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_TARGET);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, kW);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, kH);
        tw->measure_texture = SDL_CreateTextureWithProperties(r, props);
        SDL_DestroyProperties(props);
        if (!tw->measure_texture) return false;
    }
    SDL_Texture* target = SDL_GetRenderTarget(r);
    SDL_SetRenderTarget(r, tw->measure_texture);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderClear(r);
    if (picture) {
        // Without the hue shift, which keeps how light things are.
        SDL_SetRenderColorScale(r, tw->exposure);
        HlgVideo::render(tw->backdrop == Backdrop::Video ? tw->video_engine.hlg() : nullptr, r, picture, nullptr, nullptr);
        SDL_SetRenderColorScale(r, 1.0f);
    } else if (tw->backdrop == Backdrop::Shader) {
        ShaderBackground::Frame f;
        f.time = tw->user_shader_time;
        f.time_delta = 1.0f / 60.0f;
        f.frame = tw->user_shader_frame;
        f.exposure = tw->exposure;
        f.hue_degrees = tw->hue_shift_degrees;
        tw->user_shader.draw(r, f);
    } else {
        BackgroundShader::Params params = tw->backdrop_params;
        params.exposure = tw->backdrop == Backdrop::Gel ? tw->exposure : 1.0f;
        params.hue_degrees = tw->backdrop == Backdrop::Gel ? tw->hue_shift_degrees : 0.0f;
        params.logical_w = 1000.0f;  // a window's worth, so the pattern is the size it's shown at
        params.logical_h = 560.0f;
        tw->background_shader.draw(r, params);
    }
    const float white = tw->hdr_console_enabled ? gpu_shader::target_sdr_white(r) : 1.0f;
    SDL_Surface* read = SDL_RenderReadPixels(r, nullptr);
    SDL_SetRenderTarget(r, target);
    if (!read) return false;

    std::vector<float> light;
    light.reserve(kW * kH);
    if (tw->hdr_console_enabled) {
        SDL_Surface* f = SDL_ConvertSurface(read, SDL_PIXELFORMAT_RGBA128_FLOAT);
        for (int y = 0; f && y < f->h; ++y) {
            const float* p = reinterpret_cast<const float*>(static_cast<const Uint8*>(f->pixels) + y * f->pitch);
            for (int x = 0; x < f->w; ++x, p += 4) {
                light.push_back(std::clamp((0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2]) / white, 0.0f, 1.0f));
            }
        }
        SDL_DestroySurface(f);
    } else {
        SDL_Surface* c = SDL_ConvertSurface(read, SDL_PIXELFORMAT_RGBA32);
        for (int y = 0; c && y < c->h; ++y) {
            const Uint8* p = static_cast<const Uint8*>(c->pixels) + y * c->pitch;
            for (int x = 0; x < c->w; ++x, p += 4) light.push_back(contrast::luminance({ p[0], p[1], p[2] }));
        }
        SDL_DestroySurface(c);
    }
    SDL_DestroySurface(read);
    if (light.empty()) return false;
    // Text is lost on the side of the background nearest its own.
    const bool dark_text = contrast::luminance(to_contrast_color(tw->color_scheme.foreground)) <
                           contrast::luminance(to_contrast_color(tw->color_scheme.background));
    auto at = light.begin() + static_cast<std::ptrdiff_t>(light.size() * (dark_text ? 1 : 3) / 4);
    std::nth_element(light.begin(), at, light.end());
    luminance = *at;
    return true;
}

// Keeps tw->background_luminance near the background's, while something needs
// it: measured once a second (sooner when the exposure is being changed), and
// moved toward smoothly, so text changes color no faster than the eye forgives.
static void follow_background_luminance(TerminalWindow* tw, float dt) {
    if (tw->minimum_contrast <= 1.0f) {
        tw->background_luminance = -1.0f;
        tw->measured_at = 0;
        return;
    }
    const Uint64 now = SDL_GetTicks();
    const Uint64 every = tw->measured_exposure != tw->exposure ? 100 : 1000;
    if (tw->measured_at == 0 || now - tw->measured_at >= every) {
        tw->measured_at = now;
        float l = 0.0f;
        if (measure_background(tw, l)) {
            tw->measured_exposure = tw->exposure;
            tw->measured_luminance = l;
            if (tw->background_luminance < 0.0f) tw->background_luminance = l;
        }
    }
    if (tw->background_luminance < 0.0f) return;
    const float to_go = tw->measured_luminance - tw->background_luminance;
    // Settles rather than creeping, so the grid can keep the colors it has
    // worked out.
    if (std::fabs(to_go) < 0.002f) return;
    tw->background_luminance += to_go * std::min(1.0f, dt * 3.0f);
}

static SDL_FColor mix_color(const SDL_FColor& a, const SDL_FColor& b, float t) {
    return { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, 1.0f };
}

static SDL_FColor hex_color(const std::string& hex) {
    themes::Rgb rgb;
    themes::parse_hex(hex, rgb);
    return { rgb.r / 255.0f, rgb.g / 255.0f, rgb.b / 255.0f, 1.0f };
}

// Gives a window its preset's background: opens or closes the video (only
// when it changes), works out the gradient's and gel's colors -- the
// preset's own, else built from the theme -- and shows the right macOS view
// behind the window. tw->color_scheme must already be the preset's.
// The gradient's stops: the preset's, or the theme's background deepening
// toward its blue.
static std::vector<SDL_FColor> gradient_stops(const config::PresetValues& p, const ColorScheme& scheme) {
    std::vector<SDL_FColor> stops;
    if (p.gradient_colors.size() >= 2) {
        for (size_t i = 0; i < std::min<size_t>(p.gradient_colors.size(), 8); ++i) {
            stops.push_back(hex_color(p.gradient_colors[i]));
        }
    } else {
        stops.push_back(scheme.background);
        stops.push_back(mix_color(scheme.background, scheme.palette[4], 0.5f));
    }
    return stops;
}

static std::string hex_of(const SDL_FColor& c) {
    auto byte = [](float v) { return static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
    char buf[8];
    std::snprintf(buf, sizeof(buf), "#%02x%02x%02x", byte(c.r), byte(c.g), byte(c.b));
    return buf;
}

static void apply_background(AppState* state, TerminalWindow* tw, const config::PresetValues& p) {
    (void)state;
    tw->background = p.background;
    tw->backdrop = backdrop_of(p.background);

    const std::string video = tw->backdrop == Backdrop::Video ? video_path_of(p) : std::string();
    if (tw->video_path != video) {
        tw->video_engine.stop();
        tw->video_engine.close_video();
        tw->has_video = false;
        tw->video_path = video;
        if (!video.empty() && tw->video_engine.open_video(tw->renderer, video)) {
            tw->video_engine.start();
            tw->has_video = true;
            tw->fade_state = TerminalWindow::FADE_HOLD_BLACK;
            tw->fade_opacity = 1.0f;
        }
    }

    if (tw->backdrop == Backdrop::Shader) {
        if (p.shader_file.empty()) {
            tw->user_shader.cleanup();
        } else if (tw->user_shader.path() != p.shader_file || !tw->user_shader.is_ready()) {
            if (!tw->user_shader.load(tw->renderer, p.shader_file, tw->hdr_console_enabled)) {
                std::cerr << "Shader background: " << tw->user_shader.error() << std::endl;
            }
            tw->user_shader_time = 0.0f;
            tw->user_shader_frame = 0;
        }
    } else {
        tw->user_shader.cleanup();  // nothing compiled or held while it isn't shown
    }
    if (tw->backdrop == Backdrop::Image) {
        const std::string path = image_path_of(p);
        if (path != tw->image_path || (!tw->image_texture && tw->image_error.empty())) {
            load_image_background(tw, path);
            if (!tw->image_error.empty()) std::cerr << "Image background: " << tw->image_error << std::endl;
        }
    } else {
        release_image_background(tw);
        tw->image_error.clear();
    }

    const ColorScheme& scheme = tw->color_scheme;
    tw->backdrop_color = scheme.background;
    tw->glass_tint = static_cast<float>(p.glass_tint);
    tw->glass_roughness = static_cast<float>(p.glass_roughness);
    tw->background_fit = p.background_fit;
    tw->gel_speed = static_cast<float>(p.gel_speed);

    BackgroundShader::Params& bp = tw->backdrop_params;
    if (tw->backdrop == Backdrop::Gradient) {
        bp.mode = BackgroundShader::Mode::Gradient;
        bp.angle_degrees = static_cast<float>(p.gradient_angle);
        const std::vector<SDL_FColor> stops = gradient_stops(p, scheme);
        bp.count = static_cast<int>(stops.size());
        for (int i = 0; i < bp.count; ++i) bp.colors[i] = stops[i];
    } else if (tw->backdrop == Backdrop::Gel) {
        bp.mode = BackgroundShader::Mode::Gel;
        if (p.gel_colors.size() == 5) {
            for (int i = 0; i < 5; ++i) bp.colors[i] = hex_color(p.gel_colors[i]);
        } else if (strcasecmp(p.theme.c_str(), "sink") == 0) {
            // sink's own theme: the original nebula, purple falling to black.
            const SDL_FColor original[5] = {
                {0.012f, 0.006f, 0.020f, 1}, {0.110f, 0.035f, 0.170f, 1}, {0.300f, 0.075f, 0.380f, 1},
                {0.560f, 0.200f, 0.640f, 1}, {0.820f, 0.560f, 0.900f, 1},
            };
            for (int i = 0; i < 5; ++i) bp.colors[i] = original[i];
        } else {
            // The same shape in the theme's colors: its background, darkened,
            // for the depths, its magenta for the cloud, its text for the
            // wisps. The steps between keep the original's proportions -- the
            // deep layer about a fifth of the way to the cloud's color, the
            // next about half -- or the nebula loses its depth.
            const SDL_FColor& accent = scheme.palette[5];
            const SDL_FColor depths = mix_color(scheme.background, SDL_FColor{0, 0, 0, 1}, 0.75f);
            bp.colors[0] = depths;
            bp.colors[1] = mix_color(depths, accent, 0.2f);
            bp.colors[2] = mix_color(depths, accent, 0.5f);
            bp.colors[3] = accent;
            bp.colors[4] = mix_color(accent, scheme.foreground, 0.5f);
        }
    }

    // The window's, so only from the tab it shows: a tab behind another
    // gets it when it's shown (show_tab).
    if (tab_is_shown(tw)) {
        set_macos_window_backdrop(tw->window, tw->backdrop == Backdrop::Frosted ? 1 : 0, tw->glass_roughness);
    }
}

// For the File menu's "New Window/Tab with Preset" submenus (macos_menu.mm).
std::vector<std::string> current_preset_names() {
    if (!g_app_state) return {};
    return config::preset_names(static_cast<AppState*>(g_app_state)->config.config());
}

// Saves what the Settings window changed: each setting that differs from what
// sink.toml says goes into [edits], on top of the active preset. The preset
// itself only changes when "save" is clicked, and "new" makes a preset of the
// lot. Written to disk once the changes stop (ConfigStore).
static void save_config(AppState* state) {
    ConfigStore& store = state->config;
    const config::PresetValues saved = config::resolve_active(store.config());

    std::vector<std::pair<std::string, config::Value>> changes;
    auto changed_str = [&](const char* key, const std::string& now, const std::string& before) {
        if (now != before) changes.push_back({ key, config::Value(now) });
    };
    auto changed_num = [&](const char* key, double now, double before) {
        if (std::fabs(now - before) > 1e-6) changes.push_back({ key, config::Value(now) });
    };
    auto changed_bool = [&](const char* key, bool now, bool before) {
        if (now != before) changes.push_back({ key, config::Value(now) });
    };
    changed_str("background", state->background, saved.background);
    changed_str("shader.file", config::contract_home(state->shader_file), config::contract_home(saved.shader_file));
    changed_str("background_fit", state->background_fit, saved.background_fit);
    changed_num("glass.roughness", state->glass_roughness, saved.glass_roughness);
    changed_str("colors.background", state->background_color, saved.background_color);
    changed_str("colors.foreground", state->text_color, saved.foreground);
    if (state->gradient_colors != saved.gradient_colors) {
        changes.push_back({ "gradient.colors", config::Value(state->gradient_colors) });
    }
    changed_num("gradient.angle", state->gradient_angle, saved.gradient_angle);
    changed_str("video.file", config::contract_home(state->video_file),
                config::contract_home(config::is_path(saved.background) && backdrop_of(saved.background) == Backdrop::Video
                                          ? saved.background : saved.video_file));
    changed_str("image.file", config::contract_home(state->image_file), config::contract_home(image_path_of(saved)));
    changed_str("font", font_setting(state->font_path),
                config::is_path(saved.font) ? saved.font : font_setting(resolve_font(saved.font)));
    changed_num("exposure", state->exposure, saved.exposure);
    changed_num("hue_shift", state->hue_shift, saved.hue_shift);
    changed_bool("typing_animation", state->animated_typing, saved.typing_animation);
    changed_bool("title_bar", state->vibrancy_enabled, saved.title_bar);
    changed_bool("crt", state->crt_mode_enabled, saved.crt);
    changed_bool("ligatures", state->ligatures_enabled, saved.ligatures);
    changed_bool("improve_contrast", state->improve_contrast, saved.improve_contrast);
    changed_num("minimum_contrast", state->minimum_contrast, static_cast<float>(saved.minimum_contrast));
    changed_bool("hdr_text", state->hdr_console_enabled, saved.hdr_text);
    changed_str("theme", state->theme_name, saved.theme);
    if (changes.empty()) return;

    for (const auto& [key, value] : changes) store.set_edit(key, value);
    refresh_settings_ui_presets(state);  // "(edited)", and whether "save" can be clicked
}

// Copies a resolved preset into AppState's live settings (windows are
// updated separately, by apply_preset_to_state_and_windows).
static void set_state_from_preset(AppState* state, const config::PresetValues& p) {
    state->active_preset_name = p.name;
    state->background = p.background;
    state->video_path = backdrop_of(p.background) == Backdrop::Video ? video_path_of(p) : std::string();
    state->video_file = backdrop_of(p.background) == Backdrop::Video && config::is_path(p.background) ? p.background
                                                                                                       : p.video_file;
    state->shader_file = p.shader_file;
    state->image_file = backdrop_of(p.background) == Backdrop::Image ? image_path_of(p) : p.image_file;
    state->background_fit = p.background_fit;
    state->glass_roughness = static_cast<float>(p.glass_roughness);
    state->background_color = p.background_color;
    state->text_color = p.foreground;
    state->gradient_colors = p.gradient_colors;
    state->gradient_angle = p.gradient_angle;
    state->font_path = resolve_font(p.font);
    state->base_font_size = static_cast<float>(p.font_size);
    state->line_height = static_cast<float>(p.line_height);
    state->color_scheme = scheme_for(p);
    state->theme_name = p.theme;
    state->exposure = static_cast<float>(p.exposure);
    state->hue_shift = static_cast<float>(p.hue_shift);
    state->animated_typing = p.typing_animation;
    state->vibrancy_enabled = p.title_bar;
    state->crt_mode_enabled = p.crt;
    state->ligatures_enabled = p.ligatures;
    state->hdr_console_enabled = p.hdr_text;
    state->improve_contrast = p.improve_contrast;
    state->minimum_contrast = static_cast<float>(p.minimum_contrast);
}

// Puts each action's key from [keybindings] on its menu item, so the menus
// show what the keys actually do. Before the menus exist this does nothing;
// SDL_AppInit calls it again once they do.
static void apply_menu_shortcuts(AppState* state) {
#if defined(__APPLE__)
    if (!state->menus_ready) return;
    for (const keybindings::Action& a : keybindings::actions()) {
        std::optional<keybindings::Chord> c = keybindings::key_for(state->bindings, a.name);
        if (c) set_menu_shortcut(a.name, c->key.c_str(), c->cmd, c->shift, c->opt, c->ctrl);
        else   set_menu_shortcut(a.name, "", false, false, false, false);
    }
#else
    (void)state;
#endif
}

// The settings that aren't part of a preset.
static void apply_global_settings(AppState* state) {
    const config::Config& c = state->config.config();
    PTYBridge::set_shell_integration_enabled(config::global_bool(c, "shell.integration"));
    g_threaded_parse = config::global_bool(c, "terminal.threaded_parser");
    if (const char* v = SDL_getenv("SINK_THREADED_PARSER")) g_threaded_parse = std::strcmp(v, "0") != 0;
    PTYBridge::ShellSettings shell;
    shell.command = config::expand_home(config::global_string(c, "shell.command"));
    shell.args = config::global_strings(c, "shell.args");
    shell.login = config::global_bool(c, "shell.login");
    shell.env = config::global_table(c, "shell.env");
    shell.working_directory = config::expand_home(config::global_string(c, "shell.working_directory"));
    PTYBridge::set_shell_settings(shell);

    // [keybindings], resolved over the defaults (problems were reported when
    // the file was read). The menus show them once they exist.
    std::vector<keybindings::UserEntry> user;
    for (const auto& [key, value] : config::global_table(c, "keybindings")) {
        keybindings::UserEntry e;
        e.key = key;
        if (!value.empty() && value[0] == config::kKeybindingText) {
            e.text = value.substr(1);
            e.has_text = true;
        } else {
            e.action = value;
        }
        user.push_back(e);
    }
    state->bindings = keybindings::resolve(user);
    apply_menu_shortcuts(state);
    state->option_as_meta = key_bindings::parse_option_as_meta(config::option_as_meta(c));
    SDL_SetHint(SDL_HINT_MAC_OPTION_AS_ALT, key_bindings::option_as_alt_hint(state->option_as_meta));
    state->scrollback_lines = static_cast<int>(config::global_int(c, "terminal.scrollback_lines"));
}

// Reads sink.toml (creating or migrating it as needed) into AppState, before
// any window exists.
static void load_config(AppState* state) {
    state->config.load();
    for (const config::Diagnostic& w : state->config.config().warnings) {
        std::cerr << (w.file.empty() ? std::string("sink.toml") : w.file) << ": line " << w.line << ": " << w.message << std::endl;
    }
    apply_global_settings(state);
    const config::Config& c = state->config.config();
    set_state_from_preset(state, config::resolve_active(c));
}

// Spawn a new terminal window container
// `preset_override`, when non-null, seeds this one new window from that
// preset's saved settings instead of AppState's shared "active preset"
// fields -- used by the File menu's "New Window/Tab with Preset" submenus so
// picking a preset there only affects the window being created, the same
// way opening a new profile in Terminal.app leaves other windows alone.
// Plain "New Window"/"New Tab" (preset_override == nullptr) keep reading
// from AppState as before.
// Top inset (points) above the content area: sink's own custom-painted
// title bar strip, plus -- when this window has more than one tab -- the
// native tab bar that AppKit draws above it without resizing the content
// view (sink uses NSWindowStyleMaskFullSizeContentView, so that resize
// never happens on its own; without this the tab strip just overlaps the
// first row of terminal content). Only ever *adds* to the tuned 32/34pt
// base, so a single-tab window's already pixel-matched layout is untouched.
//
// Except in full screen, where there is no title bar to make room for: macOS
// hides it and slides it down over the content only while the pointer is at
// the top edge, as Terminal.app does. The base used to apply there too,
// leaving a 34pt strip of background above the grid in every full-screen
// window. In full screen the native inset is used alone -- normally 0, and
// anything macOS does keep on screen, like a tab bar, still respected.
static float get_top_offset_pts(TerminalWindow* tw) {
    float base = tw->vibrancy_enabled ? 32.0f : 34.0f;
#if defined(__APPLE__)
    float native = get_native_content_top_inset(tw->window);
    if (is_native_fullscreen(tw->window)) return std::max(0.0f, native);
    if (native > base) return native;
#elif defined(SINK_OWN_TITLE_BAR)
    // The strip is sink's whole title bar on Windows and Linux
    // (title_bar.hpp), one height whatever the preset's title_bar says:
    // that's macOS's vibrancy, which neither has a counterpart of. Full
    // screen has none.
    if (is_native_fullscreen(tw->window)) return 0.0f;
    base = 32.0f;
#endif
    return base;
}

// Pixels per point for a window's backing store: what layout's points have to
// be multiplied by to land on the right pixels.
//
// On Windows and X11 that's the display's scale (the "Scale" in Windows'
// display settings, 1.5 at 150%; Xft.dpi over 96 on X11). SDL works in
// pixels there -- window sizes and mouse positions included, at a pixel
// density of 1 -- so sink defines its points as pixels over that scale, the
// same points it has on macOS and Wayland, and converts what SDL hands it
// (window_size_pts, mouse_state_pts, points_from_pixels). See sdl_pixels.hpp.
// It changes with the system's zoom and from display to display; the
// per-frame check in refresh_display_scale follows it.
static float window_pixel_density(SDL_Window* window) {
    return pixels_per_point(window);
}

// The window's size in points.
static void window_size_pts(SDL_Window* window, int* w, int* h) {
    SDL_GetWindowSize(window, w, h);
    if (!sdl_works_in_pixels()) return;
    const float s = window_pixel_density(window);
    if (w) *w = static_cast<int>(std::lround(*w / s));
    if (h) *h = static_cast<int>(std::lround(*h / s));
}

// The pointer's position over the window with mouse focus, in its points.
static void mouse_state_pts(float* x, float* y) {
    SDL_GetMouseState(x, y);
    if (!sdl_works_in_pixels()) return;
    const float s = window_pixel_density(SDL_GetMouseFocus());
    if (x) *x /= s;
    if (y) *y /= s;
}

// An event's window coordinates, from SDL's pixels into the points the rest
// of sink works in -- done once, as events arrive, for the terminal windows
// (Settings, its own window, does its own scaling).
static void points_from_pixels(SDL_Event* event, const std::vector<TerminalWindow*>& windows) {
    if (!sdl_works_in_pixels()) return;
    SDL_Window* window = SDL_GetWindowFromEvent(event);
    if (!window) return;
    bool ours = false;
    for (const TerminalWindow* tw : windows) ours = ours || tw->window == window;
    if (!ours) return;
    const float s = window_pixel_density(window);
    if (s == 1.0f) return;
    switch (event->type) {
    case SDL_EVENT_MOUSE_MOTION:
        event->motion.x /= s; event->motion.y /= s;
        event->motion.xrel /= s; event->motion.yrel /= s;
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        event->button.x /= s; event->button.y /= s;
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        event->wheel.mouse_x /= s; event->wheel.mouse_y /= s;
        break;
    case SDL_EVENT_WINDOW_RESIZED:
        event->window.data1 = static_cast<Sint32>(std::lround(event->window.data1 / s));
        event->window.data2 = static_cast<Sint32>(std::lround(event->window.data2 / s));
        break;
    case SDL_EVENT_DROP_POSITION:
    case SDL_EVENT_DROP_FILE:
    case SDL_EVENT_DROP_TEXT:
        event->drop.x /= s; event->drop.y /= s;
        break;
    default:
        break;
    }
}

// The window's font at its current scale, and the cell size that follows.
static void load_window_font(AppState* state, TerminalWindow* tw) {
    const std::string& font = tw->font_path.empty() ? state->font_path : tw->font_path;
    std::string path = font.empty() ? "/System/Library/Fonts/SFNSMono.ttf" : font;
    float font_size_px = tw->font_size * tw->display_scale;
    if (!tw->font_manager.load_font(tw->renderer, path, font_size_px, false) &&
        !tw->font_manager.load_font(tw->renderer, resolve_default_font_path(), font_size_px, false)) {
        tw->font_manager.load_font(tw->renderer, "/System/Library/Fonts/Supplemental/Courier New.ttf", font_size_px, false);
    }
    tw->cell_w = (tw->font_manager.get_cell_width() / tw->display_scale) + 1.0f;
    tw->cell_h = (tw->font_manager.get_cell_height() / tw->display_scale) - 0.8f;
}

static void layout_panes(AppState* state, TerminalWindow* tw, bool apply_grids);

// Follows the window to a display of another density. The scale used to be
// read once, when the window opened, and kept for the whole app: a window
// opened on a Retina screen (2) and then shown on a 1x display -- moved
// there, or put full screen on it -- went on drawing everything at twice the
// size, so only the top-left quarter of the grid fit in the window. Normal
// shell use hid it, since a prompt sits top-left; the demo's full-screen video
// was the first thing to fill the grid.
//
// Checked every frame -- one cheap call -- rather than trusting a particular
// window event to arrive for every way a window can change displays. On a
// change: the font is rasterized again at the new size and the panes are laid
// out again, which resizes the grids and tells the shells.
static void refresh_display_scale(AppState* state, TerminalWindow* tw) {
    float density = window_pixel_density(tw->window);
    if (std::fabs(density - tw->display_scale) < 0.01f) return;
    tw->display_scale = density;
    load_window_font(state, tw);
    layout_panes(state, tw, true);
}

// The GPU renderer for a terminal window, in linear sRGB when `linear` (hdr
// console) or the standard colorspace otherwise.
//
// On Linux every window's renderer shares one GPU device. SDL otherwise
// makes a device -- a Vulkan instance -- per renderer, and with NVIDIA's
// driver on Wayland, destroying one window's device crashed every other
// window on its next present (in vkAcquireNextImageKHR): closing a window
// took sink down. One device for all of them doesn't, and tabs sharing a
// window will want it anyway. Made with the first window, kept until quit.
#if defined(__linux__)
static SDL_GPUDevice* g_shared_gpu = nullptr;
#endif
static SDL_Renderer* create_window_renderer(SDL_Window* window, bool linear) {
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_RENDERER_CREATE_WINDOW_POINTER, window);
    SDL_SetStringProperty(props, SDL_PROP_RENDERER_CREATE_NAME_STRING, SDL_GPU_RENDERER);
    if (linear) {
        SDL_SetNumberProperty(props, SDL_PROP_RENDERER_CREATE_OUTPUT_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB_LINEAR);
    }
#if defined(__linux__)
    if (!g_shared_gpu) {
        g_shared_gpu = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV, false, nullptr);
        if (!g_shared_gpu) std::cerr << "SDL_CreateGPUDevice Error: " << SDL_GetError() << std::endl;
    }
    if (g_shared_gpu) SDL_SetPointerProperty(props, SDL_PROP_RENDERER_CREATE_GPU_DEVICE_POINTER, g_shared_gpu);
#endif
    SDL_Renderer* renderer = SDL_CreateRendererWithProperties(props);
    SDL_DestroyProperties(props);
    return renderer;
}

// ---- tab groups (TabGroup, app_state.hpp) ------------------------------------------

// Whether `tw` is the tab its window is showing: always, where each tab is a
// window of its own.
static bool tab_is_shown(const TerminalWindow* tw) {
    return !tw->group || tw->group->shown() == tw;
}

// The tab an event for window `id` is for: the one that window is showing.
static TerminalWindow* shown_tab_for(AppState* state, SDL_WindowID id) {
    for (TerminalWindow* tw : state->windows) {
        if (tw->window && SDL_GetWindowID(tw->window) == id && tab_is_shown(tw)) return tw;
    }
    return nullptr;
}

// Shows the index-th tab of a window whose tabs share it. The tab takes the
// keyboard and the window's title, and is laid out for the window's size,
// which may have changed while another tab was showing.
static void show_tab(AppState* state, TabGroup* group, int index, bool relayout = true) {
    if (!group || group->tabs.empty()) return;
    group->selected = std::clamp(index, 0, static_cast<int>(group->tabs.size()) - 1);
    TerminalWindow* tw = group->shown();
    state->active_window = tw;
    group->title.clear();  // sync_window_title gives the window this tab's
    if (relayout) layout_panes(state, tw, true);
    set_macos_window_backdrop(tw->window, tw->backdrop == Backdrop::Frosted ? 1 : 0, tw->glass_roughness);
}

static TerminalWindow* create_terminal_window(AppState* state, SDL_Window* parent_tab_window, const config::PresetValues* preset_override = nullptr) {
    TerminalWindow* tw = new TerminalWindow();
    tw->base_font_size = preset_override ? static_cast<float>(preset_override->font_size) : state->base_font_size;
    tw->font_manager.set_line_height(preset_override ? static_cast<float>(preset_override->line_height)
                                                     : state->line_height);
    tw->font_size = tw->base_font_size;

    // Every window starts as a single-pane split tree
    tw->root = std::make_unique<PaneNode>();
    tw->root->pane = std::make_unique<Pane>();
    tw->focused = tw->root->pane.get();

    std::string video_path = state->video_path;
    std::string typeface_path = state->font_path;
    float exposure = state->exposure;
    float hue_shift_degrees = state->hue_shift;
    bool animated_typing = state->animated_typing;
    bool vibrancy_enabled = state->vibrancy_enabled;
    bool crt_mode_enabled = state->crt_mode_enabled;
    bool ligatures_enabled = state->ligatures_enabled;
    bool hdr_console_enabled = state->hdr_console_enabled;
    int scrollback_lines = state->scrollback_lines;

    tw->preset_name = preset_override ? preset_override->name : state->active_preset_name;
    if (preset_override) {
        video_path = video_path_of(*preset_override);
        typeface_path = resolve_font(preset_override->font);
        exposure = static_cast<float>(preset_override->exposure);
        hue_shift_degrees = static_cast<float>(preset_override->hue_shift);
        animated_typing = preset_override->typing_animation;
        vibrancy_enabled = preset_override->title_bar;
        crt_mode_enabled = preset_override->crt;
        ligatures_enabled = preset_override->ligatures;
        hdr_console_enabled = preset_override->hdr_text;
    }

    // A tab, where tabs share their window (TabGroup): the parent's window
    // and renderer. HDR text is per window there, since it's the renderer's
    // colorspace, so the tab takes the window's.
    std::shared_ptr<TabGroup> group;
#if defined(SINK_SHARED_TAB_WINDOWS)
    for (TerminalWindow* other : state->windows) {
        if (parent_tab_window && other->window == parent_tab_window && other->group) {
            group = other->group;
            break;
        }
    }
#endif
    const bool new_window = !group;
    if (!new_window) {
        tw->window = group->window;
        tw->renderer = group->shown()->renderer;
        hdr_console_enabled = group->shown()->hdr_console_enabled;
    } else {
        // Create Window
#if defined(_WIN32)
        // Hidden until sink's title bar is in place and, for a tab, until it's
        // been put where its group is (see the end of this function) -- shown
        // straight away it would flash a white Windows title bar, or a tab at
        // the default position. Transparent, for the clear and frosted glass
        // backgrounds: SDL then gives the window a swapchain that keeps its
        // alpha (sink's SDL patch; win_frame::bind_swapchain shows it). The
        // opaque backgrounds cover every pixel, so they look as before.
        const SDL_WindowFlags platform_flags = SDL_WINDOW_HIDDEN | SDL_WINDOW_TRANSPARENT;
#elif defined(__linux__)
        // Transparent for the glass backgrounds, as on Windows: SDL gives it
        // a swapchain with premultiplied alpha (and on X11 a 32-bit visual),
        // and the opaque backgrounds still cover every pixel.
        const SDL_WindowFlags platform_flags = SDL_WINDOW_TRANSPARENT;
#else
        const SDL_WindowFlags platform_flags = 0;
#endif
        tw->window = SDL_CreateWindow(
            "sink",
            1000, 480,
            SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | platform_flags
        );
        if (!tw->window) {
            std::cerr << "SDL_CreateWindow Error: " << SDL_GetError() << std::endl;
            delete tw;
            return nullptr;
        }
#if defined(__linux__)
        // Before the size below: on X11, taking the border away puts the
        // window back to the size it was made at.
        win_frame::install(tw->window);
#endif
        // 1000x480 is in points; on Windows and X11 SDL made it 1000x480
        // pixels. Scaled before the window is shown on Windows, so it opens
        // at the size it's meant to be.
        if (const float s = window_pixel_density(tw->window); s != 1.0f && sdl_works_in_pixels()) {
            SDL_SetWindowSize(tw->window, static_cast<int>(std::lround(1000 * s)), static_cast<int>(std::lround(480 * s)));
        }
#if defined(_WIN32)
        win_frame::install(tw->window);
#endif
    }

    tw->vibrancy_enabled = vibrancy_enabled;
    tw->crt_mode_enabled = crt_mode_enabled;
    tw->improve_contrast = preset_override ? preset_override->improve_contrast : state->improve_contrast;
    tw->minimum_contrast = preset_override ? static_cast<float>(preset_override->minimum_contrast)
                                           : state->minimum_contrast;
    tw->hdr_console_enabled = hdr_console_enabled;
    tw->fpane().lock()->set_enable_ligatures(ligatures_enabled);
    tw->fpane().lock()->set_max_scrollback(static_cast<size_t>(scrollback_lines));
    tw->color_scheme = preset_override ? scheme_for(*preset_override) : state->color_scheme;
    tw->fpane().lock()->set_color_scheme(tw->color_scheme);

    // Create Renderer. "gpu" backend (not the default per-platform driver)
    // so the video/hue-shift/CRT effects can plug custom shaders into this
    // renderer's texture draws via SDL_GPURenderState -- the classic 2D
    // renderer backends don't support that. This part is unconditional and
    // already proven stable (it's what hue-shift/CRT-shader have been
    // running on all along).
    //
    // The linear/extended-range colorspace, on the other hand, is only
    // requested when this window actually needs it (hdr console is on for
    // it): that's what lets a color value go above 1.0 and actually come
    // out brighter than SDR white instead of clamping to it, which is how
    // hdr console makes text glow. Making *every* window request it
    // unconditionally (tried first) made the GPU renderer stall on its
    // first present at startup -- a plain window with nothing to show
    // stayed blank until something else (e.g. opening Settings) forced a
    // redraw -- so it's opt-in per window instead. Toggling hdr console
    // live on an *already-open* window is handled separately, by tearing
    // this renderer down and recreating it -- see
    // recreate_renderer_for_hdr_console().
    if (new_window) {
        tw->renderer = create_window_renderer(tw->window, hdr_console_enabled);

        if (!tw->renderer) {
            std::cerr << "SDL_CreateRenderer Error: " << SDL_GetError() << std::endl;
            SDL_DestroyWindow(tw->window);
            delete tw;
            return nullptr;
        }

        SDL_SetRenderVSync(tw->renderer, 1);
        keep_linear_output_encoded(tw->renderer, tw->window);

        group = std::make_shared<TabGroup>();
        group->window = tw->window;
    }

    // Best-effort: hue shift/CRT-shader just won't be available (falls
    // back to the plain rectangle overlay) if this fails, no need to fail
    // window creation over it.
    tw->hue_shift.init(tw->renderer, hdr_console_enabled);
    tw->background_shader.init(tw->renderer, hdr_console_enabled);
    tw->hue_shift_degrees = hue_shift_degrees;
    tw->crt_shader.init(tw->renderer, hdr_console_enabled);

#if defined(__APPLE__)
    enable_macos_window_vibrancy(tw->window, tw->vibrancy_enabled);
#endif

    float scale = window_pixel_density(tw->window);
    tw->display_scale = scale;

    if (typeface_path.empty()) {
        typeface_path = "/System/Library/Fonts/SFNSMono.ttf";
    }

    float font_size_px = tw->font_size * scale;
    if (!tw->font_manager.load_font(tw->renderer, typeface_path, font_size_px, false) &&
        !tw->font_manager.load_font(tw->renderer, resolve_default_font_path(), font_size_px, false)) {
        tw->font_manager.load_font(tw->renderer, "/System/Library/Fonts/Supplemental/Courier New.ttf", font_size_px, false);
    }
    tw->font_path = typeface_path;

    tw->cell_w = (tw->font_manager.get_cell_width() / scale) + 1.0f;
    tw->cell_h = (tw->font_manager.get_cell_height() / scale) - 0.8f;

    // Settle initial grid scale dimensions
    int win_w = 0, win_h = 0;
    window_size_pts(tw->window, &win_w, &win_h);
    float top_offset_pts = get_top_offset_pts(tw);
    int cols = std::max(40, static_cast<int>((win_w - 2 * state->padding) / tw->cell_w));
    int rows = std::max(10, static_cast<int>((win_h - 2 * state->padding - top_offset_pts) / tw->cell_h));

    tw->fpane().lock()->resize(cols, rows);
    tw->fpane().lock()->clear_screen();

    // A new window or tab starts where the focused pane of the window it was
    // opened from is. Empty when there is no such pane -- the first window --
    // or when that shell never reported a directory, in which case the child
    // inherits sink's own and the existing home-directory fallback applies.
    std::string inherit_cwd;
    if (state->active_window) {
        inherit_cwd = state->active_window->fpane().lock()->get_working_directory();
    }

    // Start Pseudo-Terminal process connection
    const int cell_px_w = static_cast<int>(std::lround(tw->cell_w * tw->display_scale));
    const int cell_px_h = static_cast<int>(std::lround(tw->cell_h * tw->display_scale));
    tw->fpane().lock()->set_cell_pixel_size(cell_px_w, cell_px_h);
    if (g_threaded_parse) pane_output::attach_reader_parser(tw->fpane());
    // The shell picked from New Tab with Shell, for this one tab.
    tw->fpane().pty.set_shell(g_next_shell);
    g_next_shell = {};
    if (!tw->fpane().pty.spawn(cols, rows, inherit_cwd, cell_px_w, cell_px_h)) {
        std::cerr << "Failed to initialize PTY shell context" << std::endl;
    }
    tw->fpane().lock()->set_black_bg_is_default(tw->fpane().pty.program_name() == "powershell");
    // Titled after the shell until it titles itself (Windows; see program_name).
    if (!tw->fpane().pty.program_name().empty()) tw->shell_title = tw->fpane().pty.program_name();

    SDL_StartTextInput(tw->window);

    // The background: a video, or one of the other kinds.
    {
        config::PresetValues p = preset_override
            ? *preset_override
            : config::resolve_active(state->config.config());
        if (!preset_override) {
            // A video given on the command line overrides the preset's.
            p.background = state->video_path.empty() || backdrop_of(state->background) != Backdrop::Video
                ? state->background : state->video_path;
        }
        apply_background(state, tw, p);
    }

    tw->animated_typing = animated_typing;
    tw->exposure = exposure;
    tw->fade_state = TerminalWindow::FADE_HOLD_BLACK;
    tw->fade_opacity = 1.0f;
    tw->fpane().scroll_accumulator = 0.0f;
    tw->fpane().scroll_velocity = 0.0f;
    tw->fpane().last_wheel_time = 0;

    // Into its group: at the end of the strip, showing.
    tw->group = group;
    group->tabs.push_back(tw);
    if (!new_window) {
        show_tab(state, group.get(), static_cast<int>(group->tabs.size()) - 1, false);
    } else if (parent_tab_window) {
        // Attach as tab if a parent window is present (its own window, which
        // the platform groups: macOS's native tabs, Windows' win_frame).
        add_window_as_tab(parent_tab_window, tw->window);
    }
#if defined(SINK_OWN_TITLE_BAR)
    else {
        win_frame::show_new_window(tw->window);
    }
#endif

    // Assign the root pane its content rect (single pane = whole content
    // area); later splits re-run the layout
    tw->fpane().rect = { 0.0f, top_offset_pts,
                         static_cast<float>(win_w),
                         static_cast<float>(win_h) - top_offset_pts };

    return tw;
}

// Safely terminate and destroy a terminal window context
static void destroy_terminal_window(TerminalWindow* tw) {
    if (!tw) return;
    // Any running sinkdemo/sinksing thread still holds tw and touches
    // a pane's grid (under its lock) and pty on its own schedule. Signal it to
    // unwind and join before freeing tw, otherwise it dereferences freed
    // memory on its next iteration.
    SinkDemo::request_abort(tw);
    if (tw->demo_thread.joinable()) {
        tw->demo_thread.join();
    }
    for (Pane* pane : all_panes(tw)) {
        pane->pty.shutdown();
    }
    tw->video_engine.stop();
    tw->video_engine.close_video();
    tw->hue_shift.cleanup(); // must run before destroying the renderer it was created against
    tw->crt_shader.cleanup();
    tw->background_shader.cleanup();
    tw->user_shader.cleanup();
    release_image_background(tw);
    // Same rule for the panes' image textures. Their destructors run below as
    // part of `delete tw`, which is after the renderer is gone -- they would
    // otherwise be destroying textures against a dead device.
    for (Pane* pane : all_panes(tw)) {
        pane->lock()->images().release_textures();
    }
    // Out of its window's group. The tab after it shows in its place (the
    // one before, if it was last); the window and renderer go with the last.
    bool last_tab = true;
    if (TabGroup* group = tw->group.get()) {
        auto& tabs = group->tabs;
        const auto it = std::find(tabs.begin(), tabs.end(), tw);
        if (it != tabs.end()) {
            const int index = static_cast<int>(it - tabs.begin());
            tabs.erase(it);
            if (index < group->selected) --group->selected;
            group->selected = std::clamp(group->selected, 0, std::max(0, static_cast<int>(tabs.size()) - 1));
        }
        last_tab = tabs.empty();
    }
#if defined(SINK_OWN_TITLE_BAR)
    tw->title_font.cleanup();
    if (last_tab) win_frame::unbind_swapchain(tw->window);  // before the device it holds goes
#endif
    if (last_tab && tw->renderer) {
        SDL_DestroyRenderer(tw->renderer);
    }
    if (last_tab && tw->window) {
        SDL_DestroyWindow(tw->window);
    }
    delete tw;
}

// Closes one tab (a window, where it's its window's only tab). True when it
// was the last of all, and sink should quit.
static bool close_terminal_window(AppState* state, TerminalWindow* tw) {
    if (!tw) return state->windows.empty();
    auto it = std::find(state->windows.begin(), state->windows.end(), tw);
    if (it != state->windows.end()) state->windows.erase(it);
    const std::shared_ptr<TabGroup> group = tw->group;
    destroy_terminal_window(tw);
    if (state->windows.empty()) return true;
    if (group && !group->tabs.empty()) {
        show_tab(state, group.get(), group->selected);
    } else {
        state->active_window = state->windows[0];
    }
    return false;
}

// ---- Split-pane management -------------------------------------------------

static constexpr float kPaneGutterPts = 1.0f; // divider line thickness

// Recursively assigns pane rects for `node` within `rect` (window points).
// With `apply_grids` set it also applies the resulting grid/PTY geometry to
// each leaf; without it only the rects move -- used mid-divider-drag so the
// expensive (and shell-visible: reflow + SIGWINCH) part runs debounced
// instead of once per mouse-motion event, which corrupts the shell's
// in-flight prompt redraw (the same pathology the window-resize debounce
// exists to avoid).
static void layout_pane_node(AppState* state, TerminalWindow* tw, PaneNode* node, SDL_FRect rect, bool apply_grids) {
    node->rect = rect;
    if (node->is_leaf()) {
        Pane* pane = node->pane.get();
        pane->rect = rect;
        if (!apply_grids) return;
        int cols = std::max(20, static_cast<int>((rect.w - 2 * state->padding) / tw->cell_w));
        int rows = std::max(5, static_cast<int>((rect.h - 2 * state->padding) / tw->cell_h));
        // cell_w/cell_h are in points; the pty and the geometry reports both
        // want real pixels, so scale back up.
        int cell_px_w = static_cast<int>(std::lround(tw->cell_w * tw->display_scale));
        int cell_px_h = static_cast<int>(std::lround(tw->cell_h * tw->display_scale));
        const bool cell_size_changed = cell_px_w != pane->lock()->get_cell_pixel_width() ||
                                       cell_px_h != pane->lock()->get_cell_pixel_height();
        pane->lock()->set_cell_pixel_size(cell_px_w, cell_px_h);

        // How many cells the display this window is on would hold, for the
        // XTWINOPS screen-size report. Display bounds come back in the same
        // points cell_w/cell_h are in, so no scaling is involved. A program
        // asking wants to know how large it could grow, so this is the whole
        // display rather than the usable area -- and it is the display the
        // window is actually on, not the primary one.
        SDL_Rect display_bounds;
        if (tw->cell_w > 0.0f && tw->cell_h > 0.0f &&
            SDL_GetDisplayBounds(SDL_GetDisplayForWindow(tw->window), &display_bounds)) {
            pane->lock()->set_screen_size_chars(
                static_cast<int>(display_bounds.w / tw->cell_w),
                static_cast<int>(display_bounds.h / tw->cell_h));
        }
        if (cols != pane->lock()->get_cols() || rows != pane->lock()->get_rows()) {
            auto grid_lock = pane->lock();
            // While the shell is editing a line, it is told about the new
            // size only once the size stops changing. It redraws by climbing
            // the height its line had at the size it last drew, which the
            // grid's reflow preserves (see TerminalGrid::resize) -- but a
            // drag delivers a size a frame, and a shell answering one of
            // them after the grid has moved on to the next draws for a width
            // the screen no longer has. Its idea of the line's height then
            // disagrees with the screen, and the next redraw climbs into the
            // output above and clears it. Full-screen apps and running
            // commands repaint from scratch and get every size at once.
            int start_row = 0, start_col = 0;
            bool at_command_line = pane->lock()->input_start(start_row, start_col);
            pane->lock()->resize(cols, rows);
            if (at_command_line) {
                pane->pty_resize_pending = true;
                pane->pending_pty_cols = cols;
                pane->pending_pty_rows = rows;
                pane->pending_pty_px_w = cell_px_w;
                pane->pending_pty_px_h = cell_px_h;
                pane->pending_pty_since = SDL_GetTicks();
            } else {
                pane->pty_resize_pending = false;
                pane->pty.resize_pty(cols, rows, cell_px_w, cell_px_h);
            }
        } else if (cell_size_changed && !pane->pty_resize_pending) {
            // Same rows and columns, different cells (another font, a
            // display with another scale): the shell needn't redraw, but
            // programs sizing pictures need the new pixel size.
            pane->pty.resize_pty(cols, rows, cell_px_w, cell_px_h);
        }
        return;
    }
    if (node->vertical) {
        float aw = std::floor((rect.w - kPaneGutterPts) * node->ratio);
        layout_pane_node(state, tw, node->a.get(), { rect.x, rect.y, aw, rect.h }, apply_grids);
        layout_pane_node(state, tw, node->b.get(),
                         { rect.x + aw + kPaneGutterPts, rect.y,
                           rect.w - aw - kPaneGutterPts, rect.h }, apply_grids);
    } else {
        float ah = std::floor((rect.h - kPaneGutterPts) * node->ratio);
        layout_pane_node(state, tw, node->a.get(), { rect.x, rect.y, rect.w, ah }, apply_grids);
        layout_pane_node(state, tw, node->b.get(),
                         { rect.x, rect.y + ah + kPaneGutterPts,
                           rect.w, rect.h - ah - kPaneGutterPts }, apply_grids);
    }
}

static PaneNode* find_leaf(PaneNode* node, Pane* pane);

static void layout_panes(AppState* state, TerminalWindow* tw, bool apply_grids = true) {
    int w = 0, h = 0;
    window_size_pts(tw->window, &w, &h);
    float top = get_top_offset_pts(tw);
    SDL_FRect whole = { 0.0f, top, static_cast<float>(w), static_cast<float>(h) - top };
    PaneNode* zoomed_leaf = tw->zoomed ? find_leaf(tw->root.get(), tw->zoomed) : nullptr;
    if (tw->zoomed && !zoomed_leaf) tw->zoomed = nullptr; // closed out from under the zoom
    layout_pane_node(state, tw, zoomed_leaf ? zoomed_leaf : tw->root.get(), whole, apply_grids);
}

// Whether a pane is on screen: all of them, unless one is zoomed.
static bool pane_visible(const TerminalWindow* tw, const Pane* pane) {
    return !tw->zoomed || tw->zoomed == pane;
}

static Pane* pane_at(TerminalWindow* tw, float x, float y) {
    for (Pane* pane : all_panes(tw)) {
        if (!pane_visible(tw, pane)) continue;
        if (x >= pane->rect.x && x < pane->rect.x + pane->rect.w &&
            y >= pane->rect.y && y < pane->rect.y + pane->rect.h) {
            return pane;
        }
    }
    return tw->focused;
}

static PaneNode* find_leaf(PaneNode* node, Pane* pane) {
    if (!node) return nullptr;
    if (node->is_leaf()) return node->pane.get() == pane ? node : nullptr;
    if (PaneNode* found = find_leaf(node->a.get(), pane)) return found;
    return find_leaf(node->b.get(), pane);
}

static PaneNode* find_parent(PaneNode* node, PaneNode* child) {
    if (!node || node->is_leaf()) return nullptr;
    if (node->a.get() == child || node->b.get() == child) return node;
    if (PaneNode* found = find_parent(node->a.get(), child)) return found;
    return find_parent(node->b.get(), child);
}

// Splits the focused pane in two; the new pane spawns its own shell and
// takes focus (matching iTerm2/Ghostty).
static void split_focused_pane(AppState* state, TerminalWindow* tw, bool vertical) {
    tw->zoomed = nullptr;
    PaneNode* leaf = find_leaf(tw->root.get(), tw->focused);
    if (!leaf) return;

    // Start the new shell where the one being split is, if that shell
    // reported it (OSC 7). Splitting a pane to run something alongside what
    // is already there is the case this exists for.
    std::string inherit_cwd = leaf->pane->lock()->get_working_directory();

    auto new_pane = std::make_unique<Pane>();
    new_pane->lock()->set_enable_ligatures(state->ligatures_enabled);
    new_pane->lock()->set_max_scrollback(static_cast<size_t>(state->scrollback_lines));
    new_pane->lock()->set_color_scheme(tw->color_scheme);

    // Seed the new grid/PTY at roughly half the old pane; layout_panes
    // recomputes the exact geometry right after
    int cols = std::max(20, vertical ? leaf->pane->lock()->get_cols() / 2
                                     : leaf->pane->lock()->get_cols());
    int rows = std::max(5, vertical ? leaf->pane->lock()->get_rows()
                                    : leaf->pane->lock()->get_rows() / 2);
    new_pane->lock()->resize(cols, rows);
    new_pane->lock()->clear_screen();
    const int cell_px_w = static_cast<int>(std::lround(tw->cell_w * tw->display_scale));
    const int cell_px_h = static_cast<int>(std::lround(tw->cell_h * tw->display_scale));
    new_pane->lock()->set_cell_pixel_size(cell_px_w, cell_px_h);
    if (g_threaded_parse) pane_output::attach_reader_parser(*new_pane);
    // A split runs the shell of the pane it splits: splitting a WSL tab
    // gives more WSL, not the default shell.
    new_pane->pty.set_shell(leaf->pane->pty.shell_choice());
    if (!new_pane->pty.spawn(cols, rows, inherit_cwd, cell_px_w, cell_px_h)) {
        std::cerr << "split: failed to spawn PTY for new pane" << std::endl;
        return;
    }
    new_pane->lock()->set_black_bg_is_default(new_pane->pty.program_name() == "powershell");

    leaf->a = std::make_unique<PaneNode>();
    leaf->a->pane = std::move(leaf->pane);
    leaf->b = std::make_unique<PaneNode>();
    leaf->b->pane = std::move(new_pane);
    leaf->vertical = vertical;
    leaf->ratio = 0.5f;

    tw->focused = leaf->b->pane.get();
    layout_panes(state, tw);
}

// Closes the focused pane, promoting its sibling subtree. Returns false if
// this is the window's last pane (caller should close the window instead).
static bool close_focused_pane(AppState* state, TerminalWindow* tw) {
    if (tw->root->is_leaf()) return false;
    tw->zoomed = nullptr;

    PaneNode* leaf = find_leaf(tw->root.get(), tw->focused);
    if (!leaf) return false;
    PaneNode* parent = find_parent(tw->root.get(), leaf);
    if (!parent) return false;

    // A demo streaming into this pane holds pointers into it; unwind first
    if (tw->demo_pane == tw->focused && tw->demo_running.load()) {
        SinkDemo::request_abort(tw);
        if (tw->demo_thread.joinable()) tw->demo_thread.join();
        tw->demo_abort.store(false); // abort is sticky per-launch, not per-window
    }
    if (tw->demo_pane == tw->focused) tw->demo_pane = nullptr;

    tw->focused->pty.shutdown();

    // Promote the sibling subtree into the parent slot
    std::unique_ptr<PaneNode> sibling =
        (parent->a.get() == leaf) ? std::move(parent->b) : std::move(parent->a);
    parent->pane = std::move(sibling->pane);
    parent->vertical = sibling->vertical;
    parent->ratio = sibling->ratio;
    parent->a = std::move(sibling->a);
    parent->b = std::move(sibling->b);

    std::vector<Pane*> remaining = all_panes(tw);
    tw->focused = remaining.empty() ? nullptr : remaining.front();
    tw->dragging_divider = nullptr; // tree just changed under any active drag
    layout_panes(state, tw);
    return true;
}

// Returns the gutter rect of an internal node's divider, inflated by a few
// points on each side so it's actually grabbable at 1pt visual thickness.
static SDL_FRect divider_grab_rect(const PaneNode* node) {
    const float grab = 3.0f;
    if (node->vertical) {
        float aw = std::floor((node->rect.w - kPaneGutterPts) * node->ratio);
        return { node->rect.x + aw - grab, node->rect.y,
                 kPaneGutterPts + 2 * grab, node->rect.h };
    }
    float ah = std::floor((node->rect.h - kPaneGutterPts) * node->ratio);
    return { node->rect.x, node->rect.y + ah - grab,
             node->rect.w, kPaneGutterPts + 2 * grab };
}

// Finds the internal node whose (inflated) divider gutter contains (x, y).
static PaneNode* divider_at(PaneNode* node, float x, float y) {
    if (!node || node->is_leaf()) return nullptr;
    SDL_FRect g = divider_grab_rect(node);
    if (x >= g.x && x < g.x + g.w && y >= g.y && y < g.y + g.h) {
        return node;
    }
    if (PaneNode* found = divider_at(node->a.get(), x, y)) return found;
    return divider_at(node->b.get(), x, y);
}

// Directional focus move: nearest pane center strictly in the requested
// direction from the focused pane's center.
static void focus_pane_directional(TerminalWindow* tw, int dx, int dy) {
    Pane* from = tw->focused;
    float fcx = from->rect.x + from->rect.w / 2.0f;
    float fcy = from->rect.y + from->rect.h / 2.0f;
    Pane* best = nullptr;
    float best_dist = 0.0f;
    for (Pane* pane : all_panes(tw)) {
        if (pane == from) continue;
        float cx = pane->rect.x + pane->rect.w / 2.0f;
        float cy = pane->rect.y + pane->rect.h / 2.0f;
        if ((dx < 0 && cx >= fcx) || (dx > 0 && cx <= fcx) ||
            (dy < 0 && cy >= fcy) || (dy > 0 && cy <= fcy)) {
            continue;
        }
        float dist = (cx - fcx) * (cx - fcx) + (cy - fcy) * (cy - fcy);
        if (!best || dist < best_dist) {
            best = pane;
            best_dist = dist;
        }
    }
    if (best) tw->focused = best;
}

// Puts a zoomed pane back among the others.
static void unzoom_pane(AppState* state, TerminalWindow* tw) {
    if (!tw->zoomed) return;
    tw->zoomed = nullptr;
    layout_panes(state, tw);
}

// ⇧⌘↩: the focused pane fills the window, or goes back to its place. A
// window with one pane has nothing to zoom.
static void toggle_zoom_pane(AppState* state, TerminalWindow* tw) {
    if (tw->zoomed) {
        unzoom_pane(state, tw);
    } else if (!tw->root->is_leaf()) {
        tw->zoomed = tw->focused;
        layout_panes(state, tw);
    }
}

// ⌘] and ⌘[: focus the next or previous pane in reading order (the split
// tree's order), wrapping at either end.
static void cycle_pane_focus(AppState* state, TerminalWindow* tw, int step) {
    unzoom_pane(state, tw);
    std::vector<Pane*> panes = all_panes(tw);
    if (panes.size() < 2) return;
    auto it = std::find(panes.begin(), panes.end(), tw->focused);
    int at = (it == panes.end()) ? 0 : static_cast<int>(it - panes.begin());
    int n = static_cast<int>(panes.size());
    tw->focused = panes[((at + step) % n + n) % n];
}

// View > Bigger, Smaller, Default Size. Steps a point at a time, within
// sizes that still make sense, and reflows the window's panes to match.
static constexpr float kMinFontSize = 6.0f;
static constexpr float kMaxFontSize = 72.0f;
static void set_window_font_size(AppState* state, TerminalWindow* tw, float size) {
    size = std::clamp(size, kMinFontSize, kMaxFontSize);
    if (size == tw->font_size) return;
    tw->font_size = size;
    load_window_font(state, tw);
    layout_panes(state, tw);
}

// ⌘K: clear the focused pane's screen and scrollback. At a shell prompt, the
// shell is then sent ^L, which redraws the prompt -- and whatever had been
// typed -- at the top; with a command running nothing is sent, since ^L would
// be input to the command. A full-screen program's screen is its own to
// clear, so on the alternate screen this does nothing.
//
// The prompt's rows are left where they are rather than cleared with the
// rest. zsh and bash clear the screen and draw the prompt again, so it makes
// no difference to them; PowerShell on Windows only scrolls the prompt to
// the top, taking it to be there already, and ConPTY passes on only that, so
// a cleared prompt stayed blank.
static void clear_screen_and_scrollback(TerminalWindow* tw) {
    Pane& pane = tw->fpane();
    bool at_prompt = false;
    {
        auto grid_lock = pane.lock();
        if (pane.lock()->is_alt_screen_active()) return;
        int row = 0, col = 0;
        auto& g = grid_lock;
        at_prompt = g->input_start(row, col);
        if (at_prompt && row >= 0) {
            // From the row the prompt began on (OSC 133;A), when it's over
            // several, to the cursor's.
            int first = row;
            while (first > 0 && row - first < 8 && !g->is_prompt_row(first)) --first;
            if (!g->is_prompt_row(first)) first = row;
            g->clear_screen_except(first, std::max(row, g->get_cursor_row()));
        } else {
            g->clear_screen();
        }
        g->clear_scrollback();
    }
    if (at_prompt) {
        const char form_feed = '\x0c';
        pane.pty.write_to_pty(&form_feed, 1);
    }
}

// Draws divider lines in the gutters between panes (in pixels).
static void render_pane_dividers(TerminalWindow* tw, PaneNode* node, float scale) {
    if (!node || node->is_leaf()) return;
    // The gutter sits between child a's far edge and child b's near edge;
    // derive it from the first pane of each subtree along the split axis.
    std::vector<Pane*> a_panes, b_panes;
    collect_panes(node->a.get(), a_panes);
    collect_panes(node->b.get(), b_panes);
    if (!a_panes.empty() && !b_panes.empty()) {
        SDL_FRect gutter;
        if (node->vertical) {
            float gx = b_panes.front()->rect.x - kPaneGutterPts;
            gutter = { gx, a_panes.front()->rect.y, kPaneGutterPts,
                       a_panes.front()->rect.h };
        } else {
            float gy = b_panes.front()->rect.y - kPaneGutterPts;
            gutter = { a_panes.front()->rect.x, gy,
                       a_panes.front()->rect.w, kPaneGutterPts };
        }
        SDL_FRect px = { gutter.x * scale, gutter.y * scale,
                         gutter.w * scale, gutter.h * scale };
        SDL_SetRenderDrawBlendMode(tw->renderer, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(tw->renderer, 255, 255, 255, 48);
        SDL_RenderFillRect(tw->renderer, &px);
    }
    render_pane_dividers(tw, node->a.get(), scale);
    render_pane_dividers(tw, node->b.get(), scale);
}

// Tears down `tw`'s renderer and everything built against it (font glyph
// atlas, video texture/decode, hue-shift/CRT-shader GPU shader state --
// all invalid once their owning renderer/GPU device is gone), then
// recreates all of it against a fresh renderer with `want_linear_colorspace`.
// A renderer's output colorspace can't be changed after creation, so this
// is what makes toggling "hdr console" live on an *already-open* window
// possible at all -- see the colorspace comment in create_terminal_window.
//
// The video background has no partial-rebind API (open_video() creates its
// FFmpeg decode context and its SDL_Texture together), so it's closed and
// reopened from the same path/position-0 rather than migrated -- a brief
// restart to frame 0, traded for the toggle actually being live.
// What release_window_renderer() takes down that rebuild_window_renderer()
// brings back.
struct RendererRestore {
    bool had_video = false;
    std::string video_path;
};

// Everything one tab made against its renderer goes (the renderer stays):
// release_window_renderer's first half, and all of it for a tab whose window's
// renderer is going but is shared with other tabs.
static RendererRestore release_tab_gpu(AppState* state, TerminalWindow* tw) {
    RendererRestore restore;
    restore.had_video = tw->has_video;
    restore.video_path = tw->video_path.empty() ? state->video_path : tw->video_path;

    // Order matters: everything that owns a texture/shader-state against
    // the current renderer must be torn down *before* that renderer is
    // destroyed, or they're left holding pointers into a dead GPU device.
    tw->video_engine.close_video(); // also stops decode; see close_video()
    tw->has_video = false;
    tw->hue_shift.cleanup();
    tw->crt_shader.cleanup();
    tw->background_shader.cleanup();
    tw->user_shader.cleanup();
    release_image_background(tw);
    if (tw->measure_texture) SDL_DestroyTexture(tw->measure_texture);
    tw->measure_texture = nullptr;
    tw->font_manager.cleanup();
#if defined(SINK_OWN_TITLE_BAR)
    tw->title_font.cleanup();  // reloaded against the new renderer by render_title_bar
    tw->title_font_renderer = nullptr;
#endif
    // Inline images hold textures too. Only the textures go: the decoded
    // pixels stay, so every image re-uploads against the new renderer the
    // next time it is drawn and nothing on screen is lost to the toggle.
    for (Pane* pane : all_panes(tw)) {
        pane->lock()->images().release_textures();
    }
    return restore;
}

// The window's renderer goes (after release_tab_gpu for every tab using it).
static void destroy_window_renderer(TerminalWindow* tw) {
#if defined(SINK_OWN_TITLE_BAR)
    // The composition visual holds the old swapchain and, through it, the
    // old Direct3D device: it goes first (win_frame::unbind_swapchain).
    win_frame::unbind_swapchain(tw->window);
#endif
    if (tw->renderer) {
        SDL_DestroyRenderer(tw->renderer);
        tw->renderer = nullptr;
    }
}

// The first half of recreate_renderer_for_hdr_console(): the renderer and
// everything made against it go; the window is left without one. For a
// window with one tab (see recreate_renderer_for_hdr_console for more).
static RendererRestore release_window_renderer(AppState* state, TerminalWindow* tw) {
    const RendererRestore restore = release_tab_gpu(state, tw);
    destroy_window_renderer(tw);
    return restore;
}

static void rebuild_tab_gpu(AppState* state, TerminalWindow* tw, bool want_linear_colorspace,
                            const RendererRestore& restore);

// The second half: a new renderer for the window, with everything on it.
static bool rebuild_window_renderer(AppState* state, TerminalWindow* tw, bool want_linear_colorspace,
                                    const RendererRestore& restore) {
    bool degraded = false; // set if the requested colorspace had to be dropped

    tw->renderer = create_window_renderer(tw->window, want_linear_colorspace);

    // Returning here with tw->renderer left null would be fatal in a way
    // that doesn't look fatal: every SDL_Render* call in the frame loop
    // silently no-ops on a null renderer, so the app keeps running, keeps
    // reading the shell, and keeps handling input behind a window that
    // never draws again. The extended-colorspace renderer is the one that
    // can plausibly fail (see create_terminal_window's colorspace
    // comment), so fall back to the plain one and report the toggle as
    // failed rather than leave the window unable to present at all.
    if (!tw->renderer && want_linear_colorspace) {
        std::cerr << "recreate_renderer_for_hdr_console: extended-colorspace SDL_CreateRenderer failed: "
                  << SDL_GetError() << " -- falling back to the standard colorspace (hdr console off)" << std::endl;
        want_linear_colorspace = false;
        tw->hdr_console_enabled = false;
        degraded = true;
        tw->renderer = create_window_renderer(tw->window, false);
    }

    if (!tw->renderer) {
        std::cerr << "recreate_renderer_for_hdr_console: SDL_CreateRenderer failed: " << SDL_GetError() << std::endl;
        return false;
    }

    SDL_SetRenderVSync(tw->renderer, 1);
    keep_linear_output_encoded(tw->renderer, tw->window);
    rebuild_tab_gpu(state, tw, want_linear_colorspace, restore);

    // False if the fallback above had to drop the requested colorspace --
    // the window is drawable, but hdr console is not actually on.
    return !degraded;
}

// What release_tab_gpu let go of, made again against the tab's (new)
// renderer.
static void rebuild_tab_gpu(AppState* state, TerminalWindow* tw, bool want_linear_colorspace,
                            const RendererRestore& restore) {
    const bool had_video = restore.had_video;
    const std::string& video_path_to_reopen = restore.video_path;
    tw->hue_shift.init(tw->renderer, want_linear_colorspace);
    tw->background_shader.init(tw->renderer, want_linear_colorspace);
    tw->crt_shader.init(tw->renderer, want_linear_colorspace);
    if (tw->backdrop == Backdrop::Shader && !tw->user_shader.path().empty()) {
        tw->user_shader.load(tw->renderer, tw->user_shader.path(), want_linear_colorspace);
    }
    if (tw->backdrop == Backdrop::Image) load_image_background(tw, state->image_file);

    float font_size_px = tw->font_size * tw->display_scale;
    const std::string& font = tw->font_path.empty() ? state->font_path : tw->font_path;
    if (!tw->font_manager.load_font(tw->renderer, font, font_size_px, false)) {
        tw->font_manager.load_font(tw->renderer, "/System/Library/Fonts/Supplemental/Courier New.ttf", font_size_px, false);
    }
    tw->cell_w = (tw->font_manager.get_cell_width() / tw->display_scale) + 1.0f;
    tw->cell_h = (tw->font_manager.get_cell_height() / tw->display_scale) - 0.8f;

    if (had_video && !video_path_to_reopen.empty() && video_path_to_reopen != "None") {
        if (tw->video_engine.open_video(tw->renderer, video_path_to_reopen)) {
            tw->video_engine.start();
            tw->has_video = true;
            tw->fade_state = TerminalWindow::FADE_HOLD_BLACK;
            tw->fade_opacity = 1.0f;
        }
    }

#if defined(__APPLE__)
    enable_macos_window_vibrancy(tw->window, tw->vibrancy_enabled);
#endif
}

// Where tabs share a window, its renderer is all of theirs: every tab lets go
// of it, one new one is made, and every tab is set up on it again, with the
// same HDR text setting (it's the renderer's colorspace, so per window).
static bool recreate_renderer_for_hdr_console(AppState* state, TerminalWindow* tw, bool want_linear_colorspace) {
    const std::vector<TerminalWindow*> tabs =
        tw->group && !tw->group->tabs.empty() ? tw->group->tabs : std::vector<TerminalWindow*>{ tw };
    std::vector<RendererRestore> restores;
    for (TerminalWindow* t : tabs) restores.push_back(release_tab_gpu(state, t));
    destroy_window_renderer(tabs[0]);
    for (TerminalWindow* t : tabs) t->renderer = nullptr;

    tabs[0]->hdr_console_enabled = want_linear_colorspace;
    const bool applied = rebuild_window_renderer(state, tabs[0], want_linear_colorspace, restores[0]);
    if (!tabs[0]->renderer) return false;
    for (size_t i = 1; i < tabs.size(); ++i) {
        tabs[i]->renderer = tabs[0]->renderer;
        tabs[i]->hdr_console_enabled = tabs[0]->hdr_console_enabled;  // off, if it had to fall back
        rebuild_tab_gpu(state, tabs[i], tabs[0]->hdr_console_enabled, restores[i]);
    }
    return applied;
}

#if defined(_WIN32)
// Whether Direct3D has removed the device under this renderer: the driver
// reset the GPU (Windows does after a hang, a driver update, a crash in
// another app), or it went away. SDL's GPU backend doesn't recover from
// that, and drawing on regardless crashed or hung sink.
static bool gpu_device_removed(SDL_Renderer* renderer) {
    SDL_GPUDevice* gpu = renderer ? SDL_GetGPURendererDevice(renderer) : nullptr;
    if (!gpu) return false;
    auto* device = static_cast<ID3D12Device*>(
        SDL_GetPointerProperty(SDL_GetGPUDeviceProperties(gpu), "SDL.gpu.device.d3d12.device", nullptr));
    return device && device->GetDeviceRemovedReason() != S_OK;
}

// Each frame, before drawing: after a GPU reset, every window gets a new
// renderer (and video, shaders, fonts), as the hdr console toggle does.
// They all let go of the old device before any makes a new one, since
// Direct3D gives back the same removed device while anything still holds
// it. A window left without one (the GPU not back yet) tries again a second
// later.
static void recover_from_gpu_reset(AppState* state) {
    static Uint64 retry_at = 0;
    bool lost = false, missing = false;
    for (TerminalWindow* tw : state->windows) {
        if (!tw->renderer) missing = true;
        else if (gpu_device_removed(tw->renderer)) lost = true;
    }
    if (!lost && !(missing && SDL_GetTicks() >= retry_at)) return;
    if (lost) std::cerr << "GPU device removed (a driver reset?): making new renderers" << std::endl;

    std::vector<RendererRestore> restores;
    restores.reserve(state->windows.size());
    for (TerminalWindow* tw : state->windows) {
        // A window still without a renderer keeps what it had to bring back.
        restores.push_back(tw->renderer ? release_window_renderer(state, tw)
                                        : RendererRestore{ tw->restore_video, tw->restore_video_path });
    }
    for (size_t i = 0; i < state->windows.size(); ++i) {
        TerminalWindow* tw = state->windows[i];
        rebuild_window_renderer(state, tw, tw->hdr_console_enabled, restores[i]);
        tw->restore_video = !tw->renderer && restores[i].had_video;
        tw->restore_video_path = tw->renderer ? std::string() : restores[i].video_path;
    }
    retry_at = SDL_GetTicks() + 1000;
}
#endif

// Gives one window a preset's look. The video and font are reopened only
// when they change: a live reload that touched exposure shouldn't restart
// the video or relayout the panes.
static void apply_preset_to_window(AppState* state, TerminalWindow* tw, const config::PresetValues& p) {
    tw->preset_name = p.name;
    const std::string font = resolve_font(p.font);

    tw->color_scheme = scheme_for(p);
    apply_background(state, tw, p);

    // A changed font_size is the new base for this window, replacing any
    // View > Bigger/Smaller.
    const bool size_changed = tw->base_font_size != static_cast<float>(p.font_size);
    if (size_changed) tw->base_font_size = tw->font_size = static_cast<float>(p.font_size);
    const bool spacing_changed = tw->font_manager.line_height() != static_cast<float>(p.line_height);
    tw->font_manager.set_line_height(static_cast<float>(p.line_height));
    if (tw->font_path != font || size_changed || spacing_changed) {
        tw->font_path = font;
        if (tw->font_manager.load_font(tw->renderer, font, tw->font_size * tw->display_scale, false)) {
            tw->cell_w = (tw->font_manager.get_cell_width() / tw->display_scale) + 1.0f;
            tw->cell_h = (tw->font_manager.get_cell_height() / tw->display_scale) - 0.8f;
            layout_panes(state, tw);
        }
    }

    tw->exposure = static_cast<float>(p.exposure);
    tw->hue_shift_degrees = static_cast<float>(p.hue_shift);
    tw->animated_typing = p.typing_animation;
    tw->vibrancy_enabled = p.title_bar;
    tw->crt_mode_enabled = p.crt;
    tw->improve_contrast = p.improve_contrast;
    tw->minimum_contrast = static_cast<float>(p.minimum_contrast);
    for (Pane* pane : all_panes(tw)) {
        pane->lock()->set_enable_ligatures(p.ligatures);
        pane->lock()->set_max_scrollback(static_cast<size_t>(state->scrollback_lines));
        pane->lock()->set_color_scheme(tw->color_scheme);
    }
    if (tw->hdr_console_enabled != p.hdr_text) {
        tw->hdr_console_enabled = p.hdr_text;
        // This window's renderer colorspace no longer matches -- rebuild it
        // (which also reopens its video and font, against the new renderer).
        recreate_renderer_for_hdr_console(state, tw, tw->hdr_console_enabled);
    }
#if defined(__APPLE__)
    enable_macos_window_vibrancy(tw->window, p.title_bar);
#endif
}

// Switching presets in Settings: the preset becomes the active one and every
// window takes it on, as before.
static void apply_preset_to_state_and_windows(AppState* state, const config::PresetValues& p) {
    set_state_from_preset(state, p);
    for (auto* tw : state->windows) apply_preset_to_window(state, tw, p);
}

// The color and gradient as Settings' swatches show them: what's drawn,
// whether from the preset or the theme.
static void push_look_to_settings(AppState* state) {
    const config::PresetValues p = config::resolve_active(state->config.config());
    state->settings_ui.set_color_background(state->color_scheme.background, !state->background_color.empty());
    state->settings_ui.set_text_color(state->color_scheme.foreground, !state->text_color.empty());
    state->settings_ui.set_gradient(gradient_stops(p, state->color_scheme),
                                    static_cast<int>(std::lround(state->gradient_angle)));
}

// After a color or gradient change from Settings (already saved by
// save_config): every window's colors and background, as the active preset
// now has them, and the swatches.
static void apply_look_from_config(AppState* state) {
    const config::PresetValues p = config::resolve_active(state->config.config());
    state->color_scheme = scheme_for(p);
    for (auto* tw : state->windows) {
        tw->color_scheme = state->color_scheme;
        for (Pane* pane : all_panes(tw)) pane->lock()->set_color_scheme(tw->color_scheme);
        apply_background(state, tw, p);
    }
    push_look_to_settings(state);
}

// The gradient's stops as Settings last showed them, as hex: what an edit to
// one starts from, so the theme's stops become the preset's own when one is
// first changed.
static config::StringList current_gradient_hex(AppState* state) {
    const config::PresetValues p = config::resolve_active(state->config.config());
    config::StringList out;
    for (const SDL_FColor& c : gradient_stops(p, state->color_scheme)) out.push_back(hex_of(c));
    return out;
}

// Pushes the current preset list/selection into the (already-open) settings
// window so its preset row and dropdown reflect what's on disk.
static void refresh_settings_ui_presets(AppState* state) {
    state->settings_ui.set_preset_names(config::preset_names(state->config.config()));
    std::vector<std::string> builtins;
    for (const config::BuiltinPreset& b : config::builtin_presets()) builtins.push_back(b.name);
    state->settings_ui.set_builtin_presets(builtins);
    // Presets only an included file has: Settings can change them (into
    // sink.toml) but not rename or delete them.
    std::vector<std::string> included;
    for (const std::string& name : config::preset_names(state->config.config())) {
        if (!config::is_builtin(name) && !state->config.can_rename_or_delete(name)) included.push_back(name);
    }
    state->settings_ui.set_included_presets(included);
    state->settings_ui.set_active_preset(state->active_preset_name);
    state->settings_ui.set_preset_edited(!state->config.config().edits.empty());
}

// Re-syncs every settings-window control from AppState, used after a preset
// switch, new, save or delete replaces the live settings wholesale.
static void sync_settings_ui_from_state(AppState* state) {
    state->settings_ui.set_paths(background_display(state), state->font_path);
    state->settings_ui.set_shader_file(state->shader_file);
    state->settings_ui.set_image_file(state->image_file);
    state->settings_ui.set_video_file(state->video_file);
    state->settings_ui.set_background_fit(state->background_fit);
    state->settings_ui.set_glass_roughness(state->glass_roughness);
    state->settings_ui.set_animated_typing(state->animated_typing);
    state->settings_ui.set_exposure(state->exposure);
    state->settings_ui.set_hue_shift(state->hue_shift);
    state->settings_ui.set_vibrancy_enabled(state->vibrancy_enabled);
    state->settings_ui.set_crt_effect_enabled(state->crt_mode_enabled);
    state->settings_ui.set_ligatures_enabled(state->ligatures_enabled);
    state->settings_ui.set_improve_contrast(state->improve_contrast);
    state->settings_ui.set_minimum_contrast(state->minimum_contrast);
    state->settings_ui.set_hdr_console_enabled(state->hdr_console_enabled);
    state->settings_ui.set_themes(themes::names(), state->theme_name);
    state->settings_ui.set_shell_integration_enabled(config::global_bool(state->config.config(), "shell.integration"));
    push_look_to_settings(state);
    refresh_settings_ui_presets(state);
}

// One line in Settings about sink.toml: a syntax error (which also stops
// saving), else the first warning, else a note that it had to be rewritten.
static void update_config_notice(AppState* state) {
    const ConfigStore& store = state->config;
    auto clean = [](std::string text) {
        for (char& ch : text) {
            if (static_cast<unsigned char>(ch) < 0x20) ch = ' ';
        }
        return text;
    };
    std::string notice;
    if (const auto& err = store.error()) {
        notice = "sink.toml line " + std::to_string(err->line) + ": " + clean(err->message) +
                 " -- changes won't be saved until it's fixed";
    } else if (const std::string font = config::resolve_active(store.config()).font;
               !config::is_path(font) && !is_bundled_font_name(font) && !FontManager::can_open(font)) {
        notice = "font \"" + font + "\" isn't installed; using Monaspace Neon";
    } else if (const TerminalWindow* tw = state->active_window;
               tw && tw->backdrop == Backdrop::Shader && !tw->user_shader.error().empty()) {
        notice = clean(tw->user_shader.error());
    } else if (const TerminalWindow* tw = state->active_window;
               tw && tw->backdrop == Backdrop::Image && !tw->image_error.empty()) {
        notice = clean(tw->image_error);
    } else if (const auto& warnings = store.config().warnings; !warnings.empty()) {
        const config::Diagnostic& w = warnings.front();
        const std::string file = w.file.empty() ? std::string("sink.toml") : w.file.substr(w.file.rfind('/') + 1);
        notice = file + " line " + std::to_string(w.line) + ": " + clean(w.message);
        if (warnings.size() > 1) notice += " (+" + std::to_string(warnings.size() - 1) + " more)";
    } else if (store.regenerated()) {
        notice = "sink.toml was rewritten in full; your previous version is in sink.toml.bak";
    }
    state->settings_ui.set_config_notice(notice);
}

// Live reload: about once a second, picks up edits made to sink.toml outside
// sink. Each window follows its own preset; windows that were on the active
// one follow the file's `preset` if that changed.
static void reload_config_if_changed(AppState* state) {
    static Uint64 last_check = 0;
    const Uint64 now = SDL_GetTicks();
    if (now - last_check < 1000) return;
    last_check = now;

    if (state->config.reload_if_changed()) {
        const config::Config& c = state->config.config();
        for (const config::Diagnostic& w : c.warnings) {
            std::cerr << (w.file.empty() ? std::string("sink.toml") : w.file) << ": line " << w.line << ": " << w.message << std::endl;
        }
        const std::string previous_active = state->active_preset_name;
        const std::string active = config::active_preset(c);
        apply_global_settings(state);
        set_state_from_preset(state, config::resolve_active(c));
        for (auto* tw : state->windows) {
            std::string name = tw->preset_name;
            if (name == previous_active || !config::preset_exists(c, name)) name = active;
            apply_preset_to_window(state, tw, name == active ? config::resolve_active(c) : config::resolve_preset(c, name));
        }
        sync_settings_ui_from_state(state);
    }
    update_config_notice(state);
}

// ---- Command line -------------------------------------------------------------
//
// Options for working with sink.toml, answered on stdout without opening a
// window. They read the file but never write it: a file in the old format is
// converted in memory only.

static void print_usage(std::ostream& out) {
    out << "usage: sink [options] [video]\n"
           "\n"
           "  video                   play this file behind the terminal\n"
           "\n"
           "  --show-config           print every setting as sink reads your sink.toml\n"
           "  --show-config --default print every setting at its default, documented\n"
           "  --check-config          report problems in sink.toml; exits 1 if there are any\n"
           "  --print-schema          print the JSON schema for sink.toml\n"
           "  --view <picture>...     show pictures in the terminal (what sinkview runs)\n"
           "  --version               print sink's version\n"
           "  --help                  print this\n"
           "\n"
           "sink.toml is " << ConfigStore::default_path() << " (set SINK_CONFIG to use another file).\n";
}

// The config file as sink would read it, or nullopt (after reporting why) on
// a syntax error.
static std::optional<config::Config> read_config_for_command_line(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::string text;
    if (f.is_open()) {
        std::stringstream ss;
        ss << f.rdbuf();
        text = ss.str();
    } else {
        std::cerr << "no file at " << path << "; showing the defaults" << std::endl;
    }
    if (config::is_v0(text)) {
        std::cerr << path << " is in the format sink 0.11 and earlier used; it's converted when sink next starts"
                  << std::endl;
        if (auto converted = config::migrate_v0(text)) text = *converted;
    }
    config::Diagnostic err;
    std::optional<config::Config> c = config::read_with_includes(text, path, err, [](const std::string& file) {
        std::ifstream in(file, std::ios::binary);
        if (!in.is_open()) return std::optional<std::string>();
        std::stringstream contents;
        contents << in.rdbuf();
        return std::optional<std::string>(contents.str());
    });
    if (!c) std::cerr << path << ":" << err.line << ": " << err.message << std::endl;
    return c;
}

// Handles command-line options. Returns the exit code when sink should exit
// instead of starting, nullopt to start normally.
static std::optional<int> run_command_line(int argc, char* argv[]) {
    std::vector<std::string> args(argv + 1, argv + argc);
#if defined(_WIN32)
    // sink.exe is a GUI program, which Windows starts with no console: its
    // options write to the one they were run from, unless their output is
    // already going somewhere (a file, a pipe), which a GUI program
    // inherits as any other does.
    if (!args.empty() && args[0].size() > 1 && args[0][0] == '-') {
        const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
        if ((out == nullptr || out == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* f = nullptr;
            freopen_s(&f, "CONOUT$", "w", stdout);
            freopen_s(&f, "CONOUT$", "w", stderr);
            std::cout.clear();
            std::cerr.clear();
            std::printf("\n");  // the console's prompt is already on this line
        }
    }
#endif
    // sinkview (sinkview.hpp): everything after --view is its own.
    if (!args.empty() && args[0] == "--view") {
        return sinkview::run(std::vector<std::string>(args.begin() + 1, args.end()));
    }
    auto has = [&](const char* flag) { return std::find(args.begin(), args.end(), flag) != args.end(); };
    for (const std::string& a : args) {
        static const char* known[] = { "--show-config", "--default", "--check-config", "--print-schema",
                                       "--version", "--help", "-h" };
        if (a.size() > 1 && a[0] == '-' &&
            std::find_if(std::begin(known), std::end(known), [&](const char* k) { return a == k; }) ==
                std::end(known)) {
            std::cerr << "sink: unknown option " << a << "\n\n";
            print_usage(std::cerr);
            return 2;
        }
    }

    if (has("--help") || has("-h")) {
        print_usage(std::cout);
        return 0;
    }
    if (has("--version")) {
        std::cout << "sink " << SINK_VERSION << std::endl;
        return 0;
    }
    if (has("--print-schema")) {
        std::cout << config::json_schema();
        return 0;
    }
    if (has("--show-config") && has("--default")) {
        std::cout << config::reference_toml();
        return 0;
    }
    const std::string path = ConfigStore::default_path();
    if (has("--show-config")) {
        std::optional<config::Config> c = read_config_for_command_line(path);
        if (!c) return 1;
        std::cout << config::effective_toml(*c);
        return 0;
    }
    if (has("--check-config")) {
        std::optional<config::Config> c = read_config_for_command_line(path);
        if (!c) return 1;
        for (const config::Diagnostic& w : c->warnings) {
            std::cout << (w.file.empty() ? path : w.file) << ":" << w.line << ": " << w.message << "\n";
        }
        if (c->warnings.empty()) std::cout << path << ": OK" << std::endl;
        return c->warnings.empty() ? 0 : 1;
    }

    // Anything else is the video to play behind the terminal, handled once
    // the app has started.
    return std::nullopt;
}

// ---- Keyboard shortcuts ------------------------------------------------------

// A key press as [keybindings] names keys. The key is the unshifted one, so
// shift+cmd+d is "d" with shift, not "D".
static keybindings::Chord chord_of(const SDL_KeyboardEvent& key) {
    keybindings::Chord c;
    c.cmd = (key.mod & SDL_KMOD_GUI) != 0;
    c.shift = (key.mod & SDL_KMOD_SHIFT) != 0;
    c.opt = (key.mod & SDL_KMOD_ALT) != 0;
    c.ctrl = (key.mod & SDL_KMOD_CTRL) != 0;
#if defined(_WIN32)
    // AltGr arrives as left Ctrl with right Alt. It types characters ({ [ @
    // on many keyboards), so it mustn't count as Ctrl+Alt, which is how
    // tabs are picked.
    if ((key.mod & SDL_KMOD_RALT) && (key.mod & SDL_KMOD_LCTRL)) c.ctrl = c.opt = false;
#endif
    const SDL_Keycode k = SDL_GetKeyFromScancode(key.scancode, SDL_KMOD_NONE, false);
    switch (k) {
        case SDLK_UP: c.key = "up"; break;
        case SDLK_DOWN: c.key = "down"; break;
        case SDLK_LEFT: c.key = "left"; break;
        case SDLK_RIGHT: c.key = "right"; break;
        case SDLK_RETURN: case SDLK_KP_ENTER: c.key = "return"; break;
        case SDLK_TAB: c.key = "tab"; break;
        case SDLK_SPACE: c.key = "space"; break;
        case SDLK_ESCAPE: c.key = "escape"; break;
        case SDLK_BACKSPACE: c.key = "delete"; break;
        case SDLK_DELETE: c.key = "forward_delete"; break;
        case SDLK_HOME: c.key = "home"; break;
        case SDLK_END: c.key = "end"; break;
        case SDLK_PAGEUP: c.key = "page_up"; break;
        case SDLK_PAGEDOWN: c.key = "page_down"; break;
        default:
            if (k >= SDLK_F1 && k <= SDLK_F12) c.key = "f" + std::to_string(k - SDLK_F1 + 1);
            else if (k >= SDLK_F13 && k <= SDLK_F20) c.key = "f" + std::to_string(k - SDLK_F13 + 13);
            else if (k > 32 && k < 127) c.key = std::string(1, static_cast<char>(std::tolower(static_cast<int>(k))));
            break;
    }
    return c;
}

static void open_settings_window(AppState* state, TerminalWindow* tw) {
    if (!tw || !state->settings_ui.open(tw->window)) return;
    state->settings_ui.set_paths(background_display(state), state->font_path);
    state->settings_ui.set_shader_file(state->shader_file);
    state->settings_ui.set_image_file(state->image_file);
    state->settings_ui.set_video_file(state->video_file);
    state->settings_ui.set_background_fit(state->background_fit);
    state->settings_ui.set_glass_roughness(state->glass_roughness);
    state->settings_ui.set_animated_typing(tw->animated_typing);
    state->settings_ui.set_exposure(tw->exposure);
    state->settings_ui.set_hue_shift(tw->hue_shift_degrees);
    state->settings_ui.set_broadcasting(state->input_broadcasting);
    state->settings_ui.set_vibrancy_enabled(tw->vibrancy_enabled);
    state->settings_ui.set_crt_effect_enabled(tw->crt_mode_enabled);
    state->settings_ui.set_ligatures_enabled(state->ligatures_enabled);
    state->settings_ui.set_improve_contrast(tw->improve_contrast);
    state->settings_ui.set_minimum_contrast(tw->minimum_contrast);
    state->settings_ui.set_hdr_console_enabled(tw->hdr_console_enabled);
    state->settings_ui.set_themes(themes::names(), state->theme_name);
    state->settings_ui.set_shell_integration_enabled(config::global_bool(state->config.config(), "shell.integration"));
    push_look_to_settings(state);
    refresh_settings_ui_presets(state);
}

static void toggle_search(TerminalWindow* tw) {
    tw->search_drawer_open = !tw->search_drawer_open;
    tw->fpane().lock()->set_search_active(tw->search_drawer_open);
    if (tw->search_drawer_open) tw->fpane().lock()->set_search_query(tw->search_input_text);
}

// Runs what a key is bound to: text goes to the shell (to every pane while
// broadcasting); an action does what its menu item does, through the same
// requests where there is one.
static void run_binding(AppState* state, TerminalWindow* tw, const keybindings::Binding& b) {
    if (!tw) return;
    if (b.action.empty()) {
        std::vector<Pane*> targets;
        if (state->input_broadcasting) {
            for (auto* w : state->windows) for (Pane* p : all_panes(w)) targets.push_back(p);
        } else {
            targets.push_back(&tw->fpane());
        }
        for (Pane* p : targets) {
            p->lock()->note_user_edit();
            p->pty.write_to_pty(b.text.data(), b.text.size());
        }
        return;
    }
    const std::string& a = b.action;
    if (a == "settings") {
        if (state->settings_ui.is_open()) state->settings_ui.close();
        else open_settings_window(state, tw);
    }
    else if (a == "new_window") set_new_window_requested(true);
    else if (a == "new_tab") set_new_tab_requested(true);
    else if (a == "close_tab") set_close_window_requested(true);
    else if (a == "print") set_print_requested(true);
    else if (a == "cut") set_cut_requested(true);
    else if (a == "copy") set_copy_requested(true);
    else if (a == "paste") set_paste_requested(true);
    else if (a == "select_all") set_select_all_requested(true);
    else if (a == "find") toggle_search(tw);
    else if (a == "clear_screen") set_clear_screen_requested(true);
    else if (a == "font_bigger") set_font_size_requested(1);
    else if (a == "font_smaller") set_font_size_requested(-1);
    else if (a == "font_default") set_font_size_requested(2);
    else if (a == "previous_prompt" || a == "next_prompt") {
        auto grid_lock = tw->fpane().lock();
        if (a == "previous_prompt") tw->fpane().lock()->scroll_to_prev_prompt();
        else tw->fpane().lock()->scroll_to_next_prompt();
    }
    else if (a == "split_right") set_split_pane_right_requested(true);
    else if (a == "split_down") set_split_pane_down_requested(true);
    else if (a == "close_pane") set_close_pane_requested(true);
    else if (a == "select_pane_left") set_pane_focus_requested(1);
    else if (a == "select_pane_right") set_pane_focus_requested(2);
    else if (a == "select_pane_up") set_pane_focus_requested(3);
    else if (a == "select_pane_down") set_pane_focus_requested(4);
    else if (a == "next_pane") set_pane_cycle_requested(1);
    else if (a == "previous_pane") set_pane_cycle_requested(-1);
    else if (a == "zoom_pane") set_zoom_pane_requested(true);
    else if (a == "broadcast_input") set_toggle_broadcast_requested(true);
    else if (a == "full_screen") SDL_SetWindowFullscreen(tw->window, !(SDL_GetWindowFlags(tw->window) & SDL_WINDOW_FULLSCREEN));
#if defined(SINK_SHARED_TAB_WINDOWS)
    // The window's own tabs; 9 or more is the last, as on macOS.
    else if (a == "next_tab" || a == "previous_tab") {
        const int n = static_cast<int>(tw->group->tabs.size());
        if (n > 1) show_tab(state, tw->group.get(), ((tw->group->selected + (a == "next_tab" ? 1 : -1)) % n + n) % n);
    }
    else if (a == "select_last_tab") show_tab(state, tw->group.get(), static_cast<int>(tw->group->tabs.size()) - 1);
    else if (a.compare(0, 11, "select_tab_") == 0) {
        const int index = std::atoi(a.c_str() + 11);
        show_tab(state, tw->group.get(), index >= 9 ? static_cast<int>(tw->group->tabs.size()) - 1 : index - 1);
    }
#else
    else if (a == "next_tab") select_adjacent_native_tab(tw->window, 1);
    else if (a == "previous_tab") select_adjacent_native_tab(tw->window, -1);
    else if (a == "select_last_tab") select_native_tab(tw->window, 9);
    else if (a.compare(0, 11, "select_tab_") == 0) select_native_tab(tw->window, std::atoi(a.c_str() + 11));
#endif
}

// SDL3 Application initialization entry point
SDL_AppResult SDL_AppInit(void** appstate, int argc, char* argv[]) {
#if defined(__linux__)
    appimage::leave();
#endif
    // Before SDL starts, so `sink --show-config` opens no window and never
    // touches sink.toml.
    if (std::optional<int> code = run_command_line(argc, argv)) {
        std::cout.flush();
        std::exit(*code);
    }
    if (const char* dir = SDL_getenv("SINK_CAPTURE_DIR"); dir && *dir) {
        g_capture.dir = dir;
        if (const char* n = SDL_getenv("SINK_CAPTURE_FRAMES"); n && std::atoi(n) > 0) g_capture.frames = std::atoi(n);
        if (const char* d = SDL_getenv("SINK_CAPTURE_DEMO"); d && *d && *d != '0') {
            g_capture.demo = true;
            g_capture.frames = INT_MAX;  // until the demo ends; see the frame loop
        }
    }

#if defined(_WIN32)
    crash_log::install(private_files::config_root());
    // Direct3D 12 stays loaded for as long as sink runs. SDL loads it with
    // each GPU device and unloads it with each one; unloaded while anything
    // still held a device (the window's composition swapchain, FFmpeg's
    // decoder), it took the device's state with it, and the next device
    // made (hdr console's renderer swap, recovering from a GPU reset)
    // crashed in D3D12Core.
    LoadLibraryW(L"d3d12.dll");
#endif

    SDL_SetAppMetadata("sink", SINK_VERSION, "com.rainmultimedia.sink");
    SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_CREATOR_STRING, "rain multimedia");
    SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_COPYRIGHT_STRING, "copyright © 2026 rain multimedia. all rights reserved.");

    // Initialize SDL3 Video
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::cerr << "SDL_Init Error: " << SDL_GetError() << std::endl;
        return SDL_APP_FAILURE;
    }

    AppState* state = new AppState();
    *appstate = state;
    g_app_state = state;
    g_pty_wake = SDL_CreateSemaphore(0);
    PTYBridge::set_output_notify(signal_pty_wake);

    state->video_path = resolve_default_video_path();
    state->font_path = resolve_default_font_path();
    FontManager::set_bundled_fallback_path(resolve_bundled_font_path());
    FontManager::set_font_lookup([](const std::string& name) -> std::optional<FontManager::NamedFont> {
        std::optional<system_fonts::Found> found = system_fonts::find(name);
        if (!found) return std::nullopt;
        return FontManager::NamedFont{ found->path, found->family, found->style, found->face };
    });
    FontManager::set_fallback_lookup([](char32_t codepoint) -> std::optional<FontManager::NamedFont> {
        std::optional<system_fonts::Found> found = system_fonts::fallback_for(codepoint);
        if (!found) return std::nullopt;
        return FontManager::NamedFont{ found->path, found->family, found->style, found->face };
    });

    // Load config if present (may override the defaults above with the
    // active preset's saved background/font/etc)
    load_config(state);

    if (argc > 1) {
        state->video_path = argv[1];
    }

    // Spawn first window
    TerminalWindow* tw = create_terminal_window(state, nullptr);
    if (!tw) {
        // SDL_AppQuit frees the state: SDL passes it *appstate either way,
        // and freeing it here too crashed.
        return SDL_APP_FAILURE;
    }
    state->windows.push_back(tw);
    state->active_window = tw;
    state->last_tick = SDL_GetTicks();

#if defined(__APPLE__)
    setup_macos_menu();
    state->menus_ready = true;
    apply_menu_shortcuts(state);
#elif defined(_WIN32)
    win_update::start();
#endif

    return SDL_APP_CONTINUE;
}

// Keys that only modify other keys, and send nothing on their own.
static bool is_modifier_key(SDL_Keycode sym) {
    switch (sym) {
        case SDLK_LSHIFT: case SDLK_RSHIFT:
        case SDLK_LCTRL:  case SDLK_RCTRL:
        case SDLK_LALT:   case SDLK_RALT:
        case SDLK_LGUI:   case SDLK_RGUI:
        case SDLK_CAPSLOCK: case SDLK_MODE:
            return true;
        default:
            return false;
    }
}

static bool delete_selection_in_prompt(TerminalWindow* tw) {
    if (!tw) return false;
    // The payload is worked out from the selection and the line, and the
    // selection cleared, under one hold of the lock, so the two agree. The
    // write happens outside it: it can block if the shell isn't reading.
    std::string payload;
    {
        auto g = tw->fpane().lock();
        if (!prompt_edit::delete_selection_payload(g.grid(), payload)) return false;
        if (!payload.empty()) g->note_user_edit();
        g->clear_selection();
    }
    if (!payload.empty()) tw->fpane().pty.write_to_pty(payload.data(), payload.size());
    return true;
}

static void set_input_broadcasting(AppState* state, bool on);

#if defined(__linux__)
// Linux's other clipboard, the primary selection: whatever was last
// selected, in any program, pasted with a middle click. Selecting with the
// mouse sets it; an empty selection leaves it as it was.
static void set_primary_selection(Pane& pane) {
    std::string text;
    {
        auto g = pane.lock();
        if (!g->has_selection()) return;
        text = g->get_selected_text();
    }
    if (!text.empty()) SDL_SetPrimarySelectionText(text.c_str());
}
#endif

static void perform_cut_action(TerminalWindow* tw) {
    if (!tw) return;
    std::string selected_text;
    {
        auto g = tw->fpane().lock();
        if (!g->has_selection()) return;
        selected_text = g->get_selected_text();
    }
    if (!selected_text.empty()) {
        SDL_SetClipboardText(selected_text.c_str());
    }
    bool handled = delete_selection_in_prompt(tw);
    if (!handled) {
        tw->fpane().lock()->clear_selection();
    }
}

// SDL3 Application event processor entry point
SDL_AppResult SDL_AppEvent(void* appstate, SDL_Event* event) {
    AppState* state = static_cast<AppState*>(appstate);
    if (!state) return SDL_APP_FAILURE;
    points_from_pixels(event, state->windows);

    // Handle macOS menu settings trigger
    if (get_settings_requested() && !state->settings_ui.is_open()) {
        open_settings_window(state, state->active_window);
    }

    // Forward events to Settings UI window if active
    if (state->settings_ui.is_open()) {
        state->settings_ui.process_event(*event);
    }

    if (event->type == SDL_EVENT_QUIT) {
        return SDL_APP_SUCCESS;
    }

    // A file dropped on a terminal: its path, quoted, pasted into the pane
    // it was dropped on, with a space after it as Terminal does, so several
    // files dropped together come out as separate words. Dragged text is
    // pasted as it is. Drops on Settings aren't ours.
    if (event->type == SDL_EVENT_DROP_FILE || event->type == SDL_EVENT_DROP_TEXT) {
        for (TerminalWindow* tw : state->windows) {
            if (!tw->window || SDL_GetWindowID(tw->window) != event->drop.windowID || !tab_is_shown(tw)) continue;
            if (!event->drop.data || !*event->drop.data) break;
            Pane* pane = pane_at(tw, event->drop.x, event->drop.y);
            if (!pane) pane = tw->focused;
            if (!pane || pane->demo_owned.load()) break;
            tw->focused = pane;
            paste_into_pane(*pane, event->type == SDL_EVENT_DROP_FILE
                                       ? quoted_dropped_path(event->drop.data, pane->pty.program_name()) + " "
                                       : std::string(event->drop.data));
            break;
        }
        return SDL_APP_CONTINUE;
    }

    // Resolve correct window ID matching the current event union state
    SDL_WindowID win_id = 0;
    if (event->type >= SDL_EVENT_WINDOW_FIRST && event->type <= SDL_EVENT_WINDOW_LAST) {
        win_id = event->window.windowID;
    } else if (event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_KEY_UP) {
        win_id = event->key.windowID;
    } else if (event->type == SDL_EVENT_TEXT_INPUT) {
        win_id = event->text.windowID;
    } else if (event->type == SDL_EVENT_MOUSE_MOTION) {
        win_id = event->motion.windowID;
    } else if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN || event->type == SDL_EVENT_MOUSE_BUTTON_UP) {
        win_id = event->button.windowID;
    } else if (event->type == SDL_EVENT_MOUSE_WHEEL) {
        win_id = event->wheel.windowID;
    }

    // Identify target Terminal Window
    // (the tab it's showing, where tabs share a window)
    TerminalWindow* target_tw = win_id != 0 ? shown_tab_for(state, win_id) : nullptr;

    if (!target_tw) {
        target_tw = state->active_window;
    }

    if (!target_tw) {
        return SDL_APP_CONTINUE;
    }

#if defined(SINK_OWN_TITLE_BAR)
    // While the menu is open it has the pointer and the keyboard.
    for (TerminalWindow* tw : state->windows) {
        if (tw->menu.open && route_menu_event(state, tw, event, win_id)) return SDL_APP_CONTINUE;
    }
    // The window buttons, where sink handles them (Linux).
    if (target_tw && win_frame::caption_event(target_tw->window, *event)) return SDL_APP_CONTINUE;
    if (tab_strip_event(state, target_tw, event)) return SDL_APP_CONTINUE;
#endif

    if (event->type == SDL_EVENT_WINDOW_FOCUS_GAINED ||
        event->type == SDL_EVENT_WINDOW_FOCUS_LOST) {
        bool gained = (event->type == SDL_EVENT_WINDOW_FOCUS_GAINED);
        SDL_WindowID focus_win_id = event->window.windowID;
        for (auto* tw : state->windows) {
            if (!tw->window || SDL_GetWindowID(tw->window) != focus_win_id || !tab_is_shown(tw)) continue;
            if (gained) state->active_window = tw;
            // Focus reporting (DECSET 1004): CSI I on gain, CSI O on loss.
            // Sent per pane, since each runs its own program and enables the
            // mode independently.
            for (Pane* pane : all_panes(tw)) {
                if (pane && pane->lock()->is_focus_reporting()) {
                    const char* seq = gained ? "\x1b[I" : "\x1b[O";
                    pane->pty.write_to_pty(seq, 3);
                }
            }
            break;
        }
    }

    // ---- Divider drag-resize ----
    // Grabbing the gutter between panes adjusts that split's ratio live;
    // hovering it shows a resize cursor. Handled before focus-on-click so a
    // divider grab never starts a selection in the pane underneath.
    if (!target_tw->root->is_leaf()) {
        if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
            event->button.button == SDL_BUTTON_LEFT &&
            event->button.windowID == SDL_GetWindowID(target_tw->window)) {
            if (PaneNode* node = divider_at(target_tw->zoomed ? nullptr : target_tw->root.get(), event->button.x, event->button.y)) {
                target_tw->dragging_divider = node;
                return SDL_APP_CONTINUE;
            }
        } else if (event->type == SDL_EVENT_MOUSE_MOTION &&
                   event->motion.windowID == SDL_GetWindowID(target_tw->window)) {
            static SDL_Cursor* cursor_default = nullptr;
            static SDL_Cursor* cursor_ew = nullptr;
            static SDL_Cursor* cursor_ns = nullptr;
            if (!cursor_default) {
                cursor_default = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
                cursor_ew = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_EW_RESIZE);
                cursor_ns = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NS_RESIZE);
            }

            if (PaneNode* node = target_tw->dragging_divider) {
                // Ratio from the mouse position within the node's rect,
                // clamped so neither side collapses below usability
                float r;
                if (node->vertical) {
                    r = (event->motion.x - node->rect.x) / std::max(1.0f, node->rect.w - kPaneGutterPts);
                } else {
                    r = (event->motion.y - node->rect.y) / std::max(1.0f, node->rect.h - kPaneGutterPts);
                }
                node->ratio = std::clamp(r, 0.1f, 0.9f);
                // Rects (divider position, clipping) track the mouse at once;
                // the grids follow through the same throttled live layout a
                // window resize uses (see has_pending_resize).
                //
                // Grid reflow used to wait for mouse-up, because each pause
                // in a drag sent the shell another SIGWINCH before its last
                // redraw had settled and the fragments piled up. The shell is
                // now told the size only once it holds (layout_pane_node), and
                // the reflow keeps the cursor where its redraw will look, so
                // the panes can rewrap as the divider moves.
                layout_panes(state, target_tw, false);
                target_tw->has_pending_resize = true;
                target_tw->last_resize_event_time = SDL_GetTicks();
                return SDL_APP_CONTINUE;
            }

            PaneNode* hover = divider_at(target_tw->zoomed ? nullptr : target_tw->root.get(), event->motion.x, event->motion.y);
            SDL_SetCursor(hover ? (hover->vertical ? cursor_ew : cursor_ns) : cursor_default);
            if (hover) return SDL_APP_CONTINUE;
        } else if (event->type == SDL_EVENT_MOUSE_BUTTON_UP &&
                   event->button.button == SDL_BUTTON_LEFT &&
                   target_tw->dragging_divider) {
            target_tw->dragging_divider = nullptr;
            // Drag finished: apply the final geometry right away (one
            // reflow + one SIGWINCH) instead of waiting out the debounce
            layout_panes(state, target_tw);
            target_tw->has_pending_resize = false;
            return SDL_APP_CONTINUE;
        }
    }

    // Clicking anywhere inside a pane focuses it before any further mouse
    // routing (reports, selection) resolves against the focused pane
    if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
        event->button.windowID == SDL_GetWindowID(target_tw->window)) {
        float top_pts = get_top_offset_pts(target_tw);
        if (event->button.y >= top_pts) {
            target_tw->focused = pane_at(target_tw, event->button.x, event->button.y);
        }
    }

    // ---- Mouse reporting (DECSET 9/1000/1002/1003, SGR 1006 encoding) ----
    // When the running app has requested mouse events (vim, htop, tmux, ...),
    // clicks, drags and wheel ticks inside the grid are encoded and written
    // to the PTY instead of driving sink's native selection. Holding Shift
    // bypasses reporting so native selection/clipboard stay reachable, the
    // same escape hatch xterm and every GPU terminal provide.
    {
        int mouse_mode = target_tw->fpane().lock()->get_mouse_mode();
        // Wheel events are handled by the unified hovered-pane wheel block
        // below, not here
        bool is_mouse_event = event->type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                              event->type == SDL_EVENT_MOUSE_BUTTON_UP ||
                              event->type == SDL_EVENT_MOUSE_MOTION;
        if (mouse_mode != 0 && is_mouse_event &&
            !(SDL_GetModState() & SDL_KMOD_SHIFT) &&
            !(state->settings_ui.is_open() && SDL_GetKeyboardFocus() == state->settings_ui.get_window())) {

            float top_offset_pts = get_top_offset_pts(target_tw);
            auto cell_of = [&](float mx, float my, int& col, int& row) {
                const SDL_FRect& pr = target_tw->fpane().rect;
                col = std::clamp(static_cast<int>((mx - pr.x - state->padding) / target_tw->cell_w),
                                 0, target_tw->fpane().lock()->get_cols() - 1);
                row = std::clamp(static_cast<int>((my - pr.y - state->padding) / target_tw->cell_h),
                                 0, target_tw->fpane().lock()->get_rows() - 1);
            };
            auto send_report = [&](int button_code, int col, int row, bool release) {
                char buf[40];
                int len;
                if (target_tw->fpane().lock()->is_mouse_sgr()) {
                    len = std::snprintf(buf, sizeof(buf), "\x1b[<%d;%d;%d%c",
                                        button_code, col + 1, row + 1, release ? 'm' : 'M');
                } else {
                    // Legacy X10 byte encoding: coordinates saturate at 223
                    if (release) button_code = 3;
                    len = std::snprintf(buf, sizeof(buf), "\x1b[M%c%c%c",
                                        static_cast<char>(32 + button_code),
                                        static_cast<char>(32 + std::min(col + 1, 223)),
                                        static_cast<char>(32 + std::min(row + 1, 223)));
                }
                if (len > 0) target_tw->fpane().pty.write_to_pty(buf, static_cast<size_t>(len));
            };
            SDL_Keymod mods = SDL_GetModState();
            // X10 mode (9) is press-only and predates modifier reporting
            int mod_bits = (mouse_mode == 9) ? 0
                : ((mods & SDL_KMOD_ALT) ? 8 : 0) | ((mods & SDL_KMOD_CTRL) ? 16 : 0);
            auto sdl_button_code = [](Uint8 b) {
                return b == SDL_BUTTON_MIDDLE ? 1 : (b == SDL_BUTTON_RIGHT ? 2 : 0);
            };

            if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                event->button.windowID == SDL_GetWindowID(target_tw->window)) {
                if (event->button.y >= top_offset_pts) { // title bar clicks stay native
                    int col, row;
                    cell_of(event->button.x, event->button.y, col, row);
                    send_report(sdl_button_code(event->button.button) + mod_bits, col, row, false);
                    target_tw->fpane().last_mouse_report_col = col;
                    target_tw->fpane().last_mouse_report_row = row;
                    return SDL_APP_CONTINUE;
                }
            } else if (event->type == SDL_EVENT_MOUSE_BUTTON_UP &&
                       event->button.windowID == SDL_GetWindowID(target_tw->window)) {
                if (mouse_mode != 9 && event->button.y >= top_offset_pts) {
                    int col, row;
                    cell_of(event->button.x, event->button.y, col, row);
                    send_report(sdl_button_code(event->button.button) + mod_bits, col, row, true);
                    return SDL_APP_CONTINUE;
                }
            } else if (event->type == SDL_EVENT_MOUSE_MOTION &&
                       event->motion.windowID == SDL_GetWindowID(target_tw->window)) {
                Uint32 held = event->motion.state;
                bool report_motion = (mouse_mode == 1003) ||
                                     (mouse_mode == 1002 && held != 0);
                if (report_motion && event->motion.y >= top_offset_pts) {
                    int col, row;
                    cell_of(event->motion.x, event->motion.y, col, row);
                    if (col != target_tw->fpane().last_mouse_report_col ||
                        row != target_tw->fpane().last_mouse_report_row) {
                        int base = 3; // "no button" for pure hover in 1003
                        if (held & SDL_BUTTON_LMASK)      base = 0;
                        else if (held & SDL_BUTTON_MMASK) base = 1;
                        else if (held & SDL_BUTTON_RMASK) base = 2;
                        send_report(base + 32 + mod_bits, col, row, false);
                        target_tw->fpane().last_mouse_report_col = col;
                        target_tw->fpane().last_mouse_report_row = row;
                    }
                }
                // Motion never falls through to native drag-selection while
                // reporting is active
                if (mouse_mode == 1002 || mouse_mode == 1003) return SDL_APP_CONTINUE;
            }
        }
    }

    // Alternate scroll: a pager or editor on the alt screen without mouse
    // reporting still expects the wheel to work -- every macOS terminal
    // translates wheel ticks into arrow keys there, so sink does too.
    // (Scrollback is invisible on the alt screen anyway; inertial-scrolling
    // it would just drag stale shell history over the app's UI.)
    // ---- Unified wheel routing: every wheel behavior (mouse reports,
    // alternate scroll, inertial scrollback) targets the pane under the
    // cursor, matching iTerm2 -- hovering a pane is enough to scroll it.
    if (event->type == SDL_EVENT_MOUSE_WHEEL &&
        event->wheel.windowID == SDL_GetWindowID(target_tw->window)) {
        if (state->settings_ui.is_open() && SDL_GetKeyboardFocus() == state->settings_ui.get_window()) {
            return SDL_APP_CONTINUE;
        }
        Pane& hp = *pane_at(target_tw, event->wheel.mouse_x, event->wheel.mouse_y);
        float top_pts = get_top_offset_pts(target_tw);
        // Positive wy = view up (wheel-up button 64 / arrow up)
        float wy = -event->wheel.y;
        if (event->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) wy = -wy;

        int hp_mouse_mode = hp.lock()->get_mouse_mode();
        bool shift_bypass = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;

        if (hp_mouse_mode != 0 && hp_mouse_mode != 9 && !shift_bypass) {
            // The app in the hovered pane asked for wheel events
            if (wy != 0.0f && event->wheel.mouse_y >= top_pts) {
                SDL_Keymod mods = SDL_GetModState();
                int mod_bits = ((mods & SDL_KMOD_ALT) ? 8 : 0) | ((mods & SDL_KMOD_CTRL) ? 16 : 0);
                int button_code = (wy > 0.0f ? 64 : 65) + mod_bits;
                int col = std::clamp(static_cast<int>((event->wheel.mouse_x - hp.rect.x - state->padding) / target_tw->cell_w),
                                     0, hp.lock()->get_cols() - 1);
                int row = std::clamp(static_cast<int>((event->wheel.mouse_y - hp.rect.y - state->padding) / target_tw->cell_h),
                                     0, hp.lock()->get_rows() - 1);
                char buf[40];
                int len;
                if (hp.lock()->is_mouse_sgr()) {
                    len = std::snprintf(buf, sizeof(buf), "\x1b[<%d;%d;%dM", button_code, col + 1, row + 1);
                } else {
                    len = std::snprintf(buf, sizeof(buf), "\x1b[M%c%c%c",
                                        static_cast<char>(32 + button_code),
                                        static_cast<char>(32 + std::min(col + 1, 223)),
                                        static_cast<char>(32 + std::min(row + 1, 223)));
                }
                if (len > 0) hp.pty.write_to_pty(buf, static_cast<size_t>(len));
            }
            return SDL_APP_CONTINUE;
        }

        if (hp.lock()->is_alt_screen_active() && hp_mouse_mode == 0 &&
            hp.lock()->is_alternate_scroll()) {
            // Pager/editor without mouse mode: wheel becomes arrow keys
            hp.alt_scroll_accum += wy * 3.0f; // ~3 lines per wheel notch
            int lines = static_cast<int>(hp.alt_scroll_accum);
            if (lines != 0) {
                hp.alt_scroll_accum -= static_cast<float>(lines);
                bool app_keys = hp.lock()->is_app_cursor_keys();
                const char* seq = (lines > 0) ? (app_keys ? "\x1bOA" : "\x1b[A")
                                              : (app_keys ? "\x1bOB" : "\x1b[B");
                for (int n = std::abs(lines); n > 0; --n) {
                    hp.pty.write_to_pty(seq, 3);
                }
            }
            return SDL_APP_CONTINUE;
        }

        // Inertial scrollback on the hovered pane
        Uint64 now = SDL_GetTicks();
        float delta_sec = (hp.last_wheel_time > 0) ? static_cast<float>(now - hp.last_wheel_time) / 1000.0f : 0.1f;
        hp.last_wheel_time = now;

        if ((wy > 0.0f && hp.scroll_velocity < 0.0f) || (wy < 0.0f && hp.scroll_velocity > 0.0f)) {
            hp.scroll_velocity = 0.0f;
        }

        float target_v = 0.0f;
        if (delta_sec > 0.001f && delta_sec < 0.2f) {
            target_v = (wy * 3.75f) / delta_sec;
        } else {
            target_v = wy * 10.0f;
        }

        hp.scroll_velocity = hp.scroll_velocity * 0.2f + target_v * 0.8f;
        hp.scroll_accumulator += wy * 0.3f;
        return SDL_APP_CONTINUE;
    }

    if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        if (event->button.windowID == SDL_GetWindowID(target_tw->window)) {
            target_tw->fpane().scroll_velocity = 0.0f;
            // The row this click resolves to is computed from scroll_offset_,
            // so land the view on it before doing so -- otherwise a click that
            // interrupts a fling selects the row the scroll was heading for
            // rather than the one under the pointer.
            target_tw->fpane().lock()->snap_scroll_view();
#if defined(SINK_OWN_TITLE_BAR)
            // Right-clicking the title bar's +: the shells to open a tab in,
            // as Windows Terminal's arrow beside its + offers.
            if (event->button.button == SDL_BUTTON_RIGHT && event->button.y < get_top_offset_pts(target_tw) &&
                title_bar::hit(target_tw->title_layout, event->button.x, event->button.y) == title_bar::Hit::NewTab) {
                std::vector<title_bar::MenuItem> shells = shell_menu_items();
                if (!shells.empty()) {
                    const SDL_FRect& b = target_tw->title_layout.new_tab;
                    title_bar::open_menu(target_tw->menu, std::move(shells), { b.x, b.y + b.h + 4 });
                }
                return SDL_APP_CONTINUE;
            }
#endif
#if defined(__linux__)
            // A middle click in a pane pastes the primary selection, as in
            // every Linux terminal. (When the program in the pane has asked
            // for the mouse, the click went to it above instead.)
            if (event->button.button == SDL_BUTTON_MIDDLE && event->button.y >= get_top_offset_pts(target_tw)) {
                if (SDL_HasPrimarySelectionText()) {
                    if (char* text = SDL_GetPrimarySelectionText()) {
                        paste_into_pane(target_tw->fpane(), text);
                        SDL_free(text);
                    }
                }
                return SDL_APP_CONTINUE;
            }
#endif
            if (event->button.button == SDL_BUTTON_LEFT) {
                float mx = event->button.x;
                float my = event->button.y;
                float top_offset_pts = get_top_offset_pts(target_tw);

                // Clicks land in the title bar strip above the terminal
                // grid (SDL_WINDOW_HIGH_PIXEL_DENSITY + full-size content
                // view means this app's own view -- not a native AppKit
                // title bar -- receives them). Double-clicking there zooms
                // the window, matching the classic macOS title-bar gesture;
                // other click counts up here are just ignored rather than
                // falling through into text selection with a garbage
                // negative row.
                if (my < top_offset_pts) {
#if defined(SINK_OWN_TITLE_BAR)
                    // Only sink's own controls in the strip reach here; the
                    // rest is the window's caption (win_frame.cpp), except
                    // on Linux the second press of a double click on it
                    // (sink's SDL patch), which maximizes below.
                    click_title_bar(state, target_tw, mx, my);
#endif
                    if (event->button.clicks == 2) {
#if defined(__APPLE__)
                        zoom_macos_window(target_tw->window);
#elif defined(__linux__)  // Windows does this itself, on its caption
                        if (title_bar::hit(target_tw->title_layout, mx, my) == title_bar::Hit::None) {
                            zoom_macos_window(target_tw->window);
                        }
#endif
                    }
                    return SDL_APP_CONTINUE;
                }

                int col = static_cast<int>((mx - target_tw->fpane().rect.x - state->padding) / target_tw->cell_w);
                int row = static_cast<int>((my - target_tw->fpane().rect.y - state->padding) / target_tw->cell_h);

                // Cmd+Click opens an OSC 8 hyperlink instead of starting a
                // selection -- the same modifier-gated affordance VS Code,
                // iTerm2, and Kitty all use so a plain click still just
                // places the cursor/selects.
#if defined(__APPLE__)
                constexpr SDL_Keymod kLinkMod = SDL_KMOD_GUI;
#else
                // Ctrl+Click on Windows and Linux, as their terminals do.
                constexpr SDL_Keymod kLinkMod = SDL_KMOD_CTRL;
#endif
                if ((SDL_GetModState() & kLinkMod) && event->button.clicks == 1) {
                    uint32_t link_id = target_tw->fpane().lock()->get_cell_at(col, row).hyperlink_id;
                    if (link_id != 0) {
                        std::string uri = target_tw->fpane().lock()->get_hyperlink_uri(link_id);  // a copy: the grid owns the original
                        open_url_if_safe(uri.c_str());
                        return SDL_APP_CONTINUE;
                    }
                }

                int clicks = event->button.clicks;
                if (clicks == 1) {
                    target_tw->fpane().mouse_down_col = col;
                    target_tw->fpane().mouse_down_row = row;
                    target_tw->fpane().lock()->start_selection(col, row);
                } else if (clicks == 2) {
                    // Double click: select word
                    std::string selected_text;
                    {
                        auto g = target_tw->fpane().lock();
                        g->select_word_at(col, row);
                        selected_text = g->get_selected_text();
                    }
                    if (!selected_text.empty()) {
                        SDL_SetClipboardText(selected_text.c_str());
                    }
                } else if (clicks == 3) {
                    // Triple click: select line
                    std::string selected_text;
                    {
                        auto g = target_tw->fpane().lock();
                        g->select_line_at(row);
                        selected_text = g->get_selected_text();
                    }
                    if (!selected_text.empty()) {
                        SDL_SetClipboardText(selected_text.c_str());
                    }
                }
            }
        }
    } else if (event->type == SDL_EVENT_MOUSE_MOTION) {
        if (event->motion.windowID == SDL_GetWindowID(target_tw->window)) {
            float mx = event->motion.x;
            float my = event->motion.y;
            float top_offset_pts = get_top_offset_pts(target_tw);
            
            int col = static_cast<int>((mx - target_tw->fpane().rect.x - state->padding) / target_tw->cell_w);
            int row = static_cast<int>((my - target_tw->fpane().rect.y - state->padding) / target_tw->cell_h);
            
            {
                auto g = target_tw->fpane().lock();
                // Past the top or bottom, the end stays on the edge row; the
                // frame loop scrolls from there (drag_select_autoscroll).
                if (g->is_selecting()) g->update_selection(col, std::clamp(row, 0, g->get_rows() - 1));
            }
        }
    } else if (event->type == SDL_EVENT_MOUSE_BUTTON_UP) {
        if (event->button.windowID == SDL_GetWindowID(target_tw->window)) {
            if (event->button.button == SDL_BUTTON_LEFT) {
                float mx = event->button.x;
                float my = event->button.y;
                float top_offset_pts = get_top_offset_pts(target_tw);
                
                int col = static_cast<int>((mx - target_tw->fpane().rect.x - state->padding) / target_tw->cell_w);
                int row = static_cast<int>((my - target_tw->fpane().rect.y - state->padding) / target_tw->cell_h);
                
                int clicks = event->button.clicks;
                if (clicks == 1 && col == target_tw->fpane().mouse_down_col && row == target_tw->fpane().mouse_down_row) {
                    // Snapping cursor on mouse release
                    std::string move_payload;
                    {
                        auto g = target_tw->fpane().lock();
                        const std::string& shell = target_tw->fpane().pty.program_name();
                        move_payload = prompt_edit::click_payload(g.grid(), row, col,
                                                                  shell == "powershell" || shell == "pwsh");
                        if (!move_payload.empty()) {
                            g->note_user_edit();
                            g->clear_selection();
                        }
                    }
                    if (!move_payload.empty()) {
                        target_tw->fpane().pty.write_to_pty(move_payload.data(), move_payload.size());
                    }
                }
                target_tw->fpane().lock()->end_selection();
#if defined(__linux__)
                set_primary_selection(target_tw->fpane());
#endif
            }
        }
    } else if (event->type == SDL_EVENT_TEXT_INPUT) {
        if (state->suppress_next_text_input) {
            // The key that produced this was already sent another way: as an
            // SS3 keypad sequence (app_keypad_final), Meta plus the key, or a
            // kitty protocol escape code (encode_kitty_key).
            state->suppress_next_text_input = false;
            return SDL_APP_CONTINUE;
        }
        if (state->settings_ui.is_open() && SDL_GetKeyboardFocus() == state->settings_ui.get_window()) {
            return SDL_APP_CONTINUE;
        }
        if (target_tw && target_tw->search_drawer_open) {
            target_tw->search_input_text += event->text.text;
            target_tw->fpane().lock()->set_search_query(target_tw->search_input_text);
            return SDL_APP_CONTINUE;
        }
        if (state->input_broadcasting) {
            for (auto* tw : state->windows) {
                tw->fpane().lock()->clear_selection();
                tw->fpane().lock()->reset_scroll();
                tw->fpane().scroll_velocity = 0.0f;
                tw->fpane().scroll_accumulator = 0.0f;
                tw->fpane().pty.write_to_pty(event->text.text, std::strlen(event->text.text));
            }
        } else {
            target_tw->fpane().lock()->clear_selection();
            target_tw->fpane().lock()->reset_scroll();
            target_tw->fpane().scroll_velocity = 0.0f;
            target_tw->fpane().scroll_accumulator = 0.0f;
            target_tw->fpane().pty.write_to_pty(event->text.text, std::strlen(event->text.text));
        }
    } else if (event->type == SDL_EVENT_KEY_DOWN) {
        SDL_Keycode sym = event->key.key;
        SDL_Keymod mod = event->key.mod;

        // Text input belongs to the key press before it. Suppression armed
        // for a key that then typed nothing must not swallow the next key's.
        state->suppress_next_text_input = false;

        // [keybindings]: every shortcut sink has, as the user has set them.
        // Menu items do nothing when fired by their own key (macos_menu.mm),
        // so this is the only place a shortcut runs.
        if (const keybindings::Binding* b = keybindings::find(state->bindings, chord_of(event->key))) {
            const bool settings_focused =
                state->settings_ui.is_open() && SDL_GetKeyboardFocus() == state->settings_ui.get_window();
            if (b->action == "settings" || !settings_focused) {
                run_binding(state, target_tw, *b);
            }
            return SDL_APP_CONTINUE;
        }

        // Handle Search Drawer active keyboard inputs
        if (target_tw && target_tw->search_drawer_open) {
            if (sym == SDLK_ESCAPE) {
                target_tw->search_drawer_open = false;
                target_tw->fpane().lock()->set_search_active(false);
                return SDL_APP_CONTINUE;
            } else if (sym == SDLK_BACKSPACE || sym == SDLK_DELETE) {
                if (!target_tw->search_input_text.empty()) {
                    // Drop a whole character, not a byte. SDL delivers text
                    // input as UTF-8, so pop_back() on anything non-ASCII left
                    // a dangling continuation byte in the query -- the search
                    // then matched nothing and kept doing so for every further
                    // keystroke, since every later query still carried the
                    // broken prefix.
                    std::string& q = target_tw->search_input_text;
                    q.pop_back();
                    while (!q.empty() &&
                           (static_cast<unsigned char>(q.back()) & 0xC0) == 0x80) {
                        q.pop_back();
                    }
                    target_tw->fpane().lock()->set_search_query(q);
                }
                return SDL_APP_CONTINUE;
            } else if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) {
                if (mod & SDL_KMOD_SHIFT) {
                    target_tw->fpane().lock()->search_prev();
                } else {
                    target_tw->fpane().lock()->search_next();
                }
                return SDL_APP_CONTINUE;
            } else if (sym == SDLK_UP) {
                target_tw->fpane().lock()->search_prev();
                return SDL_APP_CONTINUE;
            } else if (sym == SDLK_DOWN) {
                target_tw->fpane().lock()->search_next();
                return SDL_APP_CONTINUE;
            }
        }

        // Ignore input if settings has focus
        if (state->settings_ui.is_open() && SDL_GetKeyboardFocus() == state->settings_ui.get_window()) {
            return SDL_APP_CONTINUE;
        }


        // Tab key demo skip trigger
        if (sym == SDLK_TAB && SinkDemo::is_demo_running(target_tw)) {
            SinkDemo::request_skip(target_tw);
            return SDL_APP_CONTINUE;
        }

        std::vector<TerminalWindow*> target_windows;
        if (state->input_broadcasting) {
            target_windows = state->windows;
        } else {
            target_windows.push_back(target_tw);
        }

        for (auto* tw : target_windows) {
            // Tell the grid what this key does to the line being edited (see
            // prompt_editing.hpp). Modifier keys and Cmd shortcuts send
            // nothing to the shell, so they don't count -- pressing Shift
            // while a command runs must not pin the input start mid-output.
            //
            // Ctrl-D only ends the line when the line is empty -- that is EOF,
            // which exits the shell or ends input to cat or python. With text
            // on the line it is delete-char in zsh and readline, an edit like
            // any other, and treating it as the end would let the next pause
            // in output re-anchor the line mid-command.
            //
            // The submitted line's text is kept: the built-in commands below
            // check it, and once the line is submitted the grid no longer
            // knows where it was.
            std::string submitted_line;
            if (!is_modifier_key(sym) && !(mod & SDL_KMOD_GUI)) {
                bool ctrl = (mod & SDL_KMOD_CTRL) != 0;
                auto g = tw->fpane().lock();  // the line looked at is the line submitted
                bool submit = sym == SDLK_RETURN || sym == SDLK_KP_ENTER ||
                              (ctrl && sym == SDLK_C) ||
                              (ctrl && sym == SDLK_D &&
                               prompt_edit::current_line_text(g.grid()).empty());
                if (submit) submitted_line = prompt_edit::submit_line(g.grid());
                else        g->note_user_edit();
            }
            // Cmd+X only. Ctrl+X goes to the shell: it is how nano exits, and
            // the start of emacs-style chords like zsh and bash's ^X^E.
            if ((mod & SDL_KMOD_GUI) && sym == SDLK_X) {
                perform_cut_action(tw);
                return SDL_APP_CONTINUE;
            }
            // A modifier on its own clears nothing: on Windows the shortcuts
            // are Ctrl+Shift ones, and their first key down would otherwise
            // take away the selection they're about to cut or copy.
            if (!(mod & SDL_KMOD_GUI) && !is_modifier_key(sym) && sym != SDLK_BACKSPACE && sym != SDLK_DELETE) {
                tw->fpane().lock()->clear_selection();
            }
            tw->fpane().lock()->reset_scroll();
            tw->fpane().scroll_velocity = 0.0f;
            tw->fpane().scroll_accumulator = 0.0f;

            // Application keypad. Only reached when an app has actually asked
            // for it, so ordinary typing never comes near this.
            if (tw->fpane().lock()->is_app_keypad()) {
                if (char final_byte = app_keypad_final(sym)) {
                    char seq[3] = { '\x1b', 'O', final_byte };
                    tw->fpane().pty.write_to_pty(seq, 3);
                    // SDL follows a keypad press with a text-input event
                    // carrying the digit. Both would reach the shell, so the
                    // text half is dropped -- scoped to the very next event,
                    // and only ever armed on a keypad key in this mode.
                    state->suppress_next_text_input = true;
                    continue;
                }
            }

            // Kitty keyboard protocol, if this pane's app negotiated it.
            // `continue` rather than `return`, so broadcasting still reaches
            // the remaining windows -- each pane carries its own flags and one
            // may be running a full-screen app while another is at a shell.
            std::string kitty_seq;
            if (kitty_keyboard::encode(kitty_key(state, event->key, true),
                                       tw->fpane().lock()->kbd_flags(), kitty_seq)) {
                tw->fpane().pty.write_to_pty(kitty_seq.data(), kitty_seq.size());
                // The key is fully reported; any text macOS follows it with
                // (Control plus a symbol, say) would be a second copy.
                state->suppress_next_text_input = true;
                continue;
            }

            // The macOS editing keys: Option and Command with the arrows and
            // delete keys (see key_bindings.hpp).
            if (const char* seq = key_bindings::editing_sequence(sym, mod)) {
                // A selection in the command line is what a delete key
                // removes, the same as plain Delete.
                if ((sym == SDLK_BACKSPACE || sym == SDLK_DELETE) && delete_selection_in_prompt(tw)) continue;
                // Command keys aren't counted as edits above, since most send
                // nothing; these do.
                if (mod & SDL_KMOD_GUI) tw->fpane().lock()->note_user_edit();
                tw->fpane().pty.write_to_pty(seq, std::strlen(seq));
                continue;
            }

            // Option as Meta: ESC, then what the key types without Option.
            // The text-input event macOS follows it with is dropped, or the
            // key would arrive twice.
            if (key_bindings::option_is_meta(state->option_as_meta, mod) &&
                !(mod & (SDL_KMOD_GUI | SDL_KMOD_CTRL))) {
                SDL_Keycode typed = SDL_GetKeyFromScancode(event->key.scancode,
                                                           mod & (SDL_KMOD_SHIFT | SDL_KMOD_CAPS), false);
                std::string meta_seq;
                if (key_bindings::meta_sequence(typed, meta_seq)) {
                    tw->fpane().pty.write_to_pty(meta_seq.data(), meta_seq.size());
                    state->suppress_next_text_input = true;
                    continue;
                }
            }

            if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) {
                const std::string& typed_line = submitted_line;
                
                // sinkdemo and sinksing play inside sink, but the shell still
                // runs the line -- the sinkdemo and sinksing on its PATH do
                // nothing (see pty_bridge.cpp) -- so it lands in history like
                // any command. The pane is the demo's from this moment, before
                // the shell answers, so the prompt it prints back is held
                // rather than flashing up ahead of the demo; the demo gives
                // the shell a fresh one when it ends.
                auto start_demo = [&](std::function<void()> body) {
                    if (tw->demo_thread.joinable()) tw->demo_thread.join();
                    tw->demo_pane = tw->focused;
                    tw->demo_running.store(true);
                    // Before the Enter: the pty reader drops the pane's output
                    // from here on, and the shell's next prompt is moments
                    // away. Left to the next frame, it was drawn into the demo.
                    tw->focused->demo_owned.store(true);
                    tw->focused->pty.demo_begin();  // see PTYBridge::demo_end
                    const char enter = '\r';
                    tw->fpane().pty.write_to_pty(&enter, 1);
                    tw->demo_thread = std::thread(std::move(body));
                };
                if (SinkDemo::is_demo_command(typed_line) && !SinkDemo::is_demo_running(tw)) {
                    start_demo([tw, state]() { SinkDemo::run_demo(tw, state); });
                } else if (SinkDemo::is_sing_command(typed_line) && !SinkDemo::is_demo_running(tw)) {
                    std::string song_name = SinkDemo::sing_argument(typed_line);
                    start_demo([tw, song_name]() { SinkDemo::run_sing(tw, song_name); });
                } else if (!SinkDemo::is_demo_command(typed_line) && !SinkDemo::is_sing_command(typed_line)) {
                    const char c = '\r';
                    tw->fpane().pty.write_to_pty(&c, 1);
                }
            } else if (sym == SDLK_BACKSPACE || sym == SDLK_DELETE) {
                bool handled = delete_selection_in_prompt(tw);
                if (!handled) {
                    if (sym == SDLK_DELETE) {
                        tw->fpane().pty.write_to_pty("\x1b[3~", 4); // Standard vt100 delete key sequence
                    } else {
                        const char c = '\x7f';
                        tw->fpane().pty.write_to_pty(&c, 1);
                    }
                }
            } else if (sym == SDLK_TAB) {
                const char c = '\t';
                tw->fpane().pty.write_to_pty(&c, 1);
            } else if (sym == SDLK_ESCAPE) {
                const char c = '\x1b';
                tw->fpane().pty.write_to_pty(&c, 1);
            } else if (sym == SDLK_UP || sym == SDLK_DOWN ||
                       sym == SDLK_RIGHT || sym == SDLK_LEFT) {
                // DECCKM: full-screen apps ask for the SS3 (ESC O x) form
                bool app_keys = tw->fpane().lock()->is_app_cursor_keys();
                char final_byte = (sym == SDLK_UP)    ? 'A'
                                : (sym == SDLK_DOWN)  ? 'B'
                                : (sym == SDLK_RIGHT) ? 'C' : 'D';
                char seq[3] = { '\x1b', app_keys ? 'O' : '[', final_byte };
                tw->fpane().pty.write_to_pty(seq, 3);
            } else if (mod & SDL_KMOD_CTRL) {
                if (sym >= SDLK_A && sym <= SDLK_Z) {
                    char control_char = static_cast<char>(sym - SDLK_A + 1);
                    tw->fpane().pty.write_to_pty(&control_char, 1);
                } else if (int byte = key_bindings::control_symbol_byte(sym); byte >= 0) {
                    const char control_char = static_cast<char>(byte);
                    tw->fpane().pty.write_to_pty(&control_char, 1);
                }
            }
        }
    } else if (event->type == SDL_EVENT_KEY_UP) {
        // Releases exist only for apps that asked for event reporting; with
        // the legacy encoding there is nothing to send and this is skipped
        // entirely, so ordinary typing is unaffected.
        if (!target_tw) return SDL_APP_CONTINUE;
        if (state->settings_ui.is_open() && SDL_GetKeyboardFocus() == state->settings_ui.get_window()) {
            return SDL_APP_CONTINUE;
        }
        if (target_tw->search_drawer_open) return SDL_APP_CONTINUE;

        std::vector<TerminalWindow*> release_targets;
        if (state->input_broadcasting) release_targets = state->windows;
        else release_targets.push_back(target_tw);

        for (auto* tw : release_targets) {
            std::string kitty_seq;
            if (kitty_keyboard::encode(kitty_key(state, event->key, false),
                                       tw->fpane().lock()->kbd_flags(), kitty_seq)) {
                tw->fpane().pty.write_to_pty(kitty_seq.data(), kitty_seq.size());
            }
        }
    } else if (event->type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        if (event->window.windowID == SDL_GetWindowID(target_tw->window)) {
            // Closing the window closes all of its tabs.
            const std::vector<TerminalWindow*> closing =
                target_tw->group ? target_tw->group->tabs : std::vector<TerminalWindow*>{ target_tw };
            bool quit = false;
            for (TerminalWindow* tw : closing) quit = close_terminal_window(state, tw);
            if (quit) return SDL_APP_SUCCESS;
        }
    } else if (event->type == SDL_EVENT_WINDOW_RESIZED) {
        if (event->window.windowID == SDL_GetWindowID(target_tw->window)) {
            int w = event->window.data1;
            int h = event->window.data2;
            if (w > 0 && h > 0) {
                // Every tab of the window, so the hidden ones' shells hear
                // of it too.
                const std::vector<TerminalWindow*> tabs =
                    target_tw->group ? target_tw->group->tabs : std::vector<TerminalWindow*>{ target_tw };
                for (TerminalWindow* tw : tabs) {
                    tw->pending_w = w;
                    tw->pending_h = h;
                    tw->has_pending_resize = true;
                    tw->last_resize_event_time = SDL_GetTicks();
                }
            }
        }
    } else if (event->type == SDL_EVENT_USER) {
        if (event->user.code == 1 || event->user.code == 3 || event->user.code == 18) {
            // 1: a video file picked in Settings. 18: a kind picked from the
            // background list ("pool" being the built-in video). 3: back to
            // the built-in video.
            char* path = event->user.code == 3 ? nullptr : (char*)event->user.data1;
            state->background = path ? std::string(path) : std::string("pool");
            // A file picked for "video" is kept as [video] file. A picture
            // picked there becomes an image background.
            if (event->user.code == 1 && path) {
                const bool picture = picture::looks_like_picture(state->background);
                (picture ? state->image_file : state->video_file) = state->background;
                state->background = picture ? "image" : "video";
            }
            config::PresetValues p = config::resolve_active(state->config.config());
            p.background = state->background;
            p.theme = state->theme_name;
            p.shader_file = state->shader_file;
            p.image_file = state->image_file;
            p.video_file = state->video_file;
            state->video_path = backdrop_of(state->background) == Backdrop::Video ? video_path_of(p) : std::string();
            for (auto* tw : state->windows) apply_background(state, tw, p);
            state->settings_ui.set_paths(background_display(state), state->font_path);
            save_config(state);
            // The shader kind with no file yet: ask for one.
            if (backdrop_of(state->background) == Backdrop::Shader && state->shader_file.empty()) {
                state->settings_ui.pick_shader_file();
            }
            if (backdrop_of(state->background) == Backdrop::Image && state->image_file.empty()) {
                state->settings_ui.pick_image_file();
            }
            if (strcasecmp(state->background.c_str(), "video") == 0 && state->video_file.empty()) {
                state->settings_ui.pick_video_file();
            }
            state->settings_ui.set_video_file(state->video_file);
            state->settings_ui.set_image_file(state->image_file);
    state->settings_ui.set_video_file(state->video_file);
    state->settings_ui.set_background_fit(state->background_fit);
    state->settings_ui.set_glass_roughness(state->glass_roughness);
            free(path);
        } else if (event->user.code == 22) { // A color from the color picker
            const int tag = static_cast<int>(reinterpret_cast<intptr_t>(event->user.data1));
            const uint32_t rgb = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(event->user.data2));
            const SDL_FColor c = { ((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, 1.0f };
            if (tag == SettingsUI::kTextColorTag) {
                state->text_color = hex_of(c);
            } else if (tag == 0) {
                state->background_color = hex_of(c);
            } else {
                config::StringList stops = current_gradient_hex(state);
                if (tag - 1 < static_cast<int>(stops.size())) {
                    stops[tag - 1] = hex_of(c);
                    state->gradient_colors = stops;
                }
            }
            save_config(state);
            apply_look_from_config(state);
        } else if (event->user.code == 26) { // The text color back to the theme's
            state->text_color.clear();
            save_config(state);
            apply_look_from_config(state);
        } else if (event->user.code == 23) { // The color background back to the theme's
            state->background_color.clear();
            save_config(state);
            apply_look_from_config(state);
        } else if (event->user.code == 24) { // A gradient stop added (+1) or removed (-1)
            const int delta = static_cast<int>(reinterpret_cast<intptr_t>(event->user.data1));
            config::StringList stops = current_gradient_hex(state);
            if (delta > 0 && stops.size() < 8) stops.push_back(stops.back());
            if (delta < 0 && stops.size() > 2) stops.pop_back();
            state->gradient_colors = stops;
            save_config(state);
            apply_look_from_config(state);
        } else if (event->user.code == 25) { // The gradient's angle
            state->gradient_angle = static_cast<double>(reinterpret_cast<intptr_t>(event->user.data1));
            save_config(state);
            apply_look_from_config(state);
        } else if (event->user.code == 21) { // Video and image fit, from Settings
            char* fit = (char*)event->user.data1;
            state->background_fit = fit;
            for (auto* tw : state->windows) tw->background_fit = state->background_fit;
            save_config(state);
            free(fit);
        } else if (event->user.code == 20) { // A picture picked for the image background
            char* path = (char*)event->user.data1;
            state->image_file = path;
            state->background = "image";
            config::PresetValues p = config::resolve_active(state->config.config());
            p.background = state->background;
            p.theme = state->theme_name;
            p.shader_file = state->shader_file;
            p.image_file = state->image_file;
            p.video_file = state->video_file;
            state->video_path.clear();
            for (auto* tw : state->windows) apply_background(state, tw, p);
            state->settings_ui.set_paths(background_display(state), state->font_path);
            state->settings_ui.set_image_file(state->image_file);
    state->settings_ui.set_video_file(state->video_file);
    state->settings_ui.set_background_fit(state->background_fit);
    state->settings_ui.set_glass_roughness(state->glass_roughness);
            save_config(state);
            free(path);
        } else if (event->user.code == 19) { // A .frag picked for the shader background
            char* path = (char*)event->user.data1;
            state->shader_file = path;
            state->background = "shader";
            config::PresetValues p = config::resolve_active(state->config.config());
            p.background = state->background;
            p.theme = state->theme_name;
            p.shader_file = state->shader_file;
            p.image_file = state->image_file;
            p.video_file = state->video_file;
            state->video_path.clear();
            for (auto* tw : state->windows) apply_background(state, tw, p);
            state->settings_ui.set_paths(background_display(state), state->font_path);
            state->settings_ui.set_shader_file(state->shader_file);
    state->settings_ui.set_image_file(state->image_file);
    state->settings_ui.set_video_file(state->video_file);
    state->settings_ui.set_background_fit(state->background_fit);
    state->settings_ui.set_glass_roughness(state->glass_roughness);
            save_config(state);
            free(path);
        } else if (event->user.code == 2) { // Font selected
            char* path = (char*)event->user.data1;
            std::cout << "Settings Event: font changed: " << path << std::endl;

            std::string new_font_path = path;
            state->font_path = new_font_path;

            for (auto* tw : state->windows) {
                tw->font_path = new_font_path;
                if (tw->font_manager.load_font(tw->renderer, new_font_path, tw->font_size * tw->display_scale, false)) {
                    tw->cell_w = (tw->font_manager.get_cell_width() / tw->display_scale) + 1.0f;
                    tw->cell_h = (tw->font_manager.get_cell_height() / tw->display_scale) - 0.8f;

                    layout_panes(state, tw);
                }
            }

            state->settings_ui.set_paths(background_display(state), state->font_path);
            save_config(state);
            free(path);
        } else if (event->user.code == 4) { // Typing effect toggle
            bool anim = (bool)(intptr_t)event->user.data1;
            std::cout << "Settings Event: typing effect toggled: " << (anim ? "ON" : "OFF") << std::endl;
            state->animated_typing = anim;
            for (auto* tw : state->windows) {
                tw->animated_typing = anim;
                if (!tw->animated_typing) {
                    if (!tw->fpane().animation_buffer.empty()) {
                        tw->fpane().lock().parse(tw->fpane().animation_buffer.data(), tw->fpane().animation_buffer.size());
                        tw->fpane().animation_buffer.clear();
                    }
                }
            }
            save_config(state);
        } else if (event->user.code == 5) { // Input broadcasting toggle
            bool broadcast = (bool)(intptr_t)event->user.data1;
            std::cout << "Settings Event: input broadcasting toggled: " << (broadcast ? "ON" : "OFF") << std::endl;
            set_input_broadcasting(state, broadcast);
        } else if (event->user.code == 10) { // Preset picked: it, as saved, dropping any edits
            char* name = (char*)event->user.data1;
            std::cout << "Settings Event: switched to preset '" << name << "'" << std::endl;
            state->config.clear_edits();
            state->config.set_global("preset", config::Value(std::string(name)));
            apply_preset_to_state_and_windows(state, config::resolve_active(state->config.config()));
            sync_settings_ui_from_state(state);
            free(name);
        } else if (event->user.code == 11) { // New preset: the current look, saved under a name
            char* name = (char*)event->user.data1;
            std::cout << "Settings Event: new preset '" << name << "'" << std::endl;
            const std::string created = state->config.save_as_preset(name);
            for (auto* tw : state->windows) {
                if (tw->preset_name == state->active_preset_name) tw->preset_name = created;
            }
            state->active_preset_name = created;  // the look itself is unchanged
            sync_settings_ui_from_state(state);
            free(name);
        } else if (event->user.code == 12) { // Save edits into the active preset
            std::cout << "Settings Event: saving edits into preset '" << state->active_preset_name << "'" << std::endl;
            state->config.save_edits();  // built-ins refuse
            sync_settings_ui_from_state(state);
        } else if (event->user.code == 13) { // Rename active preset
            char* name = (char*)event->user.data1;
            std::cout << "Settings Event: renaming preset '" << state->active_preset_name << "' to '" << name << "'" << std::endl;
            if (state->config.rename_preset(state->active_preset_name, name)) {
                for (auto* tw : state->windows) {
                    if (tw->preset_name == state->active_preset_name) tw->preset_name = name;
                }
                state->active_preset_name = name;  // look and feel are unchanged
            }
            sync_settings_ui_from_state(state);
            free(name);
        } else if (event->user.code == 14) { // Delete active preset
            std::cout << "Settings Event: deleting preset '" << state->active_preset_name << "'" << std::endl;
            if (state->config.remove_preset(state->active_preset_name)) {  // built-ins refuse
                const config::Config& c = state->config.config();
                apply_preset_to_state_and_windows(state, config::resolve_active(c));
            }
            sync_settings_ui_from_state(state);
        } else if (event->user.code == 17) { // Theme picked in Settings
            char* name = (char*)event->user.data1;
            state->theme_name = name;
            // The active preset's colors under the new theme, keeping its
            // own color overrides, for every window -- as the other Settings
            // controls do.
            config::PresetValues p = config::resolve_active(state->config.config());
            p.theme = state->theme_name;
            state->color_scheme = scheme_for(p);
            p.background = state->background;
            for (auto* tw : state->windows) {
                tw->color_scheme = state->color_scheme;
                for (Pane* pane : all_panes(tw)) pane->lock()->set_color_scheme(tw->color_scheme);
                apply_background(state, tw, p);  // the gradient and gel follow the theme
            }
            save_config(state);
            state->settings_ui.set_themes(themes::names(), state->theme_name);
            push_look_to_settings(state);
            free(name);
        } else if (event->user.code == 15) { // File menu: New Window with Preset
            char* name = (char*)event->user.data1;
            std::cout << "Menu Event: new window with preset '" << name << "'" << std::endl;
            config::PresetValues p = config::resolve_preset(state->config.config(), name);
            TerminalWindow* tw = create_terminal_window(state, nullptr, &p);
            if (tw) {
                state->windows.push_back(tw);
                state->active_window = tw;
            }
            free(name);
        } else if (event->user.code == kCloseTabEvent) {
            // Only if it's still open: two closes can be queued for one tab.
            TerminalWindow* tab = static_cast<TerminalWindow*>(event->user.data1);
            if (std::find(state->windows.begin(), state->windows.end(), tab) != state->windows.end() &&
                close_terminal_window(state, tab)) {
                return SDL_APP_SUCCESS;
            }
        } else if (event->user.code == 16) { // File menu: New Tab with Preset
            char* name = (char*)event->user.data1;
            std::cout << "Menu Event: new tab with preset '" << name << "'" << std::endl;
            config::PresetValues p = config::resolve_preset(state->config.config(), name);
            SDL_Window* parent_win = state->active_window ? state->active_window->window : nullptr;
            TerminalWindow* tw = create_terminal_window(state, parent_win, &p);
            if (tw) {
                state->windows.push_back(tw);
                state->active_window = tw;
            }
            free(name);
        }
    }

    return SDL_APP_CONTINUE;
}

static void render_crt_effects(SDL_Renderer* renderer, int width, int height, float scale) {
    if (scale <= 0.0f) scale = 1.0f;
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

    // 1. EasyMode Authentic Retro Scanlines (240 TV line density)
    float scanline_pitch = 6.0f * scale; // 6pt pitch = ~240 scanlines across screen
    float scanline_h = 2.2f * scale;     // 2.2pt dark scanline width
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 75); // 30% dark scanline opacity
    for (float y = 0.0f; y < height; y += scanline_pitch) {
        SDL_FRect line_rect = { 0.0f, y, static_cast<float>(width), scanline_h };
        SDL_RenderFillRect(renderer, &line_rect);
    }

    // 2. EasyMode RGB Aperture Grille Triads (7.5pt triad width)
    float stripe_w = 2.5f * scale;
    float triad_w = stripe_w * 3.0f;
    for (float x = 0.0f; x < width; x += triad_w) {
        // Red subpixel column
        SDL_SetRenderDrawColor(renderer, 255, 60, 60, 10);
        SDL_FRect r_rect = { x, 0.0f, stripe_w, static_cast<float>(height) };
        SDL_RenderFillRect(renderer, &r_rect);

        // Green subpixel column
        SDL_SetRenderDrawColor(renderer, 60, 255, 60, 10);
        SDL_FRect g_rect = { x + stripe_w, 0.0f, stripe_w, static_cast<float>(height) };
        SDL_RenderFillRect(renderer, &g_rect);

        // Blue subpixel column
        SDL_SetRenderDrawColor(renderer, 60, 120, 255, 10);
        SDL_FRect b_rect = { x + stripe_w * 2.0f, 0.0f, stripe_w, static_cast<float>(height) };
        SDL_RenderFillRect(renderer, &b_rect);
    }

    // 3. EasyMode Phosphor Luminescence & Gamma Warmth
    SDL_SetRenderDrawColor(renderer, 255, 240, 210, 8); // Soft warm phosphor glow
    SDL_FRect screen_rect = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
    SDL_RenderFillRect(renderer, &screen_rect);
}

// Broadcast mode sends typing to the focused pane of every window, so it
// has to be impossible to forget it's on. Every sign of it is switched here,
// together, whether from the settings window or Window > Broadcast Input:
// the settings button, the menu checkmark, the Dock badge, and -- through
// sync_window_title() and render_broadcast_marker() each frame -- a warning
// in front of every window title and an outline round every receiving pane.
static void set_input_broadcasting(AppState* state, bool on) {
    state->input_broadcasting = on;
    state->settings_ui.set_broadcasting(on);
    set_broadcast_menu_checked(on);
    set_dock_badge(on ? "\u26A0\uFE0E" : nullptr);
}

// The window's title, with the broadcast warning in front of it while
// typing goes everywhere. Checked each frame rather than at each change, so
// windows opened while broadcasting get it too.
static void sync_window_title(AppState* state, TerminalWindow* tw) {
    std::string want = state->input_broadcasting ? "\u26A0\uFE0E broadcasting \u00B7 " + tw->shell_title
                                                 : tw->shell_title;
    tw->shown_title = want;  // what its tab says
    // The window's title is its shown tab's.
    TabGroup* group = tw->group.get();
    if (tab_is_shown(tw) && (!group || group->title != want)) {
        SDL_SetWindowTitle(tw->window, want.c_str());
        if (group) group->title = want;
    }
}

// The outline and "broadcasting" tag on a pane receiving broadcast input,
// in coral: warm enough to stand out from the water colours and whatever
// video is behind the text, without reading as an error. Drawn after the
// CRT pass so it stays crisp.
static void render_broadcast_marker(TerminalWindow* tw, const Pane& pane) {
    SDL_Renderer* r = tw->renderer;
    const float s = tw->display_scale;
    const SDL_FRect area = { pane.rect.x * s, pane.rect.y * s, pane.rect.w * s, pane.rect.h * s };
    const float edge = 2.0f * s;
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 255, 122, 89, 235);
    const SDL_FRect sides[4] = {
        { area.x, area.y, area.w, edge },
        { area.x, area.y + area.h - edge, area.w, edge },
        { area.x, area.y, edge, area.h },
        { area.x + area.w - edge, area.y, edge, area.h },
    };
    SDL_RenderFillRects(r, sides, 4);

    // The tag, in the top right corner
    const std::string label = "broadcasting";
    const float cell_w = tw->font_manager.get_cell_width();
    const float pad = 6.0f * s;
    const float tag_w = label.size() * cell_w + 2.0f * pad;
    const float tag_h = tw->font_manager.get_cell_height() + pad;
    const SDL_FRect tag = { area.x + area.w - tag_w - edge, area.y + edge, tag_w, tag_h };
    SDL_RenderFillRect(r, &tag);

    float x = tag.x + pad;
    const float y = tag.y + pad / 2.0f;
    for (char ch : label) {
        const GlyphInfo* g = tw->font_manager.get_glyph(r, static_cast<char32_t>(ch));
        if (g) {
            SDL_FRect src = g->src_rect;
            SDL_FRect dst = { x, y, g->src_rect.w, g->src_rect.h };
            SDL_SetTextureColorMod(tw->font_manager.get_atlas_texture(), 30, 14, 10);
            SDL_RenderTexture(r, tw->font_manager.get_atlas_texture(), &src, &dst);
        }
        x += cell_w;
    }
    SDL_SetTextureColorMod(tw->font_manager.get_atlas_texture(), 255, 255, 255);
}

#if defined(SINK_OWN_TITLE_BAR)
// The TerminalWindow behind an SDL window, or null.
static TerminalWindow* terminal_window_for(AppState* state, SDL_Window* window) {
    for (TerminalWindow* tw : state->windows) {
        if (tw->window == window) return tw;
    }
    return nullptr;
}

// The tabs of `tw`'s window, in the strip's order, and which is showing:
// the group's own, where tabs share a window, or the windows win_frame groups
// (Windows, for now; an entry is null for a window sink hasn't listed yet).
static std::vector<TerminalWindow*> window_tabs(AppState* state, TerminalWindow* tw, int* selected = nullptr) {
#if defined(SINK_SHARED_TAB_WINDOWS)
    (void)state;
    if (selected) *selected = tw->group->selected;
    return tw->group->tabs;
#else
    std::vector<TerminalWindow*> tabs;
    for (SDL_Window* w : win_frame::tabs_of(tw->window, selected)) tabs.push_back(terminal_window_for(state, w));
    return tabs;
#endif
}

// Shows the index-th tab (0-based) of `tw`'s window.
static void select_window_tab(AppState* state, TerminalWindow* tw, int index) {
#if defined(SINK_SHARED_TAB_WINDOWS)
    if (index != tw->group->selected) show_tab(state, tw->group.get(), index);
#else
    (void)state;
    win_frame::select_tab(tw->window, index);
#endif
}

// Moves a tab along `tw`'s window's strip; the one showing stays showing.
static void move_window_tab(TerminalWindow* tw, int from, int to) {
#if defined(SINK_SHARED_TAB_WINDOWS)
    std::vector<TerminalWindow*>& tabs = tw->group->tabs;
    const int n = static_cast<int>(tabs.size());
    if (from < 0 || from >= n || to < 0 || to >= n || from == to) return;
    TerminalWindow* shown = tw->group->shown();
    TerminalWindow* moving = tabs[from];
    tabs.erase(tabs.begin() + from);
    tabs.insert(tabs.begin() + to, moving);
    tw->group->selected = static_cast<int>(std::find(tabs.begin(), tabs.end(), shown) - tabs.begin());
#else
    win_frame::move_tab(tw->window, from, to);
#endif
}

// What a tab says for a window title. Console programs on Windows often set
// their title to their own full path (PowerShell starts as
// C:\WINDOWS\System32\WindowsPowerShell\v1.0\powershell.exe); a tab shows
// just the program's name for that. Any other title is kept as it is.
static std::string tab_title(const std::string& title) {
#if !defined(_WIN32)
    return title;
#else
    const bool absolute = title.size() > 3 && title[1] == ':' && (title[2] == '\\' || title[2] == '/');
    const bool exe = title.size() > 4 && _stricmp(title.c_str() + title.size() - 4, ".exe") == 0;
    if (!absolute || !exe) return title;
    const size_t sep = title.find_last_of("\\/");
    return title.substr(sep + 1, title.size() - sep - 1 - 4);
#endif
}

// sink's title bar (title_bar.hpp): lays it out, tells the window manager
// which parts are which (win_frame.hpp), and draws it.
static void render_title_bar(AppState* state, TerminalWindow* tw) {
    const float strip = get_top_offset_pts(tw);
    if (strip <= 0.0f) {  // full screen
        win_frame::set_layout(tw->window, 0.0f, {}, {}, {}, {});
        return;
    }
    const float s = tw->display_scale;

    // Mona Sans, like Settings, at 12pt; loaded again whenever the renderer
    // (HDR text rebuilds it) or the display density changes.
    const float font_px = 12.0f * s;
    if (tw->title_font_renderer != tw->renderer || tw->title_font_px != font_px) {
        tw->title_font.cleanup();
        // Regular (Mona Sans's third named style, 400): the font opens at its
        // first, ExtraLight, which is faint over the moving backgrounds;
        // Settings' Medium is heavier than a title bar wants.
        if (!tw->title_font.load_font(tw->renderer, get_bundle_resource_path("MonaSans-VariableFont.ttf"), font_px,
                                      false, 3)) {
            tw->title_font.load_font(tw->renderer, resolve_default_font_path(), font_px);
        }
        tw->title_font_renderer = tw->renderer;
        tw->title_font_px = font_px;
    }

    title_bar::Model m;
    int w = 0, h = 0;
    window_size_pts(tw->window, &w, &h);
    m.width = static_cast<float>(w);
    m.height = strip;
    for (const TerminalWindow* t : window_tabs(state, tw, &m.selected)) {
        m.tab_titles.push_back(t ? tab_title(t->shown_title) : std::string("sink"));
    }
    m.focused = (SDL_GetWindowFlags(tw->window) & SDL_WINDOW_INPUT_FOCUS) != 0;
    m.maximized = win_frame::is_maximized(tw->window);
    m.caption_hovered = win_frame::hovered(tw->window);
    m.caption_pressed = win_frame::pressed(tw->window);

    tw->title_layout = title_bar::layout(m);
    const title_bar::Layout& l = tw->title_layout;
    std::vector<SDL_FRect> interactive = { l.menu, l.new_tab };
    interactive.insert(interactive.end(), l.tabs.begin(), l.tabs.end());
    win_frame::set_layout(tw->window, strip, l.minimize, l.maximize, l.close, interactive);

    float mx = -1.0f, my = -1.0f;
    if (SDL_GetMouseFocus() == tw->window) mouse_state_pts(&mx, &my);
    SDL_SetRenderViewport(tw->renderer, nullptr);
    SDL_SetRenderClipRect(tw->renderer, nullptr);
    title_bar::draw(tw->renderer, tw->title_font, m, l, s, mx, my);

    // The menu, over everything.
    title_bar::menu_layout(tw->menu, tw->renderer, tw->title_font, s, m.width, static_cast<float>(h));
    title_bar::draw_menu(tw->renderer, tw->title_font, tw->menu, s);
}

// A tab being dragged along the strip, from when it's pressed. Each tab is
// a window, and pressing one shows it, so the rest of the drag may arrive
// at the window that was showing before (it keeps the mouse captured): any
// window of the group will do, since they're all in one place.
struct TabDrag {
    bool active = false;
    TerminalWindow* tab = nullptr;  // any tab of the group, when it started
    int index = -1;                // where the dragged tab is now
    float press_x = 0.0f;
};
static TabDrag g_tab_drag;

// Closes the index-th tab of `tw`'s group, through an event, so it happens
// after the click that asked for it is done with the tab. Where each tab is
// a window, the same event as closing that window, so it goes the way every
// other close does.
static void close_tab_at(AppState* state, TerminalWindow* tw, int index) {
    const std::vector<TerminalWindow*> tabs = window_tabs(state, tw);
    if (index < 0 || index >= static_cast<int>(tabs.size()) || !tabs[index]) return;
    SDL_Event e{};
#if defined(SINK_SHARED_TAB_WINDOWS)
    e.type = SDL_EVENT_USER;
    e.user.code = kCloseTabEvent;
    e.user.data1 = tabs[index];
#else
    e.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
    e.window.windowID = SDL_GetWindowID(tabs[index]->window);
#endif
    SDL_PushEvent(&e);
}

// A click in the title bar's own controls (Windows sends the rest of the
// strip -- dragging, the caption buttons -- to the window manager instead).
static void click_title_bar(AppState* state, TerminalWindow* tw, float x, float y) {
    int tab = -1;
    switch (title_bar::hit(tw->title_layout, x, y, &tab)) {
    case title_bar::Hit::NewTab:
        state->active_window = tw;
        set_new_tab_requested(true);
        break;
    case title_bar::Hit::Tab:
        select_window_tab(state, tw, tab);
        g_tab_drag = { true, tw, tab, x };  // it may become a drag (tab_strip_event)
        break;
    case title_bar::Hit::TabClose:
        close_tab_at(state, tw, tab);
        break;
    case title_bar::Hit::Menu: {
        const SDL_FRect& b = tw->title_layout.menu;
        title_bar::open_menu(tw->menu, menu_items(state), { b.x, b.y + b.h + 4 });
        break;
    }
    case title_bar::Hit::None:
        break;
    }
}

// The strip's tabs, beyond clicks: a middle click closes one, as in every
// browser, and a pressed tab can be dragged to another place. True when the
// event was for that and goes no further.
static bool tab_strip_event(AppState* state, TerminalWindow* tw, SDL_Event* event) {
    if (!tw) return false;
    if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN && event->button.button == SDL_BUTTON_MIDDLE &&
        event->button.y < get_top_offset_pts(tw)) {
        int tab = -1;
        const title_bar::Hit hit = title_bar::hit(tw->title_layout, event->button.x, event->button.y, &tab);
        if ((hit == title_bar::Hit::Tab || hit == title_bar::Hit::TabClose) &&
            window_tabs(state, tw).size() > 1) {
            close_tab_at(state, tw, tab);
            return true;
        }
        return false;
    }
    if (!g_tab_drag.active) return false;
    if (event->type == SDL_EVENT_MOUSE_BUTTON_UP && event->button.button == SDL_BUTTON_LEFT) {
        g_tab_drag.active = false;
        return false;
    }
    if (event->type != SDL_EVENT_MOUSE_MOTION) return false;
    // Still the same strip: the tab it started on may have closed since, so
    // it's looked for rather than followed.
    bool same_strip = false;
    for (const TerminalWindow* t : window_tabs(state, tw)) same_strip = same_strip || t == g_tab_drag.tab;
    if (!(event->motion.state & SDL_BUTTON_LMASK) || !same_strip) {
        g_tab_drag.active = false;  // let go somewhere sink didn't see, or another window
        return false;
    }
    if (std::fabs(event->motion.x - g_tab_drag.press_x) < 6.0f) return true;  // a click, so far
    // Over another tab's slot: the dragged tab moves there, and the others
    // close up behind it.
    const std::vector<SDL_FRect>& slots = tw->title_layout.tabs;
    for (int i = 0; i < static_cast<int>(slots.size()); ++i) {
        const SDL_FRect& s = slots[i];
        if (event->motion.x >= s.x && event->motion.x < s.x + s.w && i != g_tab_drag.index) {
            move_window_tab(tw, g_tab_drag.index, i);
            g_tab_drag.index = i;
            break;
        }
    }
    return true;
}

// ---- the menu (title_bar.hpp) ---------------------------------------------------

static title_bar::MenuItem menu_item(const AppState* state, const char* label, const char* action,
                                     bool checked = false, bool enabled = true) {
    title_bar::MenuItem item;
    item.label = label;
    item.action = action;
    item.checked = checked;
    item.enabled = enabled;
    // The key it's on now, as [keybindings] has it.
    if (std::optional<keybindings::Chord> k = keybindings::key_for(state->bindings, action)) {
        item.shortcut = keybindings::label(*k);
    }
    return item;
}

static title_bar::MenuItem submenu(const char* label, std::vector<title_bar::MenuItem> items) {
    title_bar::MenuItem item;
    item.label = label;
    item.submenu = std::move(items);
    return item;
}

// The shells installed here, each opening a new tab running it: the menu's
// New Tab with Shell, and what right-clicking the title bar's + shows.
static std::vector<title_bar::MenuItem> shell_menu_items() {
    std::vector<title_bar::MenuItem> items;
    for (const PTYBridge::ShellChoice& shell : PTYBridge::installed_shells()) {
        title_bar::MenuItem item;
        item.label = shell.label;
        item.action = "shell_tab:" + shell.label;
        items.push_back(item);
    }
    return items;
}

// macOS's menu bar -- File, Edit, View, Window -- in a list short enough
// for a small window: what's used most at the top, the rest grouped as
// the menu bar groups it.
static std::vector<title_bar::MenuItem> menu_items(AppState* state) {
    const title_bar::MenuItem separator;
    title_bar::MenuItem tab_with, window_with;
    tab_with.label = "New Tab with Preset";
    window_with.label = "New Window with Preset";
    for (const std::string& name : current_preset_names()) {
        title_bar::MenuItem t;
        t.label = name;
        t.action = "preset_tab:" + name;
        t.checked = name == state->active_preset_name;
        tab_with.submenu.push_back(t);
        t.action = "preset_window:" + name;
        window_with.submenu.push_back(t);
    }
    tab_with.enabled = !tab_with.submenu.empty();
    window_with.enabled = !window_with.submenu.empty();
    title_bar::MenuItem shell_tab = submenu("New Tab with Shell", shell_menu_items());
    shell_tab.enabled = !shell_tab.submenu.empty();

    std::vector<title_bar::MenuItem> items = {
        menu_item(state, "New Tab", "new_tab"),
        menu_item(state, "New Window", "new_window"),
        shell_tab,
        tab_with,
        window_with,
        separator,
        submenu("Edit", {
            menu_item(state, "Copy", "copy"),
            menu_item(state, "Paste", "paste"),
            menu_item(state, "Select All", "select_all"),
            separator,
            menu_item(state, "Find…", "find"),
            menu_item(state, "Clear Screen", "clear_screen"),
        }),
        submenu("View", {
            menu_item(state, "Bigger", "font_bigger"),
            menu_item(state, "Smaller", "font_smaller"),
            menu_item(state, "Default Size", "font_default"),
            separator,
            menu_item(state, "Full Screen", "full_screen"),
        }),
        submenu("Panes", {
            menu_item(state, "Split Right", "split_right"),
            menu_item(state, "Split Down", "split_down"),
            menu_item(state, "Zoom Pane", "zoom_pane"),
            separator,
            menu_item(state, "Next Pane", "next_pane"),
            menu_item(state, "Previous Pane", "previous_pane"),
            menu_item(state, "Broadcast Input", "broadcast_input", state->input_broadcasting),
            separator,
            menu_item(state, "Close Pane", "close_pane"),
        }),
        separator,
        menu_item(state, "Settings…", "settings"),
        menu_item(state, "Print…", "print"),
        menu_item(state, "Close Tab", "close_tab"),
        menu_item(state, "Exit", "exit"),
    };
#if defined(_WIN32)
    // Only a packaged sink can update itself (win_update.cpp).
    if (win_update::available()) {
        items.insert(items.end() - 1, menu_item(state, "Check for Updates…", "check_for_updates"));
    }
#endif
    return items;
}

static void run_menu_action(AppState* state, TerminalWindow* tw, const std::string& action) {
    if (action.empty()) return;
    state->active_window = tw;  // what the request flags act on
    for (const auto& [prefix, code] : { std::pair<const char*, int>{ "preset_tab:", 16 },
                                        std::pair<const char*, int>{ "preset_window:", 15 } }) {
        const size_t n = std::strlen(prefix);
        if (action.compare(0, n, prefix) == 0) {
            // The macOS menu's event (see its handler in SDL_AppEvent).
            SDL_Event ev{};
            ev.type = SDL_EVENT_USER;
            ev.user.code = code;
#if defined(_WIN32)
            ev.user.data1 = _strdup(action.c_str() + n);
#else
            ev.user.data1 = strdup(action.c_str() + n);
#endif
            SDL_PushEvent(&ev);
            return;
        }
    }
    if (action.rfind("shell_tab:", 0) == 0) {
        const std::string label = action.substr(std::strlen("shell_tab:"));
        for (const PTYBridge::ShellChoice& shell : PTYBridge::installed_shells()) {
            if (shell.label == label) {
                g_next_shell = shell;
                set_new_tab_requested(true);
                break;
            }
        }
        return;
    }
#if defined(_WIN32)
    if (action == "check_for_updates") {
        win_update::check_now();
        return;
    }
#endif
    if (action == "exit") {
        SDL_Event ev{};
        ev.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&ev);
        return;
    }
    keybindings::Binding b;
    b.action = action;
    run_binding(state, tw, b);
}

// An event while `tw`'s menu is open. True when the menu took it.
static bool route_menu_event(AppState* state, TerminalWindow* tw, SDL_Event* event, SDL_WindowID win_id) {
    const bool here = tw->window && win_id == SDL_GetWindowID(tw->window);
    switch (event->type) {
    case SDL_EVENT_MOUSE_MOTION:
        if (here) title_bar::menu_pointer(tw->menu, event->motion.x, event->motion.y);
        return here;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (!here) {
            title_bar::close_menu(tw->menu);
            return false;
        }
        // A click outside the menu closes it and goes no further: it was
        // for dismissing the menu, not for the terminal (or the menu
        // button, which would open it again).
        run_menu_action(state, tw, title_bar::menu_click(tw->menu, event->button.x, event->button.y));
        return true;
    case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_WHEEL:
        return here;
    case SDL_EVENT_KEY_DOWN:
        if (!here) return false;
        run_menu_action(state, tw, title_bar::menu_key(tw->menu, event->key.key));
        return true;
    case SDL_EVENT_KEY_UP:
    case SDL_EVENT_TEXT_INPUT:
        return here;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_MOVED:
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_MINIMIZED:
        if (here) title_bar::close_menu(tw->menu);
        return false;
    default:
        return false;
    }
}
#endif

static void render_search_drawer(TerminalWindow* tw, int width, int height) {
    if (!tw->search_drawer_open) return;

    SDL_Renderer* r = tw->renderer;
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);

    float panel_w = std::min(450.0f, width - 40.0f);
    float panel_h = 38.0f;
    float panel_x = width - panel_w - 20.0f;
    float panel_y = 12.0f;

    // Background Card
    SDL_FRect bg_rect = { panel_x, panel_y, panel_w, panel_h };
    SDL_SetRenderDrawColor(r, 12, 16, 24, 235);
    SDL_RenderFillRect(r, &bg_rect);

    // Cyan Border
    SDL_SetRenderDrawColor(r, 0, 200, 255, 180);
    SDL_RenderRect(r, &bg_rect);

    // Label & Input text
    std::string text = "Find: " + tw->search_input_text + "_";
    int count = tw->fpane().lock()->get_search_match_count();
    int idx = tw->fpane().lock()->get_current_search_index();

    std::string match_info;
    if (tw->search_input_text.empty()) {
        match_info = "";
    } else if (count == 0) {
        match_info = "[0 matches]";
    } else {
        match_info = "[" + std::to_string(idx + 1) + "/" + std::to_string(count) + "]";
    }

    float cell_w = tw->font_manager.get_cell_width();
    float text_x = panel_x + 12.0f;
    float text_y = panel_y + 10.0f;

    for (char ch : text) {
        const GlyphInfo* g = tw->font_manager.get_glyph(r, static_cast<char32_t>(ch));
        if (g) {
            SDL_FRect src = g->src_rect;
            SDL_FRect dst = { text_x, text_y, g->src_rect.w, g->src_rect.h };
            SDL_SetTextureColorMod(tw->font_manager.get_atlas_texture(), 255, 255, 255);
            SDL_RenderTexture(r, tw->font_manager.get_atlas_texture(), &src, &dst);
        }
        text_x += cell_w;
    }

    if (!match_info.empty()) {
        float info_x = panel_x + panel_w - (match_info.length() * cell_w) - 14.0f;
        for (char ch : match_info) {
            const GlyphInfo* g = tw->font_manager.get_glyph(r, static_cast<char32_t>(ch));
            if (g) {
                SDL_FRect src = g->src_rect;
                SDL_FRect dst = { info_x, text_y, g->src_rect.w, g->src_rect.h };
                SDL_SetTextureColorMod(tw->font_manager.get_atlas_texture(), 0, 230, 255);
                SDL_RenderTexture(r, tw->font_manager.get_atlas_texture(), &src, &dst);
            }
            info_x += cell_w;
        }
    }
}

// Removes the bracketed-paste markers from text about to be sent *inside* a
// bracketed paste.
//
// Bracketed paste is what stops pasted newlines from being run as commands:
// the shell sees ESC[200~ ... ESC[201~ and treats everything between as
// literal text. That guarantee only holds if the payload cannot contain the
// terminator itself. Pasting content that embeds ESC[201~ would otherwise end
// the paste early, and every byte after it -- newlines included -- would be
// handled as if the user had typed it, so the tail of the clipboard runs as
// commands.
//
// That is reachable without the user pasting anything unusual: OSC 52 lets any
// output sink displays set the clipboard, so a cat'd file or a compromised
// host on the far end of an ssh session can plant the payload and wait for the
// next Cmd+V. ESC[200~ goes too -- it cannot end the paste, but leaving it
// lets a payload nest a second start marker and desynchronise shells that
// count them.
static std::string strip_paste_markers(const char* text, size_t len) {
    static const std::string kMarkers[] = { "\x1b[200~", "\x1b[201~" };
    std::string out(text, len);
    // Removing a marker splices its neighbours together, and those halves can
    // spell a *new* marker that was not in the original text
    // ("ESC[2" + "ESC[201~" + "01~" leaves "ESC[201~" behind). So this runs to
    // a fixed point rather than in one pass. It terminates: every iteration
    // that changes anything makes the string strictly shorter.
    bool changed = true;
    while (changed) {
        changed = false;
        for (const std::string& marker : kMarkers) {
            size_t at;
            while ((at = out.find(marker)) != std::string::npos) {
                out.erase(at, marker.size());
                changed = true;
            }
        }
    }
    return out;
}

// Text into a pane as a paste, as Cmd+V does: inside bracketed-paste markers
// when the program has asked for them, so the shell takes it as typed text
// and doesn't run anything in it.
static void paste_into_pane(Pane& pane, const std::string& text) {
    // The pasted text moves what's after it, so a highlight left in place
    // would be over something else.
    pane.lock()->clear_selection();
    pane.lock()->note_user_edit();
    if (pane.lock()->is_bracketed_paste_active()) {
        // The payload has its own markers stripped first, or it could close
        // the bracket early and escape it -- see strip_paste_markers.
        std::string body = strip_paste_markers(text.data(), text.size());
        pane.pty.write_to_pty("\x1b[200~", 6);
        pane.pty.write_to_pty(body.data(), body.size());
        pane.pty.write_to_pty("\x1b[201~", 6);
    } else {
        pane.pty.write_to_pty(text.data(), text.size());
    }
}


// How long a resize has to stop before the final layout is taken as done.
static constexpr Uint64 kResizeSettleMs = 100;

// How long a window size has to hold before a shell at its command line is
// told about it. See layout_pane_node(). Long enough to span the gap between
// frames of a drag, short enough that the prompt reflows as soon as the
// mouse stops.
static constexpr Uint64 kPtyResizeSettleMs = 120;

// After that size is sent, how long the cursor stays hidden while the shell
// redraws its line. A redraw takes a millisecond or two; this only has to
// outlast a frame or so of it.
static constexpr Uint64 kPtyRedrawGraceMs = 60;

// Reads a pane's pty output, parses what it can, and sends what the parser
// owes back: replies to queries, the title, OSC 52 clipboard writes. Called
// once per pane every frame, and between frames when the pty reader wakes the
// main thread (see wait_for_next_frame), so a program asking the terminal
// something is answered at once instead of at the next frame. `max_bytes`
// limits the between-frames calls to small output; returns false when a pane
// had more pending than that and was left for the frame.
static bool drain_pane_output(TerminalWindow* tw, Pane* pane_ptr, size_t max_bytes) {
    Pane& pane = *pane_ptr;
    bool demo_owns_pane = SinkDemo::is_demo_running(tw) && pane_ptr == &tw->demo_target();

    if (pane.reader_parses) {
        // The reader thread parses and replies; tell it what it can't see.
        // (Whether a demo owns the pane is set when the demo starts and ends,
        // not here: a frame late either way loses or misplaces the prompt.)
        pane.typing_animation.store(tw->animated_typing, std::memory_order_relaxed);
    } else {
        pane.pty.read_pending(pane.pty_output);
        // Carry anything last frame's budget did not reach. The swap keeps the
        // common no-backlog case free of a copy.
        if (pane.pty_pending.empty()) {
            pane.pty_pending.swap(pane.pty_output);
        } else if (!pane.pty_output.empty()) {
            pane.pty_pending.insert(pane.pty_pending.end(),
                                    pane.pty_output.begin(), pane.pty_output.end());
        }

        // A service pass between frames handles only small, interactive
        // output -- a query, a keystroke's echo -- and leaves a backlog to the
        // frame, where it is parsed under the per-frame budget as before.
        if (pane.pty_pending.size() > max_bytes) return false;

        // Parse only as much as fits in this frame's budget; the rest waits.
        // Under a full-tilt `cat` a single drain reached 3MB and took 20.8ms
        // to parse -- 125% of a 60Hz frame spent inside the parser, before
        // rendering and before input was so much as looked at, which is why a
        // runaway command was so hard to interrupt.
        size_t consumed = 0;
        if (!pane.pty_pending.empty() && !demo_owns_pane) {
            const Uint64 start = SDL_GetTicksNS();
            auto g = pane.lock();
            consumed = pane_output::take_output(pane, g, pane.pty_pending.data(), pane.pty_pending.size(), tw->animated_typing,
                                   [start]() { return SDL_GetTicksNS() - start >= kParseBudgetNs; });
        }

        // Retire what was handled. A pane a demo has taken over drops its
        // shell output entirely rather than accumulating it, which is what
        // happened implicitly when this buffer was a per-frame local.
        if (demo_owns_pane) {
            pane.pty_pending.clear();
        } else if (consumed > 0) {
            pane.pty_pending.erase(pane.pty_pending.begin(),
                                   pane.pty_pending.begin() + static_cast<long>(consumed));
        }

        // Send anything the parser owes the shell (DSR cursor reports, DA
        // capability answers). Not gated to the focused pane, and for a
        // stronger reason than the clipboard: the program that asked is most
        // likely blocked waiting for this, focused or not. (With the threaded
        // parser the reader thread sends these itself.)
        std::string reply;
        {
            auto g = pane.lock();
            if (g->has_pending_reply()) reply = g->take_pending_reply();
        }
        if (!reply.empty()) pane.pty.write_to_pty(reply.data(), reply.size());
    }

    // What parsing left for the main thread, whichever thread parsed.
    std::string title, clipboard;
    bool has_title = false;
    {
        auto g = pane.lock();
        // OSC 0/2 title change (only the focused pane owns the window title)
        if (pane_ptr == tw->focused && g->has_pending_title()) {
            title = g->take_window_title();
            has_title = true;
        }
        // OSC 52 clipboard write -- unlike the title, not gated to the
        // focused pane: a background pane's tmux/script finishing a copy is
        // a legitimate, common case
        if (g->has_pending_clipboard_text()) clipboard = g->take_clipboard_text();
    }
    if (has_title) {
        const std::string& program = pane.pty.program_name();
        tw->shell_title = !title.empty() ? title : !program.empty() ? program : "sink";
    }
    if (!clipboard.empty()) SDL_SetClipboardText(clipboard.c_str());
    return true;
}

// Waits out the rest of the frame (`wait_ms`), but not idly: when a pty has
// new output, small output is parsed and answered right away. sink used to
// sleep through it, and only looked at the pty once a frame -- a program
// asking the terminal something (vim and tmux at startup, a prompt asking
// where the cursor is, a keyboard-protocol probe) waited 13ms for the answer
// where Alacritty takes 0.1ms (bench/termbench.py). Rendering stays on the
// frame cadence, and bulk output stays with the frame and its parse budget:
// once any pane has a backlog this stops servicing and just sleeps, so a
// flood can't turn the wait into a busy loop.
static void wait_for_next_frame(AppState* state, Uint64 wait_ms) {
    const Uint64 deadline = SDL_GetTicks() + wait_ms;
    if (!g_pty_wake) {
        SDL_Delay(static_cast<Uint32>(wait_ms));
        return;
    }
    constexpr size_t kServiceMaxBytes = 16u << 10;
    bool servicing = true;
    for (;;) {
        const Uint64 now = SDL_GetTicks();
        if (now >= deadline) break;
        const Sint32 left = static_cast<Sint32>(deadline - now);
        if (!servicing) {
            SDL_Delay(static_cast<Uint32>(left));
            break;
        }
        if (!SDL_WaitSemaphoreTimeout(g_pty_wake, left)) break;  // timed out: frame time
        while (SDL_TryWaitSemaphore(g_pty_wake)) {}             // one pass covers every signal so far
        for (TerminalWindow* tw : state->windows) {
            for (Pane* pane : all_panes(tw)) {
                if (!drain_pane_output(tw, pane, kServiceMaxBytes)) servicing = false;
            }
        }
    }
}

SDL_AppResult SDL_AppIterate(void* appstate) {
    AppState* state = static_cast<AppState*>(appstate);
    if (!state) return SDL_APP_FAILURE;
#if defined(_WIN32)
    crash_log::heartbeat();  // the hang watchdog's sign of life (crash_log_win.cpp)
    recover_from_gpu_reset(state);
#endif

    // Settings changes reach sink.toml once they stop coming; changes made
    // to it by hand are picked up.
    state->config.flush_if_due();
    reload_config_if_changed(state);

    // Process native macOS menu clipboard actions
    if (state->active_window) {
        TerminalWindow* tw = state->active_window;
        if (get_cut_requested()) {
            perform_cut_action(tw);
        }
        if (get_copy_requested()) {
            std::string selected_text = tw->fpane().lock()->get_selected_text();
            if (!selected_text.empty()) {
                SDL_SetClipboardText(selected_text.c_str());
            }
        }
        if (get_paste_requested()) {
            if (SDL_HasClipboardText()) {
                char* text = SDL_GetClipboardText();
                if (text) {
                    paste_into_pane(tw->fpane(), text);
                    SDL_free(text);
                }
            }
        }
        if (get_select_all_requested()) {
            tw->fpane().lock()->select_all();
        }
        if (get_print_requested()) {
            std::string print_text = tw->fpane().lock()->get_selected_text();
            if (print_text.empty()) {
                print_text = tw->fpane().lock()->get_all_text();
            }
            trigger_print_dialog(print_text.c_str());
        }
        if (get_find_requested()) toggle_search(tw);
        if (get_crt_mode_requested()) {
            // Route this through the same path the Settings toggle uses
            // rather than flipping the active window's flag directly.
            // crt mode is a global, persisted (preset-level) setting --
            // create_terminal_window seeds every new window/tab from
            // state->crt_mode_enabled, so a value living only on one
            // window can't survive anyway. Skipping the state/UI update
            // also left the settings panel's own toggle comparing against
            // a stale value, so its next click could compute a no-op and
            // read as a dead button.
            bool crt = !state->crt_mode_enabled;
            state->crt_mode_enabled = crt;
            for (auto* w : state->windows) {
                w->crt_mode_enabled = crt;
            }
            state->settings_ui.set_crt_effect_enabled(crt);
            save_config(state);
        }
    }

    if (get_toggle_broadcast_requested()) {
        set_input_broadcasting(state, !state->input_broadcasting);
    }

    // Process Window spawning menu actions
    if (get_new_window_requested()) {
        TerminalWindow* tw = create_terminal_window(state, nullptr);
        if (tw) {
            state->windows.push_back(tw);
            state->active_window = tw;
        }
    }
    if (get_new_tab_requested()) {
        SDL_Window* parent_win = state->active_window ? state->active_window->window : nullptr;
        TerminalWindow* tw = create_terminal_window(state, parent_win);
        if (tw) {
            state->windows.push_back(tw);
            state->active_window = tw;
        }
    }
    // Split-pane menu actions (Shell menu). The menu's key equivalents
    // consume Cmd+D & co. before SDL sees them, so this is the live code
    // path for those shortcuts; the SDL key handlers remain as fallback for
    // builds without the native menu.
    if (state->active_window) {
        if (get_split_pane_right_requested()) {
            split_focused_pane(state, state->active_window, true);
        }
        if (get_split_pane_down_requested()) {
            split_focused_pane(state, state->active_window, false);
        }
        if (get_close_pane_requested()) {
            // Closing the last pane closes the window (iTerm2 semantics);
            // the close-window flag is polled right below this block
            if (!close_focused_pane(state, state->active_window)) {
                set_close_window_requested(true);
            }
        }
        if (int dir = get_pane_focus_requested()) {
            int dx = (dir == 1) ? -1 : (dir == 2) ? 1 : 0;
            int dy = (dir == 3) ? -1 : (dir == 4) ? 1 : 0;
            // Directions are worked out from the panes' places on screen,
            // which a zoom has taken away
            unzoom_pane(state, state->active_window);
            focus_pane_directional(state->active_window, dx, dy);
        }
        if (int step = get_pane_cycle_requested()) {
            cycle_pane_focus(state, state->active_window, step);
        }
        if (get_zoom_pane_requested()) {
            toggle_zoom_pane(state, state->active_window);
        }
        if (get_clear_screen_requested()) {
            clear_screen_and_scrollback(state->active_window);
        }
        if (int change = get_font_size_requested()) {
            TerminalWindow* tw = state->active_window;
            float size = (change == 2) ? tw->base_font_size : tw->font_size + change;
            set_window_font_size(state, tw, size);
        }
    }

    if (get_close_window_requested()) {  // Close Tab: just the one
        if (state->active_window && close_terminal_window(state, state->active_window)) {
            return SDL_APP_SUCCESS;
        }
    }

    // Delta time calculation and CPU thread throttling
    Uint64 current_tick = SDL_GetTicks();
    Uint64 elapsed = current_tick - state->last_tick;
    if (elapsed < 16) {
        wait_for_next_frame(state, 16 - elapsed);
        current_tick = SDL_GetTicks();
        elapsed = current_tick - state->last_tick;
    }
    float dt = elapsed / 1000.0f;
    if (g_capture.stepping) dt = static_cast<float>(kCaptureFrameNum) / kCaptureFrameDen;  // capture: frame time
    state->last_tick = current_tick;

    // Sync settings from UI in real-time
    if (state->settings_ui.is_open()) {
        const float rough = state->settings_ui.get_glass_roughness();
        if (std::fabs(state->glass_roughness - rough) > 1e-4f) {
            state->glass_roughness = rough;
            for (auto* tw : state->windows) {
                tw->glass_roughness = rough;
                if (tab_is_shown(tw)) {
                    set_macos_window_backdrop(tw->window, tw->backdrop == Backdrop::Frosted ? 1 : 0, rough);
                }
            }
            save_config(state);
        }

        float exp = state->settings_ui.get_exposure();
        if (state->exposure != exp) {
            state->exposure = exp;
            for (auto* tw : state->windows) {
                tw->exposure = exp;
            }
            save_config(state);
        }

        float hue = state->settings_ui.get_hue_shift();
        if (state->hue_shift != hue) {
            state->hue_shift = hue;
            for (auto* tw : state->windows) {
                tw->hue_shift_degrees = hue;
            }
            save_config(state);
        }

        bool vib = state->settings_ui.get_vibrancy_enabled();
        if (state->vibrancy_enabled != vib) {
            state->vibrancy_enabled = vib;
            for (auto* tw : state->windows) {
                tw->vibrancy_enabled = vib;
#if defined(__APPLE__)
                enable_macos_window_vibrancy(tw->window, vib);
#endif
            }
            save_config(state);
        }

        bool crt = state->settings_ui.get_crt_effect_enabled();
        if (state->crt_mode_enabled != crt) {
            state->crt_mode_enabled = crt;
            for (auto* tw : state->windows) {
                tw->crt_mode_enabled = crt;
            }
            save_config(state);
        }

        bool lig = state->settings_ui.get_ligatures_enabled();
        if (state->ligatures_enabled != lig) {
            state->ligatures_enabled = lig;
            for (auto* tw : state->windows) {
                for (Pane* pane : all_panes(tw)) {
                    pane->lock()->set_enable_ligatures(lig);
                }
            }
            save_config(state);
        }

        const bool improve = state->settings_ui.get_improve_contrast();
        if (state->improve_contrast != improve) {
            state->improve_contrast = improve;
            for (auto* tw : state->windows) tw->improve_contrast = improve;
            save_config(state);
            apply_look_from_config(state);  // the theme's colors change with it
        }

        const float least = state->settings_ui.get_minimum_contrast();
        if (state->minimum_contrast != least) {
            state->minimum_contrast = least;
            for (auto* tw : state->windows) tw->minimum_contrast = least;
            save_config(state);
        }

        // Shell integration lives in [shell], not in a preset, and changes
        // only the shells started from now on.
        bool shell_integration = state->settings_ui.get_shell_integration_enabled();
        if (config::global_bool(state->config.config(), "shell.integration") != shell_integration) {
            state->config.set_global("shell.integration", config::Value(shell_integration));
            PTYBridge::set_shell_integration_enabled(shell_integration);
        }

        bool hdr_console = state->settings_ui.get_hdr_console_enabled();
        if (state->hdr_console_enabled != hdr_console) {
            state->hdr_console_enabled = hdr_console;
            bool all_applied = true;
            for (auto* tw : state->windows) {
                // Once per window: it does all of a window's tabs.
                if (!tab_is_shown(tw)) continue;
                tw->hdr_console_enabled = hdr_console;
                if (!recreate_renderer_for_hdr_console(state, tw, hdr_console)) {
                    all_applied = false;
                }
            }
            // A window that couldn't get the extended colorspace fell back
            // to the standard one, so hdr console isn't actually on for it.
            // Snap the toggle back to what's really in effect instead of
            // leaving the UI claiming a state no window is in -- otherwise
            // the next toggle compares against a lie and skips the work.
            if (!all_applied && hdr_console) {
                state->hdr_console_enabled = false;
                state->settings_ui.set_hdr_console_enabled(false);
            }
            save_config(state);
        }
    }

    // Iterate all active windows
    for (auto* tw : state->windows) {
        refresh_display_scale(state, tw);

        // Follow a resize in progress live (see has_pending_resize). Each
        // layout is timed, and the next waits twice as long as it took --
        // every frame while reflowing is cheap, which it is unless
        // scrollback is very long, and no more than a third of the time when
        // it isn't, so a drag stays smooth either way. A last layout once the
        // size has held for kResizeSettleMs lands the exact final size.
        if (tw->has_pending_resize) {
            bool settled = current_tick - tw->last_resize_event_time >= kResizeSettleMs;
            bool due = current_tick - tw->last_live_layout_tick >= tw->live_layout_gap_ms;
            if (settled || due) {
                Uint64 started_ns = SDL_GetTicksNS();
                // layout_panes no-ops any pane whose cols/rows come out unchanged
                layout_panes(state, tw);
                Uint64 cost_ms = (SDL_GetTicksNS() - started_ns) / 1000000;
                tw->last_live_layout_tick = current_tick;
                tw->live_layout_gap_ms = std::min<Uint64>(kResizeSettleMs, 2 * cost_ms);
                if (settled) tw->has_pending_resize = false;
            }
        }

        // A native tab bar appearing/disappearing changes the usable content
        // height without the window's own frame changing size, so it never
        // fires SDL_EVENT_WINDOW_RESIZED -- poll for it here instead. Rare
        // and discrete (only on tab add/remove), so no debounce needed.
        float current_top_offset = get_top_offset_pts(tw);
        if (current_top_offset != tw->last_top_offset_pts) {
            tw->last_top_offset_pts = current_top_offset;
            if (!tw->has_pending_resize) { // avoid fighting an in-flight debounce
                layout_panes(state, tw);
            }
        }

        for (Pane* pane : all_panes(tw)) {
            pane->lock()->update_timers(dt);

            // A size held back during a resize, now that it has settled.
            if (pane->pty_resize_pending &&
                current_tick - pane->pending_pty_since >= kPtyResizeSettleMs) {
                pane->pty_resize_pending = false;
                pane->pty_resize_sent_at = current_tick;
                pane->pty.resize_pty(pane->pending_pty_cols, pane->pending_pty_rows,
                                     pane->pending_pty_px_w, pane->pending_pty_px_h);
            }
            // While the shell hasn't redrawn for the new size, the cursor is
            // parked where the shell will look for it rather than on the
            // text (TerminalGrid::resize). Hidden until the redraw lands,
            // rather than seen hopping about during the drag.
            pane->lock()->set_cursor_suppressed(
                pane->pty_resize_pending ||
                (pane->pty_resize_sent_at && current_tick - pane->pty_resize_sent_at < kPtyRedrawGraceMs));

            // Process inertial scrolling physics
            if (std::abs(pane->scroll_velocity) > 0.01f) {
                pane->scroll_accumulator += pane->scroll_velocity * dt;
                float friction = 6.0f;
                pane->scroll_velocity *= std::exp(-friction * dt);
                if (std::abs(pane->scroll_velocity) < 0.05f) {
                    pane->scroll_velocity = 0.0f;
                }
            }

            if (std::abs(pane->scroll_accumulator) >= 1.0f) {
                int lines = 0;
                if (pane->scroll_accumulator >= 1.0f) {
                    lines = static_cast<int>(std::floor(pane->scroll_accumulator));
                    pane->scroll_accumulator -= static_cast<float>(lines);
                } else if (pane->scroll_accumulator <= -1.0f) {
                    lines = static_cast<int>(std::ceil(pane->scroll_accumulator));
                    pane->scroll_accumulator -= static_cast<float>(lines);
                }

                if (lines != 0) {
                    int current_offset = pane->lock()->get_scroll_offset();
                    int max_offset = static_cast<int>(pane->lock()->get_scrollback_size());

                    if ((lines > 0 && current_offset >= max_offset) || (lines < 0 && current_offset <= 0)) {
                        pane->scroll_velocity = 0.0f;
                        pane->scroll_accumulator = 0.0f;
                    } else {
                        pane->lock()->scroll_view(lines);
                        int new_offset = pane->lock()->get_scroll_offset();
                        if (new_offset == 0 || new_offset == max_offset) {
                            pane->scroll_velocity = 0.0f;
                            pane->scroll_accumulator = 0.0f;
                        }
                    }
                }
            }

            // A drag-selection held above or below the pane scrolls it, so a
            // selection can reach past what's on screen. Mouse motion alone
            // can't do it: the pointer can sit still past the edge, and SDL
            // keeps reporting it there while the button is held. Faster the
            // further past the edge, as in Terminal.
            drag_select_autoscroll(state, tw, pane, dt);
        }
        if (tw->has_video) {
            if (tw->fade_state == TerminalWindow::FADE_HOLD_BLACK) {
                if (tw->fade_hold_start_time == 0) {
                    tw->fade_hold_start_time = current_tick;
                }
                // Normally the hold ends the moment the video has something
                // to show. But this overlay covers the *entire window*, so a
                // first frame that never arrives (decode failure, an
                // unreadable file, a decode thread that stopped) hides a
                // perfectly live terminal behind solid black indefinitely --
                // with no way out but restarting. Give up after a deadline
                // and reveal the terminal without the background instead.
                bool ready = tw->video_engine.has_rendered_first_frame();
                if (!ready && (current_tick - tw->fade_hold_start_time) >= kFadeHoldTimeoutMs) {
                    std::cerr << "Video background: no frame decoded within "
                              << kFadeHoldTimeoutMs << "ms -- revealing the terminal without it" << std::endl;
                    tw->has_video = false;
                    ready = true;
                }
                if (ready) {
                    tw->fade_hold_start_time = 0;
                    tw->fade_state = TerminalWindow::FADE_OUT;
                }
            } else if (tw->fade_state == TerminalWindow::FADE_OUT) {
                tw->fade_opacity -= dt * 4.0f;
                if (tw->fade_opacity <= 0.0f) {
                    tw->fade_opacity = 0.0f;
                    tw->fade_state = TerminalWindow::FADE_DONE;
                }
            }
        } else {
            tw->fade_state = TerminalWindow::FADE_DONE;
            tw->fade_opacity = 0.0f;
            tw->fade_hold_start_time = 0;
        }

        // Process incoming shell data per pane (suppressed for the pane a
        // running sinkdemo is streaming into; the other panes stay live)
        for (Pane* pane_ptr : all_panes(tw)) {
        Pane& pane = *pane_ptr;
        drain_pane_output(tw, pane_ptr, SIZE_MAX);

        // Process retro animated typing ticks
        if (tw->animated_typing && !pane.animation_buffer.empty()) {
            auto grid_lock = pane.lock();
            size_t total_pending = pane.animation_buffer.size();
            size_t chars_to_process = 0;
            
            if (total_pending > 2000) {
                chars_to_process = total_pending;
            } else if (total_pending > 500) {
                chars_to_process = std::min(total_pending, (size_t)16);
            } else {
                chars_to_process = std::min(total_pending, (size_t)4);
            }
            
            pane.lock().parse(pane.animation_buffer.data(), chars_to_process);
            pane.animation_buffer.erase(pane.animation_buffer.begin(), pane.animation_buffer.begin() + chars_to_process);
            
            if (pane.animation_buffer.empty()) {
                pane.lock()->note_output_idle();
            }
        }
        } // end per-pane read/parse loop

        // Defence in depth against a window whose renderer teardown/recreate
        // (see recreate_renderer_for_hdr_console) left it without one: every
        // SDL_Render* call below would silently no-op, presenting nothing and
        // leaving a black window that looks like a hang.
        if (!tw->renderer) continue;

        // A tab another tab of its window is covering: its shells, timers and
        // title are kept up above, but only the window's shown tab draws.
        if (!tab_is_shown(tw)) {
            sync_window_title(state, tw);
            continue;
        }

        int draw_w = 0, draw_h = 0;
        SDL_GetRenderOutputSize(tw->renderer, &draw_w, &draw_h);

        // Ensure full window render viewport
        SDL_SetRenderViewport(tw->renderer, nullptr);

        // If the real CRT shader (scanlines/halation/vignette, see
        // crt_shader.hpp) is available, everything from here through the
        // end of "B." below renders into an offscreen buffer instead of
        // the window, so the shader pass in "C." can react to the actual
        // composited video+text brightness. Falls back to the older
        // rectangle-overlay version (drawn straight onto the window) if
        // the GPU shader isn't available.
        bool use_crt_shader = tw->crt_mode_enabled && tw->crt_shader.is_ready();
        if (use_crt_shader) {
            tw->crt_shader.begin_scene(tw->renderer);
        }

        // A. The background. Opaque kinds cover the window; the clear and
        // glass ones lay a tint of the theme's background over the desktop
        // (or the glass macOS draws behind the window).
        const SDL_FColor& bc = tw->backdrop_color;
        const float lit = tw->exposure;
        switch (tw->backdrop) {
            case Backdrop::Color:
                // Exactly the color picked: exposure and hue shift are for
                // videos, pictures, shaders and the gel, not colors chosen
                // outright.
                SDL_SetRenderDrawColorFloat(tw->renderer, bc.r, bc.g, bc.b, 1.0f);
                break;
            case Backdrop::Clear:
            case Backdrop::Frosted: {
                const SDL_FColor t = premultiplied_tint(tw->renderer, tw->window, bc, tw->glass_tint);
                SDL_SetRenderDrawColorFloat(tw->renderer, t.r, t.g, t.b, t.a);
                break;
            }
            case Backdrop::Gradient:
            case Backdrop::Gel:
                SDL_SetRenderDrawColor(tw->renderer, 0, 0, 0, 255);
                break;
            case Backdrop::Video:
            case Backdrop::Shader:
            case Backdrop::Image:
                // The theme's background, dimmed as the video would be, under
                // the shader or picture -- or instead of it, when the file
                // doesn't compile or open.
                SDL_SetRenderDrawColorFloat(tw->renderer, bc.r * lit, bc.g * lit, bc.b * lit, 1.0f);
                break;
        }
        SDL_RenderClear(tw->renderer);
        if (tw->backdrop == Backdrop::Gradient || tw->backdrop == Backdrop::Gel) {
            if (tw->backdrop == Backdrop::Gel) tw->backdrop_params.time += dt * tw->gel_speed;
            BackgroundShader::Params params = tw->backdrop_params;
            // The gel takes exposure and hue shift; a gradient is shown in
            // exactly the colors picked for it.
            const bool gel = tw->backdrop == Backdrop::Gel;
            params.exposure = gel ? tw->exposure : 1.0f;
            params.hue_degrees = gel ? tw->hue_shift_degrees : 0.0f;
            params.logical_w = draw_w / tw->display_scale;
            params.logical_h = draw_h / tw->display_scale;
            if (tw->background_shader.is_ready()) {
                tw->background_shader.draw(tw->renderer, params);
            } else {
                SDL_SetRenderDrawColorFloat(tw->renderer, bc.r * params.exposure, bc.g * params.exposure, bc.b * params.exposure, 1.0f);
                SDL_RenderClear(tw->renderer);
            }
        }
        if (tw->backdrop == Backdrop::Image && tw->image_texture) {
            draw_fitted_background(tw, tw->image_texture, draw_w, draw_h);
        }
        if (tw->backdrop == Backdrop::Shader) {
            tw->user_shader.reload_if_changed(tw->renderer);  // saving the file shows the change
            if (tw->user_shader.is_ready()) {
                ShaderBackground::Frame f;
                tw->user_shader_time += dt;
                f.time = tw->user_shader_time;
                f.time_delta = dt;
                f.frame = tw->user_shader_frame++;
                float mx = 0.0f, my = 0.0f;
                if (SDL_GetMouseFocus() == tw->window) {
                    mouse_state_pts(&mx, &my);
                    f.mouse_x = mx * tw->display_scale;
                    f.mouse_y = static_cast<float>(draw_h) - my * tw->display_scale;  // from the bottom
                }
                f.exposure = tw->exposure;
                f.hue_degrees = tw->hue_shift_degrees;
                tw->user_shader.draw(tw->renderer, f);
            }
        }

        const bool capturing = !g_capture.dir.empty() && tw == state->windows.front();
        if (capturing && !g_capture.stepping) {
            if (g_capture.started == 0) g_capture.started = current_tick;
            if (current_tick - g_capture.started >= 3000 && tw->has_video &&
                tw->fade_state == TerminalWindow::FADE_DONE) {
                // From the video's first frame, one frame per frame drawn.
                tw->video_engine.stop();
                tw->video_engine.close_video();
                if (!tw->video_engine.open_video(tw->renderer, tw->video_path)) {
                    std::cerr << "capture: couldn't reopen " << tw->video_path << std::endl;
                    return SDL_APP_FAILURE;
                }
                tw->video_engine.set_step_frames(true);
                tw->video_engine.start();
                g_capture.stepping = true;
                if (g_capture.demo) {
                    // As start_demo does when sinkdemo is typed, without the
                    // Enter: the capture's shell isn't really running it.
                    demo_clock::start_simulated();
                    demo_clock::expect_thread();
                    if (tw->demo_thread.joinable()) tw->demo_thread.join();
                    tw->demo_pane = tw->focused;
                    tw->demo_running.store(true);
                    tw->focused->demo_owned.store(true);
                    tw->focused->pty.demo_begin();
                    tw->demo_thread = std::thread([tw, state]() { SinkDemo::run_demo_for_capture(tw, state); });
                }
            }
        }
        if (capturing && g_capture.stepping && g_capture.demo) {
            // The demo, run up to this frame's time before it's drawn.
            demo_clock::advance_to(std::chrono::nanoseconds(
                g_capture.written * kCaptureFrameNum * 1000000000LL / kCaptureFrameDen));
        }

        // The video, when that's the background.
        if (tw->has_video) {
            tw->video_engine.update_frame(tw->renderer, dt);
            SDL_Texture* frame_tex = tw->video_engine.get_texture();
            if (frame_tex) {
                draw_fitted_background(tw, frame_tex, draw_w, draw_h, tw->video_engine.hlg());
            }
        }

        follow_background_luminance(tw, dt);
        // What text is measured against. The glow darkens the background
        // around it (lightens it, for dark text), so there's less to make up.
        const bool light_theme = contrast::luminance(to_contrast_color(tw->color_scheme.foreground)) <
                                 contrast::luminance(to_contrast_color(tw->color_scheme.background));
        float behind_text = std::max(0.0f, tw->background_luminance);
        if (tw->improve_contrast) {
            behind_text = light_theme ? 1.0f - (1.0f - behind_text) * kGlowLeaves : behind_text * kGlowLeaves;
        }

        // B. Render grid cells. "hdr console" boosts text brightness past
        // 1.0 (true HDR: on an HDR-capable display this comes out brighter
        // than SDR white, not just clamped/clipped to it, since the
        // renderer is always created with the linear/extended colorspace --
        // see the renderer-creation comment above) via the same
        // SDL_SetRenderColorScale mechanism exposure already uses for the
        // video, bracketed around just this text draw so the video
        // background's own luminance is untouched.
        for (Pane* pane_ptr : all_panes(tw)) {
            if (!pane_visible(tw, pane_ptr)) continue;
            Pane& pane = *pane_ptr;
            auto grid_lock = pane.lock();
            pane.lock()->set_enable_ligatures(state->ligatures_enabled);
            pane.lock()->set_contrast(tw->improve_contrast, tw->minimum_contrast, behind_text, light_theme);
            float start_x = (pane.rect.x + state->padding) * tw->display_scale;
            float start_y = (pane.rect.y + state->padding) * tw->display_scale;

            // Clip each pane so its margin fill and glyphs can't bleed
            // across the divider into a neighbor
            SDL_Rect clip = {
                static_cast<int>(pane.rect.x * tw->display_scale),
                static_cast<int>(pane.rect.y * tw->display_scale),
                static_cast<int>(pane.rect.w * tw->display_scale),
                static_cast<int>(pane.rect.h * tw->display_scale)
            };
            SDL_SetRenderClipRect(tw->renderer, &clip);

            if (tw->hdr_console_enabled) {
                SDL_SetRenderColorScale(tw->renderer, kHdrConsoleTextBoost);
            }
            pane.lock()->render(tw->renderer, tw->font_manager, start_x, start_y, tw->display_scale, dt, tw->animated_typing);
            if (tw->hdr_console_enabled) {
                SDL_SetRenderColorScale(tw->renderer, 1.0f);
            }

            // Dim unfocused panes so the active one reads at a glance
            if (pane_ptr != tw->focused && !tw->root->is_leaf() && !tw->zoomed) {
                SDL_FRect dim = {
                    pane.rect.x * tw->display_scale,
                    pane.rect.y * tw->display_scale,
                    pane.rect.w * tw->display_scale,
                    pane.rect.h * tw->display_scale
                };
                SDL_SetRenderDrawBlendMode(tw->renderer, SDL_BLENDMODE_BLEND);
                SDL_SetRenderDrawColor(tw->renderer, 0, 0, 0, 64);
                SDL_RenderFillRect(tw->renderer, &dim);
            }
            SDL_SetRenderClipRect(tw->renderer, nullptr);
        }

        // Divider lines between panes
        if (!tw->root->is_leaf() && !tw->zoomed) {
            render_pane_dividers(tw, tw->root.get(), tw->display_scale);
        }

        // C. Composite with the CRT shader, or fall back to the plain
        // rectangle-overlay version if the shader isn't available.
        if (use_crt_shader) {
            tw->crt_shader.end_scene(tw->renderer);
        } else if (tw->crt_mode_enabled) {
            render_crt_effects(tw->renderer, draw_w, draw_h, tw->display_scale);
        }

        // D. Draw Search Bar Drawer UI if open
        if (tw->search_drawer_open) {
            render_search_drawer(tw, draw_w, draw_h);
        }

        // Broadcasting: mark the pane this window's typing goes to
        if (state->input_broadcasting && tw->focused && pane_visible(tw, tw->focused)) {
            render_broadcast_marker(tw, *tw->focused);
        }
        sync_window_title(state, tw);

        // E. Draw black dissolve overlay mask
        if (tw->fade_opacity > 0.0f) {
            SDL_FRect full_rect = { 0.0f, 0.0f, static_cast<float>(draw_w), static_cast<float>(draw_h) };
            SDL_SetRenderDrawBlendMode(tw->renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(tw->renderer, 0, 0, 0, static_cast<Uint8>(tw->fade_opacity * 255.0f));
            SDL_RenderFillRect(tw->renderer, &full_rect);
        }

#if defined(SINK_OWN_TITLE_BAR)
        // F. sink's title bar, over everything, the dissolve included: the
        // window's controls are there from the first frame.
        render_title_bar(state, tw);
#endif

        if (capturing && g_capture.stepping && g_capture.written < g_capture.frames) {
            const double pts = tw->video_engine.step_pts();
            SDL_Surface* shot = SDL_RenderReadPixels(tw->renderer, nullptr);
            char name[32];
            SDL_snprintf(name, sizeof(name), g_capture.demo ? "frame_%05d.bmp" : "frame_%03d.bmp", g_capture.written);
            const std::string path = g_capture.dir + "/" + name;
            if (!shot || !SDL_SaveBMP(shot, path.c_str())) {
                std::cerr << "capture: couldn't save " << path << ": " << SDL_GetError() << std::endl;
                SDL_DestroySurface(shot);
                return SDL_APP_FAILURE;
            }
            std::cout << "capture: " << name << " " << shot->w << "x" << shot->h
                      << " video " << pts << "s" << std::endl;
            SDL_DestroySurface(shot);
            ++g_capture.written;
            if (g_capture.demo && g_capture.frames == INT_MAX && demo_clock::thread_done()) {
                g_capture.frames = g_capture.written + kCaptureDemoTailFrames;
            }
            if (g_capture.written == g_capture.frames) {
                // A quit event, not just SDL_APP_SUCCESS: the menu timer
                // also runs this (trigger_menu_render_tick) and ignores
                // what it returns.
                SDL_Event quit{};
                quit.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&quit);
                SDL_RenderPresent(tw->renderer);
                return SDL_APP_SUCCESS;
            }
        }

        // Every frame, even while a program has a synchronized update open:
        // its output is what's held (see kSyncBegin), so the text on screen
        // is always a finished update and the background keeps moving.
        SDL_RenderPresent(tw->renderer);
#if defined(SINK_OWN_TITLE_BAR)
        win_frame::presented(tw->window);  // a new window or tab appears once it has a frame
#endif
    }

    // Draw Settings UI if open
    if (state->settings_ui.is_open()) {
        state->settings_ui.render();
    }

    return SDL_APP_CONTINUE;
}

// SDL3 Application shutdown clean-up entry point
void SDL_AppQuit(void* appstate, SDL_AppResult result) {
    // The menu timer runs a frame through g_app_state, and it can still fire
    // after this returns: SDL_Quit's Cocoa teardown spins the run loop. A
    // frame on the state deleted below crashed every quit from SDL 3.4.18 on.
#if defined(__APPLE__)
    stop_menu_render_timer();
#elif defined(_WIN32)
    win_update::stop();
#endif
    g_app_state = nullptr;
    demo_clock::stop();  // a capture's demo thread, so it can be joined

    AppState* state = static_cast<AppState*>(appstate);
    if (state) {
        state->config.flush();
        state->settings_ui.close();
        for (auto* tw : state->windows) {
            destroy_terminal_window(tw);
        }
        delete state;
    }
#if defined(__linux__)
    // After every renderer made on it is gone.
    if (g_shared_gpu) SDL_DestroyGPUDevice(g_shared_gpu);
    g_shared_gpu = nullptr;
#endif
}
