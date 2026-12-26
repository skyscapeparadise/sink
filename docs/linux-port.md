# sink on Linux

The plan for bringing sink to x86_64 Linux, and where it stands. As with
Windows, the goal is the whole macOS feature set, using Linux conventions
wherever macOS ones show through today. sink's own UI (settings, the colour
picker, sinkdemo) stays the same everywhere.

## Decisions

- **One codebase**, as on Windows. Platform code sits behind the existing
  interfaces, in `*_linux.cpp` files where there's a lot of it
  (`platform_linux.cpp` implements `macos_menu.h`), or `#if defined(__linux__)`
  where the difference is a few lines. macOS and Windows keep building at
  every step.
- **Window chrome: sink's own title bar**, as Kady chose for Windows. Tabs,
  the ☰ menu, the new-tab button and the window buttons, from
  `title_bar.cpp`. GNOME on Wayland has no server-side decorations anyway, so
  sink looks the same on every desktop. Moving and resizing go through SDL's
  hit-test, which maps to `xdg_toplevel.move/resize` on Wayland and
  `_NET_WM_MOVERESIZE` on X11.
- **Tabs: one window per tab group, on Windows too.** Windows groups a
  window per tab, showing one at a time in the same place, but Wayland
  doesn't let an app place its windows ("wayland cannot position non-popup
  windows"), so a tab switched to would land wherever the compositor put it.
  Instead a group's tabs share one SDL window and renderer, and only the
  selected tab draws; Windows moves onto the same model, so the two share
  their tabs. macOS keeps AppKit's native tabs.
- **Double-click on the title bar maximizes**, through a local SDL patch:
  on Wayland a press on a draggable area goes to the compositor as a move
  and SDL never reports it, so sink couldn't see the second click. The
  patch is for sink's build only (`vendor/patches/`); SDL asks that
  AI-written code not be contributed upstream, so it isn't sent there as
  it stands.
- **Display servers: Wayland and X11.** SDL handles both. Wayland is the main
  target (fractional scaling, HDR through the colour-management protocol);
  X11 has to keep working, natively and through XWayland.
- **Dependencies: vendored and pinned**, as on macOS and Windows. The vendored
  builds use the same versions, the same SHA-256s and sink's SDL patches. The
  FFmpeg is the same LGPL decode-only one, because distro FFmpeg (Arch's
  included) is a GPL build and can't ship with sink.
