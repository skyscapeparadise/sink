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
  supported through `[shell] command`.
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
./vendor/build_windows_deps.sh     # zlib, SDL3 (+ sink's patch), SDL3_image,
                                   # libpng, FreeType, HarfBuzz, SDL3_ttf,
                                   # glslang, SPIRV-Cross
cmake -S . -B build-win -G "Visual Studio 17 2022" -A x64
cmake --build build-win --config Release
ctest --test-dir build-win -C Release -LE integration
```

`build_windows_deps.sh` reads every version and SHA-256 from the macOS
`vendor/build_*.sh` scripts, so the two platforms build the same releases.
CMake finds Visual Studio's own copy of itself if `cmake` isn't on PATH.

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
- [x] Unit tests: all six suites pass on Windows.

Next, roughly in order:

1. **FFmpeg on Windows (blocks `sink.exe` itself).** Its configure/make
   build needs MSYS2 (and nasm). Build it LGPL and decode-only as on macOS,
   with D3D11VA instead of VideoToolbox. Until then CMake skips the targets
   that play video, `sink` among them.
2. **Platform shell layer:** a Windows implementation of `macos_menu.h`'s
   interface (menus, the `*_requested` flags, tabs, full screen, the
   taskbar badge, opening URLs, printing). Ctrl shortcuts in place of Cmd.
3. **Shaders:** a single source for the background, CRT, hue shift and shader
   backgrounds, built for D3D12/Vulkan as well as Metal; user shaders through
   SPIRV-Cross's HLSL backend, which is already built.
4. **Fonts:** DirectWrite in place of CoreText (`system_fonts.cpp`), for
   lookup by name and fallback.
5. **Video:** D3D11VA decoding; HDR through SDL's scRGB swapchain.
6. **Shell integration:** PowerShell (prompt hooks for OSC 133 and OSC 7),
   cmd (PROMPT with escapes), Git Bash (the existing bash script, paths as
   `C:/...`), WSL (WSLENV to carry the variables in, `/mnt/c` paths, OSC 7
   paths that are Linux paths).
7. **Window chrome:** Mica, dark title bar, snap layouts; frosted/clear
   desktop backgrounds through DWM.
8. **sinkview:** a small console-subsystem `sinkview.exe` beside a GUI
   `sink.exe` (a GUI program can't write to the console it's started from).
9. **Packaging and updates:** installer (MSIX or Inno Setup), code signing,
   an update path in place of Sparkle.
10. **CI:** a `windows-latest` job beside the macOS one.
11. **Port `prompt_editing_e2e`** onto PTYBridge with a PowerShell variant.

## Open problems

- **ConPTY on Windows 10 doesn't pass every sequence through.** The ConPTY
  built into Windows 10 re-renders what programs print rather than passing it
  straight through, and drops what it doesn't understand: sixel and kitty
  graphics (DCS/APC), the kitty keyboard protocol, and possibly OSC 133 and
  synchronized output. Windows Terminal and WezTerm get around this by
  shipping their own `conpty.dll` + `OpenConsole.exe` from microsoft/terminal
  (MIT), which has a passthrough mode. sink most likely needs to do the
  same for inline images and the keyboard protocol to work on Windows 10.
  This needs verifying sequence by sequence.
- **No pixel size.** ConPTY has no equivalent of `ws_xpixel`/`ws_ypixel`, so
  `sinkview` has to ask the terminal (CSI 14/16 t) instead of the kernel.
- **Hardening gaps under MSVC.** There's `/GS`, `/guard:cf`, `/CETCOMPAT` and ASLR,
  but no equivalent of `-ftrivial-auto-var-init=zero`, and STL bounds checks
  (`_MSVC_STL_HARDENING`) need VS 17.14 (this machine has 17.10). Updating
  Visual Studio closes the second gap; clang-cl would close both and also
  restore `-falign-functions=64` for benchmarking.
- **Colour management for pictures.** WIC doesn't convert from an embedded
  profile on its own; Display P3 pictures look slightly washed out until
  `IWICColorTransform` is wired in.
- **Stub commands in Git Bash and WSL.** `sinkdemo`, `sinksing` and
  `sinkview` are `.cmd` files, which PowerShell and cmd find by bare name but
  bash doesn't.
- **Performance parity** has to be measured, not assumed: `sink_bench` and
  `pty_bench` against the macOS numbers, and MSVC against clang-cl.
