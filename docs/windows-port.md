# sink on Windows

The plan for bringing sink to x64 Windows 10 and 11, and where it stands.
The goal for 1.0 is the whole macOS feature set, with Windows conventions
(modern ones: Mica, Fluent, Ctrl shortcuts) wherever macOS conventions show
through today. sink's own UI (settings, the colour picker, sinkdemo) stays as
it is on both.

## Decisions

- **One codebase.** Platform code sits behind the existing interfaces, in
  `*_win.cpp` files beside the POSIX/Cocoa ones (`pty_bridge_win.cpp`,
  `private_files_win.cpp`), or `#if defined(_WIN32)` where the difference is a
  few lines. macOS keeps building at every step.
- **Shells:** PowerShell by default, preferring PowerShell 7 (`pwsh`) when it's
  installed, otherwise Windows PowerShell 5.1. cmd, Git Bash and WSL are all
  supported, as the default through `[shell] command` or for one tab from
  the menu's New Tab with Shell.
- **Files:** `%APPDATA%\sink` holds `sink.toml`, the shell integration and
  the stub commands: where Windows apps keep their settings. `~` in
  `sink.toml` means `%USERPROFILE%`.
- **Toolchain:** Visual Studio 2022 (MSVC), x64, through CMake's Visual Studio
  generator, so no developer prompt is needed.
- **Shaders:** move from hand-written MSL to one source compiled for each
  backend (Metal, Direct3D 12, Vulkan), with no loss of speed on macOS.

## Building

In Git Bash (it comes with Git for Windows):

```sh
./vendor/build_windows_deps.sh     # zlib, SDL3 (+ sink's patches), SDL3_image,
                                   # libpng, FreeType, HarfBuzz, SDL3_ttf,
                                   # glslang, SPIRV-Cross, Microsoft's ConPTY
./vendor/build_ffmpeg_windows.sh   # FFmpeg, in MSYS2 (see the script's top)
cmake -S . -B build-win -G "Visual Studio 17 2022" -A x64
cmake --build build-win --config Release
ctest --test-dir build-win -C Release -LE integration
```

`build_windows_deps.sh` reads every version and SHA-256 from the macOS
`vendor/build_*.sh` scripts, so the two platforms build the same releases.
CMake finds Visual Studio's own copy of itself if `cmake` isn't on PATH.
CI does the same on `windows-2025` (`.github/workflows/ci.yml`).

## Status

Done:

- [x] Vendored dependencies build with MSVC, checksums verified.
- [x] `.gitattributes` keeps scripts, patches, shell integration and the
      published schema LF on Windows checkouts (autocrlf broke all of them).