- **Packaging:** an **AppImage** (one download for most distros, with the
  vendored libraries inside) and an **AUR package**. Package managers call
  sink **`rainsink`**; the command and the window are still `sink`. The app
  ID (`.desktop` file, Wayland `app_id`, the icon's name) is
  `com.rainmultimedia.sink`, as on macOS.
- **Files:** `$XDG_CONFIG_HOME/sink` (`~/.config/sink`) holds `sink.toml`,
  as it already does on macOS. Shell integration and the stub commands go in
  `$XDG_DATA_HOME/sink`.
- **Shaders:** the shared GLSL → SPIR-V path (`gpu_shader.cpp`) from the
  Windows port. SDL picks Vulkan on Linux, which takes SPIR-V as it is, so no
  cross-compiling is needed at run time.

## Building

```sh
sudo pacman -S --needed cmake ninja nasm wayland-protocols   # Arch / CachyOS
./build.sh
ctest --test-dir build -LE integration
```

## Status

Done:

- [x] This plan.
- [x] **Vendored dependencies build on Linux** (`./build.sh`, tested on
      CachyOS). What differs from macOS is collected in `vendor/host.sh`,
      which each `vendor/build_*.sh` sources: the core count, the target in
      the stamps, the leak checks through `readelf` instead of `otool`, and
      an `$ORIGIN` RUNPATH, so siblings find each other as they do through
      `@loader_path`. The checks still run: FFmpeg is LGPL-2.1 with no X11,
      HarfBuzz shapes with no glib, and every library in a prefix loads its
      siblings from that prefix, not `/usr/lib`. SDL3 is built with Wayland,
      X11 and Vulkan required, so a machine missing their headers fails
      rather than building an SDL that can't open a window. FFmpeg has the
      VAAPI hwaccels for H.264, HEVC, VP9 and AV1 (libva and libva-drm
      only), with CUDA, NVDEC and VDPAU forced off. FreeType leaves out bzip2,
      whose library is `libbz2.so.1.0` on Debian but `libbz2.so.1` on Fedora.
      `build.sh` only sources `sdk_env.sh` on macOS.
- [x] **It compiles.** The small differences: `st_mtimespec` is `st_mtim`
      (`src/stat_mtime.hpp`), `forkpty` comes from `<pty.h>`, and the
      executable's path from `/proc/self/exe`. The build copies `resources/`
      beside the binary, as on Windows.
- [x] **`platform_linux.cpp`:** the `macos_menu.h` interface. Request
      flags, links through `SDL_OpenURL` (http/https/mailto only, as
      elsewhere; xdg-open is exec'd, never run through a shell), full screen
      and maximize, and resources from `resources/` beside the binary or
      `../share/sink/` in an install. Menus and the badge are no-ops for
      now; tabs, backdrops and printing came later (below).
- [x] **Video on VAAPI:** `video_engine.cpp` asks for VAAPI on Linux, for
      the same four codecs as Windows (no ProRes in hardware). The pool video
      decodes on the GPU.
- [x] **Video upload:** 8-bit frames come back from VAAPI as NV12 and go to
      an NV12 texture as they are, rather than through swscale to IYUV; and
      NV12 and P010 frames are uploaded through a transfer buffer kept for
      the video's life, with sink's own copy pass into the GPU textures
      behind the SDL texture (`upload_planes`). `SDL_UpdateNVTexture` makes
      and frees a frame-sized buffer every time (SDL's own source has a TODO
      for it), which cost 3.7 ms of the main thread per 1080p frame. With
      the pool video on an RTX 3080 at 4K/60, sink went from 37% of a core
      to 14% (main thread 23.5% to 7.8%; a plain color background is 5.5%,
      the decode thread 6%). Checked by reading a frame back: the pool, in
      its colors. Keeping frames on the GPU from end to end (VAAPI's DMA-BUF
      into Vulkan) would save the decode thread's copy too, but SDL's GPU
      API can't import external memory, so it isn't worth it now.
- [x] **First light** on KDE Plasma (Wayland): the shell at the prompt over
      the pool video, and `sinkdemo`, as on macOS. The desktop's own title
      bar, for now. X11 since (see Scaling).
- [x] **sink's title bar on Linux** (`src/win_frame_linux.cpp`), the
      title bar and menu code from Windows (`title_bar.cpp`) now shared
      through `SINK_OWN_TITLE_BAR` (`src/own_title_bar.hpp`). The window is
      borderless, and SDL's hit-test tells the window manager what's what:
      the strip drags, a 6pt band inside the edges resizes, and the tabs,
      menu, + and the window buttons are sink's. sink handles the window
      buttons itself (`win_frame::caption_event`), acting on release over the
      one pressed, as Windows does. Double-click on the strip maximizes,
      through `vendor/patches/sdl3-draggable-double-click.patch`. Tabs are
      still a window each, until the tab rework.
- [x] **One GPU device for every window** (`create_window_renderer` in
      `main.cpp`). SDL makes a GPU device, a Vulkan instance, per renderer,
      and with NVIDIA's driver (620.85) on Wayland, destroying one window's
      device crashed every other window on its next present, inside
      `vkAcquireNextImageKHR`: closing any window took sink down. A 30-line
      SDL program does the same, so it isn't sink's; X11 is unaffected. With
      every renderer made on one shared device it doesn't happen. Settings
      has SDL's OpenGL renderer and closes safely beside them.
- [x] **Tabs share their window** (`TabGroup` in `app_state.hpp`,
      `SINK_SHARED_TAB_WINDOWS` in `own_title_bar.hpp`), on Linux. Every tab
      is still a `TerminalWindow`, with its own panes, video, shaders and
      fonts, but a window's tabs draw through its one SDL window and
      renderer, and only the shown tab draws or gets the window's events;
      the others keep reading their shells and are told of resizes. Closing
      the window closes all of its tabs; Close Tab, a tab's x and a middle
      click close one, and the next tab along shows in its place. The
      renderer goes with the last tab. HDR text is per window, since it's
      the renderer's colorspace: a new tab takes its window's, and toggling
      it rebuilds the renderer once for every tab. Next/previous tab and
      Ctrl+Alt+1-9, and dragging tabs along the strip, work on the window's
      own tabs. Tested by a temporary hook (removed): three tabs, switching,
      HDR on and off, closing the middle tab, closing the window, and two
      windows with one closed, under AddressSanitizer as well, with no errors.
      A hidden tab's video stops decoding by itself: its decoder fills its
      queue of 10 frames and waits, since only drawing takes them off, and
      carries on from there when the tab is shown.
- [x] Fonts through fontconfig (`system_fonts.cpp`), opened with `dlopen`
      rather than linked or vendored: its configuration in `/etc/fonts`
      belongs to the distribution's own copy, and without it sink still runs
      on its bundled font. A font is found by family, full or PostScript
      name, or by fontconfig's own names (`monospace`, `emoji`,
      `sans-serif`). The fallback chain is the bundled Monaspace Neon, then
      the desktop's `monospace` for box drawing, then fontconfig's `emoji`,
      then whatever fontconfig's fallback picks for each character nothing
      else has (CJK in the user's language first, symbols, other scripts),
      as DirectWrite's does on Windows.
- [x] Shortcuts: Windows' defaults (`keybindings.cpp`), after Windows
      Terminal: Ctrl+Shift for sink's commands, as Konsole and GNOME Terminal
      have them too, Ctrl+Tab and Ctrl+Alt+1-9 for tabs, Alt+arrows for
      panes, F11 for full screen. None is one of KDE's or GNOME's own. Alt+Tab,
      Alt+F4 and Ctrl+Alt+Del belong to the desktop; Super shortcuts are left
      to the user, written `super+` (or `cmd+`) and shown as Super+. Ctrl+click
      opens a link, as on Windows (which had the modifier but never opened
      it, now fixed there too, untested). The README's paragraph on keys says
      "on windows"; it wants Linux added when Linux ships.
- [x] Primary selection: selecting with the mouse sets it, and a middle click
      in a pane pastes it (unless the program there has asked for the mouse,
      which then gets the click, or Shift is held, as for any click). On
      GNOME the paste follows its `gtk-enable-primary-paste` setting, off by
      default since GNOME 50; elsewhere it's always on, as in Konsole and
      Alacritty (`primary_paste_linux.cpp`). Selecting never touches the
      clipboard proper, which is SDL's, on Wayland and X11 alike.
- [x] Pictures (`picture.cpp`): the vendored SDL3_image decodes PNG, JPEG,
      GIF (its first frame) and BMP. The EXIF orientation (JPEG's APP1,
      PNG's `eXIf`) and the colour profile (JPEG's APP2, PNG's `iCCP`) are
      read from the file by sink, and an RGB profile is converted to sRGB
      through lcms2 2.20, vendored and static (`vendor/build_lcms2.sh`), so
      a Display P3 photo looks as on macOS and Windows. Shrinking is a box
      filter, weighted by alpha. Checked with made-up PNGs (orientations 6
      and 8, a P3 profile), a JPEG with an EXIF block spliced in, and
      broken input, under AddressSanitizer. HEIC, WebP, AVIF, JPEG XL and
      TIFF need decoders sink doesn't bring yet.
- [x] **Scaling** (`sdl_pixels.hpp`): points are the same as on macOS
      everywhere. On Wayland SDL works in points and gets the fractional
      scale from the compositor (`wp_fractional_scale_v1`), as on macOS. On
      X11 it works in pixels, as on Windows, with the scale from `Xft.dpi`,
      which KDE and GNOME set for X11 programs when they scale the desktop
      themselves; there sink converts sizes, the pointer and events, by the
      same code as Windows, switched at run time by SDL's video driver. On
      X11 the border has to come off before the window is sized, or it goes
      back to its first size. Checked on KDE at 1.25 (4K): a 1000x480 window
      is 1250x600 pixels on Wayland and X11 alike, and a frame read back is
      the same on both. Moving between displays of different scales is the
      per-frame check macOS and Windows already have.
- [x] **Transparency:** windows are made `SDL_WINDOW_TRANSPARENT`, as on
      Windows; SDL's Vulkan swapchain then takes premultiplied alpha, and
      the frame is cleared to the glass's tint. SDL's GPU API refused
      transparent windows on anything but Direct3D 12 (sink's patch), so
      `sdl3-vulkan-transparent-window.patch` lets Vulkan through the same
      check. Frosted glass asks the desktop for a blur (`blur_linux.cpp`):
      `ext_background_effect_manager_v1` on Wayland, which KWin offers now
      (it no longer offers its own `org_kde_kwin_blur_manager`, still used
      where it's the one there), and `_KDE_NET_WM_BLUR_BEHIND_REGION` on
      X11. libwayland-client and libX11 are opened with `dlopen`, as SDL
      does. Elsewhere (GNOME) frosted glass is clear glass. The blur's
      strength is the compositor's. Only the tab a window shows sets its
      backdrop, so a hidden tab's Settings change doesn't take over the
      window. Checked with `WAYLAND_DEBUG`: the blur requested and released,
      ARGB buffers, no protocol errors; X11's property set.
- [x] **Printing** (`print_linux.cpp`): the desktop's own print dialog,
      through xdg-desktop-portal's Print (`PreparePrint`, then `Print` with
      the token it gives back), so it's KDE's dialog on KDE and GNOME's on
      GNOME, and works the same in a sandbox. The text is set as a PDF of
      the paper and orientation chosen there, by Pango and Cairo, laid out
      as on Windows: 10pt monospace, one-inch margins, tabs to every eighth
      column, long lines wrapped, CJK and symbols from fontconfig's
      fallbacks. libdbus, Pango and Cairo are opened with `dlopen` (only
      libdbus's headers are needed to build). It runs on a thread of its
      own, since the dialog is modal for as long as it's open. With no
      portal, the PDF opens in the default viewer to print from there.
      Checked: the PDFs (A4, landscape Letter, wrapping, pages, an
      unwritable path), and the whole exchange against a stand-in portal on
      a private session bus, printing and cancelled. The real dialog wants a
      look by hand. It has no parent window (the portal needs xdg-foreign
      for that on Wayland), so it opens on its own rather than over sink.
- [x] Tests: all 13 pass, the end-to-end ones included. Mouse editing
      against real shells (zsh and bash, with and without sink's
      integration) found one thing: deleting a selection sends Delete, which
      a bare zsh on Linux leaves unbound and types as `~` (macOS's
      `/etc/zshrc` binds it). sink's zsh integration now binds it to
      `delete-char` if it's still unbound after the user's `.zshrc`. The
      bash runs, which looked only for Homebrew's bash and so skipped
      themselves, now use the system's bash 5 on Linux.
- [x] **fish** (all platforms): fish 4.1 and up marks its own prompt
      (OSC 133) and reports its folder (OSC 7), so it has no integration
      script. It also asks, with `click_events=1` on its prompt mark, to be
      sent clicks on its command line as mouse presses and place its own
      cursor; sink does, since fish indents the lines of a block and the
      screen can't tell that indent from text. fish (4.1 to at least 4.9)
      takes the click's column as the index of a character in the row, so
      sink sends the position counted in characters; a two-column character
      left of a click would otherwise put it a character too far right. With
      such a shell, Enter doesn't end the line (fish takes it as a new line
      of an unfinished command); its OSC 133;C does. Deleting a selection
      counts characters without fish's indent. The end-to-end tests run fish
      (`--shell fish`, every scenario: blocks, history, wide characters,
      resizes, a real autosuggestion), and its own syntax where it differs.
- [x] **Packaging** (`releases/linux/build.sh`, the counterpart of
      `releases/windows/build.ps1`): checks the tree, builds everything,
      tests, stages, and writes the AppImage, its `.zsync` and the AUR files
      to `releases/out/<version>/`.
    - `cmake --install` lays sink out for both packages: `bin/sink`, the
      vendored libraries in `lib/sink`, resources and licences in
      `share/sink`, and the desktop file, icons and AppStream metadata.
    - The build runs in Ubuntu 22.04's base image, entered with `unshare`
      (no Docker, no root), so sink runs with glibc 2.35 and later. The C++
      library is linked in, as sink needs a newer one than that system's.
      The script fails if anything needs a newer glibc, or a library that's
      neither in the package nor on every system.
    - FFmpeg needs libva, which has to be the system's own to match its
      drivers. `AppRun` turns to a bundled copy only when there isn't one.
    - What an AppImage puts in the environment (`APPDIR`, `ARGV0`...) is
      taken out before a shell starts (`src/appimage.hpp`), and the
      `sinkview` stub runs the `.AppImage` itself, not its mount, which is
      gone when sink quits.
    - Updates: the AppImage names this repository's latest release, for
      AppImageUpdate, AppImageLauncher and Gear Lever; both the `.AppImage`
      and the `.zsync` have to be uploaded to it. Sparkle and WinSparkle
      don't apply, and AUR users update through their package manager.
    - The AUR's `rainsink` builds from the release's tag, with the vendored
      sources listed from the pins in `vendor/build_*.sh`
      (`make_pkgbuild.py`, `PKGBUILD.in`).

Next, roughly in order:

5. **Windows onto shared tab windows:** define `SINK_SHARED_TAB_WINDOWS` on
   Windows and drop `win_frame.cpp`'s grouping of a window per tab (its
   `add_tab`, `select_tab`, `move_tab`, `tabs_of`, and `presented`'s waiting
   for a tab to draw), keeping the frame, hit-testing and swapchain. Needs a
   Windows build and test. Then New Tab with Shell from `/etc/shells` on
   Linux.
6. **HDR:** the code is shared and the pieces are there. With HDR text on,
    the renderer gets a 16-bit float swapchain (`R16G16B16A16_FLOAT`,
    Vulkan's extended linear sRGB, tagged by NVIDIA's driver as
    Windows-scRGB for KWin's `wp_color_manager_v1`), with HDR on or off,
    and SDL reports the window's HDR state and headroom. On the RTX 3080's
    display KDE gives a peak of 344 nits against an SDR white of 343, so
    there's no headroom to see brighter-than-white text there. Measured
    from screen captures of sink full screen on KDE (Wayland): with HDR
    text on, the background is as without it, but the brightest pixels
    (white text, the cursor) stop at #a7a7a7, 80/203 of white, with HDR on
    or off; on X11 they're white. Not understood yet: making SDL's SDR
    white 203/80 on Wayland (as the protocol suggests for Windows-scRGB)
    brightened the background instead and left the cap, so it was taken
    back out. Wants a look by eye on KDE and a display with real headroom,
    and an HDR video (none in the repository; sink's FFmpeg can't encode
    one).
7. **Publishing to the AUR:** not until sink is installed and working from
   the package on Kady's machine, and the GitHub release with Linux in it is
   out. The README gets its line about `rainsink` then.
8. **CI:** an `ubuntu-24.04` job beside the macOS and Windows ones.

## Open problems

None known.