- [x] **PTY: ConPTY.** Overlapped named pipes keep the reader's 100 ms idle
      tick; `PIPE_NOWAIT` stands in for `O_NONBLOCK`; a job object stands in
      for the process group (and kills the shell's whole tree if sink dies);
      the shell's process handle signals its exit, since conhost keeps the
      pipe open. Tested with PowerShell, cmd, Git Bash and WSL
      (`pty_windows_test`), including shutdown while the console is flooding.
- [x] `private_files` on ACLs: owner must be the user, no write ACE for
      Everyone / Users / Authenticated Users / Interactive, no junctions.
- [x] `sink.toml` saving: temp file, `FlushFileBuffers`, `ReplaceFileW`
      (keeps the original's ACL, as macOS keeps its mode).
- [x] Pictures through WIC (`picture.cpp`): JPEG, PNG, GIF, TIFF, BMP, plus
      HEIC/WebP/AVIF/JXL with the Store codecs; EXIF orientation applied.
- [x] OSC 7 `file:///C:/...` paths.
- [x] FFmpeg 8.1.3, LGPL-2.1 and decode-only like macOS, built with MSVC in
      MSYS2 (`vendor/build_ffmpeg_windows.sh`), with D3D11VA hardware
      decoding for H.264, HEVC, VP9 and AV1, checked after configure.
- [x] **`sink.exe` runs:** PowerShell at the prompt over the pool video,
      decoded on the GPU; closing the window ends its shells.
- [x] `platform_win.cpp`, the first Windows implementation of `macos_menu.h`:
      the request flags, links (http/https/mailto only, as on macOS), full
      screen, maximize/restore, and resources from `resources\` beside
      `sink.exe`. Menus, tabs, the taskbar badge, printing and backdrops are
      no-ops until the items below.
- [x] Tests: the six unit suites, `pane_lifetime` (both modes) and
      `pty_windows` pass. `prompt_editing_e2e` and `concurrent_parse` are
      POSIX by design (forkpty; exact byte replay through `/bin/sh`) and
      aren't built on Windows yet.
- [x] **sink's own title bar** (`win_frame.cpp`, `title_bar.cpp`), as Kady
      chose: where the Windows-native option is dated (a menu bar, no tabbed
      windows), sink's look wins. Tabs, a menu button, a new-tab button and
      minimize/maximize/close, drawn in Settings' style, in the title bar
      itself. Windows still manages the window through hit-testing: drag,
      double-click, Aero Snap, top-edge resize, the system menu, and snap
      layouts over maximize on Windows 11. Dark window chrome.
- [x] **Tabs:** each tab is a window, as on macOS, grouped by sink: one
      shown at a time, in one place. A tab's x closes the tab; the window's
      close (button, Alt+F4) closes all of its tabs, as in every tabbed
      Windows app. New windows and tabs appear once they've drawn, so
      there's no white flash.
- [x] **Scaling.** SDL works in pixels on Windows (a pixel density of 1 even
      at 150%), so sink's points there are pixels over the display's scale,
      the same points as on macOS: one conversion of event coordinates as
      they arrive, window sizes and the pointer through helpers, and the
      display scale as the density. When Windows' zoom changes, or a window
      moves to a display with another scale, windows keep their size in
      points (`WM_DPICHANGED`; SDL's own handling would keep their pixel
      size) and the text is rasterized again, Settings' included.
- [x] Settings at the right size, with its logos and a dark title bar.
- [x] The icon (`windows/sink.ico`, from the 1024px Icon Composer export by
      `tools/make_windows_icon.ps1`) and version information in `sink.exe`.
- [x] **Shaders** (`gpu_shader.cpp`): the gradient and gel backgrounds, the
      CRT effect and hue shift are written once, in GLSL, and so are shader
      backgrounds. glslang makes SPIR-V of them, which Vulkan takes as it is;
      for Direct3D 12 (what SDL picks on Windows) SPIRV-Cross makes HLSL and
      Microsoft's compiler makes DXIL of that, as sink runs.
      `dxcompiler.dll` and `dxil.dll` come from the Windows SDK and are copied
      beside `sink.exe`; both are redistributable. Two things Direct3D is
      strict about: it has to be DXIL, not the older DXBC, as SDL's own
      shaders are (a mixed pipeline fails to build, and nothing draws), and a
      shader has to read both of SDL's vertex outputs, or the registers don't
      line up. macOS still uses the hand-written Metal for sink's own shaders
      until the translated ones have been timed against them there.
- [x] **The clear and frosted glass backgrounds.** Windows only honours the
      alpha of a swapchain made for DirectComposition, and SDL's Direct3D 12
      backend makes one for the window (`CreateSwapChainForHwnd`), which is
      opaque. So sink carries a second SDL patch
      (`vendor/patches/sdl3-d3d12-transparent-window.patch`): a window
      created `SDL_WINDOW_TRANSPARENT` gets a composition swapchain, with
      premultiplied alpha, published as a window property, and
      `win_frame::bind_swapchain` puts it in a DirectComposition visual on
      the window. sink's terminal windows are always made that way; the
      opaque backgrounds cover every pixel and look as before. Frosted glass
      adds Windows' blur behind the window (the accent policy, as Windows
      Terminal used): it has one strength, so roughness only turns it on.
      Tested on Windows 10, including resizing. (With SDL's GPU debug mode
      on, SDL asserts on the first frame after a resize, because the
      renderer sets the new viewport just before the swapchain resizes.
      Release runs are unaffected.)
- [x] **The menu** behind the title bar's ☰ (`title_bar.cpp`): macOS's menu
      bar in one card, in sink's style. New Tab/Window and the preset
      submenus first, then Edit, View and Panes as submenus (a flat list
      didn't fit a default-size window), then Settings, Close Tab, Exit.
      Mouse and keyboard (arrows, Enter, Esc); each item shows its key as
      `[keybindings]` has it.
- [x] **Shortcuts.** Windows has its own default keys (`keybindings.cpp`),
      after Windows Terminal: Ctrl+Shift for sink's commands, so Ctrl alone
      stays the shell's (Ctrl+C, Ctrl+W, Ctrl+V...); Ctrl+=/-/0 and Ctrl+,;
      Alt+arrows and Alt+Shift+=/- for panes; Ctrl+Tab, Ctrl+Shift+Tab and
      Ctrl+Alt+1-9 for tabs; F11 for full screen (new actions `next_tab`,
      `previous_tab` and `full_screen`, unbound on macOS, where the system
      has them). AltGr, which Windows reports as Ctrl+Alt, isn't taken for
      Ctrl+Alt. The Windows key, Alt+F4, Alt+Tab and Ctrl+Esc are reserved.
      Links open on Ctrl+click.
- [x] **Fonts** (`system_fonts.cpp`): DirectWrite in place of CoreText. A
      font is found by family (any case), full or PostScript name, and
      DirectWrite says which face of a `.ttc` it means. The fallback chain
      has Windows' faces where macOS has its own -- Consolas for box drawing,
      Segoe UI Symbol for braille and symbols, Microsoft YaHei for CJK,
      Segoe UI Emoji (in colour, through FreeType's COLR support) -- and,
      for anything none of them covers, DirectWrite's own fallback is asked
      once per character and the font it names joins the chain: Hangul,
      Arabic, Devanagari and the rest. Tested with all of those.
- [x] **Tabs:** dragging a tab along the strip reorders it (the drag carries
      on in whichever tab's window Windows sends it to, since pressing a tab
      shows it); a middle click closes one. While input is broadcast, sink's
      taskbar buttons carry Windows' warning icon, as macOS badges the Dock
      icon: set again whenever a tab is shown, since each gets a new button.
- [x] **Printing** (`print_win.cpp`): Print… in the menu and Ctrl+Shift+P
      bring up the Windows print dialog; the text goes out as macOS lays it
      out (a monospaced 10pt face, Consolas here, lines wrapped, one-inch
      margins). `print_windows_test` prints through Microsoft Print to PDF
      without a dialog. (Printing with nothing selected gave blank pages on
      both systems: `get_all_text` had lost the line that writes each row's
      characters. Fixed, with a test.)
- [x] **Microsoft's ConPTY, bundled** (`vendor/build_windows_deps.sh`,
      `pty_bridge_win.cpp`): `conpty.dll` and `OpenConsole.exe` from the
      `Microsoft.Windows.Console.ConPTY` NuGet package (MIT, pinned and
      checked like every other dependency), beside `sink.exe`. Windows 10's
      own ConPTY re-renders what programs print: it drops sequences it
      doesn't know (kitty graphics, sixel) and sends the ones it passes on
      (OSC 133, OSC 7) ahead of the text around them. The bundled one passes
      both through, in order (`pty_windows_test` checks a picture comes
      through). `SINK_CONPTY=inbox` uses the built-in one, to compare. Both
      drop the backslash of an `ESC \` string terminator, so sink's own
      sequences end in BEL.
- [x] **Shell integration** for all four shells, each telling sink where
      prompts start (OSC 133) and where the shell is (for new tabs and
      splits), with your own startup files loading as they always do:
      PowerShell (5.1 and 7) runs `shell-integration/powershell/sink.ps1` as
      a `-NoExit -EncodedCommand`, after the profile and whatever the
      execution policy; cmd gets it through `PROMPT`, the directory going as
      ConEmu's OSC 9;9, which sink now reads; Git Bash runs the bash script
      as it is (sink maps `/c/...` to `C:/...`); WSL gets the bash and zsh
      integrations through `WSLENV`, and they report `/mnt/c/...` as `C:/...`
      and the distro's own files as `\\wsl.localhost\<distro>\...`.
      `pty_windows_test` checks each shell's first prompt. Tabs are titled
      after the shell until it titles itself.
- [x] **sinkview** (`src/sinkview_main.cpp`): `sink.exe` is a GUI program
      now (no console window from Explorer or the Start menu; its options
      attach to the console they're run from), and pictures go out through
      a small console `sinkview.exe`, which is also the `sinkdemo` and
      `sinksing` stubs. As `.exe` copies rather than batch files, Git Bash
      runs them by bare name.
- [x] **CI:** a `windows-2025` job beside the macOS one: the dependencies
      (cached), the build, and the quick tests.
- [x] **`prompt_editing_e2e` on Windows:** the shells run through PTYBridge
      (ConPTY, as in the app). Git Bash runs every bash scenario; PowerShell
      the single-line ones, set up as sink's integration sets it up (the
      other scenarios are bash and zsh syntax, PSReadLine's Windows keys
      don't delete with Ctrl+D, and PSReadLine 2.0 doesn't redraw for a new
      width). The run turned up that Windows PowerShell 5.1 draws typed CJK
      as `?` in the console's old code page, so sink's integration now sets
      its output encoding to UTF-8 there (the one thing it changes about the
      shell; PowerShell 7 is left alone).
- [x] **Updates** (`src/win_update.cpp`): WinSparkle 0.9.4, Sparkle's
      Windows counterpart, reading the Mac's appcast and checking downloads
      against the Mac's EdDSA key; the feed URL and key live once, in
      `CMakeLists.txt`, for both. `releases/publish_update.sh <tag>
      <installer.exe>` adds a Windows item to the feed (`sparkle:os`
      "windows-x64"; the Mac item is now marked "macos", since WinSparkle
      would take an unmarked enclosure as its own), signs the installer with
      the same key, and turns the release notes into HTML for WinSparkle's
      window. Checks are daily from the first launch, as on the Mac, and
      "Check for Updates…" is in sink's menu. Only a packaged sink updates:
      WinSparkle.dll has to be beside `sink.exe`, and
      `build_windows_deps.sh` keeps it out of the folders copied next to
      every build. Tested against a local feed with a throwaway key: the
      Windows item chosen over a newer Mac one, the download's signature
      checked, the installer run and sink closed for it; a tampered download
      refused. `sink.exe` gained an application manifest (Windows 10/11 and
      the current common controls); without it Windows reports version 6.2
      and WinSparkle turned down any update needing Windows 10.
- [x] **Installer** (`releases/windows/`): Inno Setup, as rainyday's and
      railroad's Windows releases are. `build.ps1` builds from scratch,
      runs the quick tests, stages the app folder (with WinSparkle, the
      Visual C++ runtime deployed app-local, and every licence), checks no
      binary names the build machine, signs with SSL.com eSigner
      (`sign.cmd`, the account from the environment) and compiles
      `sink.iss`. It installs per user by default
      (`%LOCALAPPDATA%\Programs\Rain Multimedia\sink`, no administrator
      prompt for it or its updates), with all users offered on the first
      page. WinSparkle runs it with `/SILENT /SP- /NOCANCEL
      /SUPPRESSMSGBOXES`, and it opens sink again afterwards. The wizard's
      picture is a slice of `backgrounds/sinkpool.mp4`
      (`windows/installer/wizard.png`: the frame at 0 s, full height, from
      the middle, with the lane lines running off), resampled for each
      display scale.
- [x] **HDR** on an HDR display, measured through desktop duplication. HDR
      text never had SDL's scRGB swapchain on Windows: SDL asked the 8-bit
      one whether it could present scRGB, which it never can
      (`vendor/patches/sdl3-d3d12-scrgb-swapchain.patch`). With it, three
      things showed: sink's own shaders (hue shift, CRT, the gel and
      gradient, user shaders) came out at a third of the brightness, since
      SDR white is 3 in scRGB at 240 nits and only SDL's drawing was scaled
      for it (`gpu_shader::target_sdr_white`); HLG videos were decoded as
      PQ by SDL, which has no HLG, peaking near 150 in scRGB, so they draw
      through sink's own shader now (`src/hlg_video.cpp`); and the glass
      tint wanted premultiplying in linear light. All three are shared with
      the Mac, where SDR white is always 1 and only the HLG fix shows.

- [x] **sinkview, sinkdemo and sinksing** in every shell. ConPTY has no pixel
      size, so `sinkview` asks the terminal for the cell size (CSI 16 t);
      pictures had come out taller than the window. The demo stubs wait
      until the show is over (`PTYBridge::demo_end`), and sink has ConPTY
      take its cursor, so the shell's prompt comes back at the top after
      `sinkdemo` and below the lyrics after `sinksing`, rather than blank or
      over them. Clear Screen keeps the prompt's rows for PowerShell, whose
      Ctrl+L only scrolls them up. In WSL, sink's bash and zsh integration
      defines the three commands (Linux runs Windows programs only as
      `.exe`), passes a picture's Linux path as its Windows one, and asks
      the cell size there: `sinkview.exe`'s output goes through `cat`,
      since written to the console from Windows the picture came out as
      text.

- [x] **Clicks across an emoji.** Once a character past U+FFFF (most emoji)
      is left of the cursor, both shells put the cursor in the wrong column
      (PSReadLine 2.0 takes it to be four columns wide; Git Bash's readline
      drifts by one), so a click counted from the cursor landed a character
      off. On a single line holding such a character, a click now goes to
      the start of the line (Home), where both are right, and steps along
      from there, in UTF-16 units for PowerShell, which steps a unit at a
      time. `prompt_editing_e2e`'s "wide characters" runs on Windows again:
      80/80 in both shells, and every other scenario unchanged.

- [x] **Colour profiles in pictures** (`picture.cpp`): WIC's format
      converter doesn't colour-manage, so a picture with an embedded profile
      such as Display P3 came out less saturated than on macOS. The frame's
      profile is now converted to sRGB with a WIC colour transform (not for
      CMYK, and the picture is left as it was if WIC can't use the profile).
      Checked with swatches tagged with a Display P3 profile: within one step
      of the sRGB values worked out by hand (215,92,96 for 215,93,97); tagged
      sRGB and untagged pictures come out unchanged.

- [x] **Video frames stay on the GPU** (`src/video_d3d12.cpp`). FFmpeg
      decodes with D3D12VA on the renderer's own Direct3D 12 device, and each
      frame's two planes are copied into the video texture on SDL's queue,
      after the decoder's fence; frames used to be read back to the CPU and
      uploaded again. SDL doesn't expose its device, queue or textures, so a
      local patch does (`vendor/patches/sdl3-gpu-video-interop.patch`), and
      FFmpeg is built with the D3D12VA decoders. 8-bit video is NV12 now,
      two planes as the decoder has them. D3D11VA through the CPU is left
      for when any of it isn't there. Measured over 10 s: the 4K HLG test
      video went from 78% of a core to 4%, `sinkpool.mp4` from 46% to 3%;
      the pictures match, HDR peaks are as before, and switching HDR text
      while it plays reopens it cleanly.
- [x] **Picking a shell from the GUI:** the menu's New Tab with Shell, and
      right-clicking the title bar's +, list the shells installed here:
      PowerShell 7, Windows PowerShell, Command Prompt, Git Bash (from Git
      for Windows' own folder, not the WSL `bash` on PATH) and each WSL
      distro registered for the user (`wsl -d <name>`; Docker Desktop's
      left out). The pick is for that tab only, and its splits run the
      same shell; New Tab and the + still open `[shell]`'s. cmd can't
      start in a `\\wsl.localhost` folder, so it starts in the usual place
      when it's opened from one. Checked by hand: Ubuntu from the +, then
      Command Prompt from the menu (in the Ubuntu tab's folder), and a
      split of it.

Next, roughly in order:

1. **Windows 11 materials:** acrylic (`DWMWA_SYSTEMBACKDROP_TYPE`) for the
   frosted glass and Mica behind the title bar ("title_bar", macOS's
   vibrancy), where Windows 11 has them. Needs testing on Windows 11.
2. **macOS on the shared shaders:** time SPIRV-Cross's Metal against the
   hand-written shaders on a Mac, and drop the hand-written ones if it keeps
   up.

## Open problems

- **Hardening gap under MSVC.** There's `/GS`, `/guard:cf`, `/CETCOMPAT`, ASLR
  and STL bounds checks (`_MSVC_STL_HARDENING`, VS 17.14), but no supported
  equivalent of `-ftrivial-auto-var-init=zero`. clang-cl would close it and
  also restore `-falign-functions=64` for benchmarking.
- **Shell startup cost.** A process takes tens of milliseconds to start under
  ConPTY (macOS: about one), which new tabs and splits will feel. Worth
  measuring once tabs exist.
- **Parallel builds** can race generating the embedded shell scripts for
  two targets at once (MSB8066 on `shell_integration_scripts.inc`); building
  again succeeds.
- **The cursor after an emoji, in the shells.** Windows PowerShell's
  PSReadLine 2.0 takes a character past U+FFFF to be four columns wide, so
  with one left of it the cursor shows two columns right of where it is;
  Git Bash's readline is a column off depending on how it got there. Sink
  draws where they say. Clicks work round it (see "Clicks across an emoji"
  above); PowerShell 7's newer PSReadLine may not have it.
- **PowerShell without shell integration.** PSReadLine redraws a line from
  the start of the row, which loses sink the start of the command line when
  nothing marks it (OSC 133;B), so clicks on the prompt move the cursor.
  With the integration on, as it is by default, they don't.
- **Performance parity** has to be measured, not assumed: `sink_bench` and
  `pty_bench` against the macOS numbers, and MSVC against clang-cl.
