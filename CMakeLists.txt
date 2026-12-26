cmake_minimum_required(VERSION 3.20)

# Pin the minimum macOS version rather than letting it default.
#
# With this unset, clang targets whatever the machine doing the build happens
# to be running (clamped to the SDK), so the floor moved on its own whenever
# the build machine was updated: 0.9.0 shipped requiring 26.0, and the first
# build after an OS update silently produced a binary demanding 26.5 -- cutting
# off every user between the two for no reason anyone chose.
#
# Set before project() deliberately: CMake bakes this into the compiler checks
# it runs there, and a value arriving afterwards only reaches some of the
# flags. 26.0 is what is already in the wild (and what the vendored dylibs are
# built against) -- raise it on purpose, not by upgrading a laptop.
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "26.0" CACHE STRING
        "Minimum macOS version the build targets" FORCE)
endif()

project(SinkTerminal VERSION 1.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# One source of truth for the version: the project() line above. It used to be
# repeated in main.cpp's SDL metadata and in releases/package.sh's Info.plist,
# which is how the plist ended up saying 0.8 while three other places moved on.
# releases/package.sh reads the same project() line rather than carrying a
# fourth copy.
#
# SINK_VERSION_NUM is the flat integer form secondary DA reports (CSI > c),
# where the convention is a bare patch level: 0.8.0 -> 800.
math(EXPR SINK_VERSION_NUM
     "${PROJECT_VERSION_MAJOR} * 10000 + ${PROJECT_VERSION_MINOR} * 100 + ${PROJECT_VERSION_PATCH}")
add_compile_definitions(
    SINK_VERSION="${PROJECT_VERSION}"
    SINK_VERSION_NUM=${SINK_VERSION_NUM}
)

# Where a packaged sink looks for updates, and the EdDSA key it trusts them
# from -- the same on both systems: one appcast, attached to the latest GitHub
# release, with an item for each (releases/publish_update.sh). macOS reads
# these from Info.plist, which releases/package.sh fills in from these two
# lines; Windows from sink.exe's resources (windows/sink.rc.in).
set(SINK_UPDATE_FEED_URL "https://github.com/skyscapeparadise/sink/releases/latest/download/appcast.xml")
set(SINK_UPDATE_PUBLIC_KEY "C8yQWWr+t9Z2xCdOovTL0KPcM0JFrLmR9vLdC4R2XrE=")

# Default to an optimized build. With CMAKE_BUILD_TYPE unset CMake passes no
# -O flag at all, so every build -- including the one that gets packaged into
# sink.app -- was compiled at -O0. On the parser benchmark that costs between
# 2.5x (UTF-8) and 7x (cursor-heavy) throughput.
# Override for development with: cmake -B build -DCMAKE_BUILD_TYPE=Debug
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING
        "Build type (Debug, Release, RelWithDebInfo, MinSizeRel)" FORCE)
endif()
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")

# Hardening. sink parses whatever bytes reach the terminal -- a file you cat,
# an ssh session -- so a memory bug in its own code is reachable by anyone who
# can put text in front of you. These make such a bug stop the program instead
# of handing over control. Apple's toolchain already gives PIE (ASLR) and a
# basic stack protector; this adds what it does not:
#
# - libc++ hardening: bounds checks on vector/string/span/string_view indexing,
#   optional and iterator misuse. A violation traps. This is what stands in for
#   _FORTIFY_SOURCE in C++: the SDK defines it, but its checked memcpy etc. are
#   macros that libc++'s headers remove, so C++ code never gets them.
# - -fstack-protector-strong: canaries on every function with a local array or
#   address-taken local, not only those with char buffers.
# - -ftrivial-auto-var-init=zero: an uninitialized local reads as zero rather
#   than whatever the stack last held.
# - format-string misuse as an error.
#
# Applies to every target, tests included, so the suites run with the same
# checks the app ships with. Vendored libraries are built by their own scripts
# and are not affected.
if(MSVC)
    # MSVC's nearest equivalents. /GS is its stack protector (on by default;
    # stated so it can't quietly go away), /guard:cf is control-flow guard, and
    # /CETCOMPAT opts into hardware shadow stacks where the CPU has them.
    # _MSVC_STL_HARDENING (VS 17.14 and later) is the counterpart of libc++'s
    # fast hardening mode: bounds checks on operator[], front(), back() and the
    # like, which stop the program rather than read past the end. MSVC has
    # no supported equivalent of -ftrivial-auto-var-init; that one stays open
    # (see docs/windows-port.md).
    #
    # /utf-8: sources and string literals are UTF-8 (box drawing, emoji in the
    # tests); without it MSVC reads them in the system code page.
    # /Zc:__cplusplus: report the real standard rather than 199711L.
    add_compile_options(/GS /guard:cf /utf-8 /permissive- /Zc:__cplusplus /Zc:preprocessor)
    add_link_options(/guard:cf /CETCOMPAT /DYNAMICBASE /HIGHENTROPYVA)
    # windows.h: no min/max macros (they break std::min), and skip the rarely
    # used parts. Windows 10 1809 is the floor: it's where ConPTY arrived.
    add_compile_definitions(_MSVC_STL_HARDENING=1)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A000006)
    # POSIX headers MSVC lacks but that have a direct equivalent (strings.h).
    include_directories(BEFORE SYSTEM "${CMAKE_CURRENT_SOURCE_DIR}/src/compat/win")
    # WIC for pictures (picture.cpp) and the COM it runs on.
    # comctl32 for window subclassing and dwmapi for the frame (win_frame.cpp).
    # dbghelp for the crash log's call stack (crash_log_win.cpp).
    link_libraries(windowscodecs shlwapi ole32 comctl32 dwmapi dcomp dwrite dbghelp)
else()
    add_compile_definitions(_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST)
    add_compile_options(
        -fstack-protector-strong
        -ftrivial-auto-var-init=zero
        -Wformat
        -Werror=format-security
    )
endif()

# Every function starts on a 64-byte (cache line) boundary. Without this, where
# a hot loop lands relative to cache lines depends on the size of everything
# linked before it, so an unrelated edit -- or just building in a different
# directory -- moved parser throughput 3-5%: two builds of identical source had
# identical instructions with the parser shifted 48 bytes. Aligned, a
# function's internal layout no longer depends on its neighbours, and
# benchmarks of two builds compare the code rather than where it happened to
# land. Here, not only in the benchmark build, so what's measured is what ships.
if(NOT MSVC)
    add_compile_options(-falign-functions=64)
endif()

# ThreadSanitizer, for finding data races between sink's threads (pty readers,
# video decoding, sinkdemo, and parsing once it moves off the main thread --
# see docs/threading-plan.md). Its own build directory, never a release:
#   cmake -B build-tsan -DSINK_TSAN=ON && cmake --build build-tsan
#   (cd build-tsan && ctest)
# Vendored libraries aren't instrumented, so races inside SDL or FFmpeg go
# unseen; races in sink's own code, including its calls into them, are found.
option(SINK_TSAN "Build with ThreadSanitizer" OFF)
if(SINK_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=thread)
endif()

# Find SDL3, SDL3_ttf, and SDL3_image
# 3.4.0 minimum: the video background hue-shift effect uses the GPU render
# backend and SDL_GPURenderState custom-shader API, both added in 3.4.0.
#
# Prefer the vendored SDL3 (vendor/build_sdl3.sh). Homebrew's is built for
# whatever macOS the build machine runs, which is how 0.11 shipped an SDL3
# that needs macOS 27 in an app that promises 26.
set(SINK_VENDORED_SDL3 "${CMAKE_CURRENT_SOURCE_DIR}/vendor/sdl3")
if(EXISTS "${SINK_VENDORED_SDL3}/lib/cmake/SDL3/SDL3Config.cmake" OR EXISTS "${SINK_VENDORED_SDL3}/cmake/SDL3Config.cmake")
    message(STATUS "Using vendored SDL3: ${SINK_VENDORED_SDL3}")
    # lib/cmake/SDL3 on macOS; SDL installs to cmake/ on Windows. The prefix
    # path below finds either.
    list(PREPEND CMAKE_PREFIX_PATH "${SINK_VENDORED_SDL3}")
else()
    message(WARNING
        "Vendored SDL3 not found. Falling back to the system one, which may "
        "need a newer macOS than sink supports. Run vendor/build_sdl3.sh.")
endif()
find_package(SDL3 3.4.0 REQUIRED)
# Prefer the vendored SDL3_ttf + HarfBuzz (vendor/build_text_stack.sh).
# Homebrew's harfbuzz links glib (and thus libpcre2 + libintl) and graphite2:
# ~2.2MB for a Unicode backend harfbuzz has built in, and a font technology
# (SIL Graphite) sink never loads.
set(SINK_VENDORED_TEXT "${CMAKE_CURRENT_SOURCE_DIR}/vendor/textstack")
if(EXISTS "${SINK_VENDORED_TEXT}/lib/cmake/SDL3_ttf/SDL3_ttfConfig.cmake" OR EXISTS "${SINK_VENDORED_TEXT}/cmake/SDL3_ttfConfig.cmake")
    message(STATUS "Using vendored SDL3_ttf + HarfBuzz: ${SINK_VENDORED_TEXT}")
    list(PREPEND CMAKE_PREFIX_PATH "${SINK_VENDORED_TEXT}")
else()
    message(WARNING
        "Vendored SDL3_ttf not found. Falling back to the system one, which "
        "pulls in glib/graphite2. Run vendor/build_text_stack.sh.")
endif()
find_package(SDL3_ttf REQUIRED)
# Prefer the vendored SVG-only SDL3_image (vendor/build_sdl3_image.sh).
# Homebrew's enables every format, pulling ~12MB of AVIF/JXL/TIFF/WebP decoders
# and their deps into the bundle for what amounts to two SVG logos.
set(SINK_VENDORED_SDL3_IMAGE "${CMAKE_CURRENT_SOURCE_DIR}/vendor/sdl3_image")
if(EXISTS "${SINK_VENDORED_SDL3_IMAGE}/lib/cmake/SDL3_image/SDL3_imageConfig.cmake" OR EXISTS "${SINK_VENDORED_SDL3_IMAGE}/cmake/SDL3_imageConfig.cmake")
    message(STATUS "Using vendored SDL3_image: ${SINK_VENDORED_SDL3_IMAGE}")
    list(PREPEND CMAKE_PREFIX_PATH "${SINK_VENDORED_SDL3_IMAGE}")
else()
    message(WARNING
        "Vendored SDL3_image not found. Falling back to the system one, which "
        "bundles ~12MB of unused image codecs. Run vendor/build_sdl3_image.sh.")
endif()
find_package(SDL3_image REQUIRED)

# The GLSL -> Metal compiler behind shader backgrounds (glslang and SPIRV-Cross,
# built static by vendor/build_shader_compiler.sh). Required: there's no system
# copy to fall back to.
set(SINK_SHADERC "${CMAKE_CURRENT_SOURCE_DIR}/vendor/shaderc")
# Static libraries are libfoo.a on macOS and foo.lib with MSVC.
if(MSVC)
    set(SINK_STATIC_LIB "<name>.lib")
else()
    set(SINK_STATIC_LIB "lib<name>.a")
endif()
function(sink_static_lib out name)
    string(REPLACE "<name>" "${name}" file "${SINK_STATIC_LIB}")
    set(${out} "${SINK_SHADERC}/lib/${file}" PARENT_SCOPE)
endfunction()
sink_static_lib(SINK_GLSLANG_LIB glslang)
sink_static_lib(SINK_CROSS_MSL_LIB spirv-cross-msl)
if(NOT EXISTS "${SINK_GLSLANG_LIB}" OR NOT EXISTS "${SINK_CROSS_MSL_LIB}")
    message(FATAL_ERROR "The vendored shader compiler isn't built. Run ./build.sh, or vendor/build_shader_compiler.sh "
                        "(vendor/build_windows_deps.sh on Windows).")
endif()
add_library(sink_shader_compiler STATIC src/user_shader.cpp)
target_include_directories(sink_shader_compiler PUBLIC src)
target_include_directories(sink_shader_compiler SYSTEM PRIVATE "${SINK_SHADERC}/include" "${SINK_SHADERC}/include/spirv_cross")
foreach(lib glslang MachineIndependent GenericCodeGen OSDependent SPIRV glslang-default-resource-limits
            spirv-cross-msl spirv-cross-hlsl spirv-cross-glsl spirv-cross-core)
    sink_static_lib(path ${lib})
    if(EXISTS "${path}")
        target_link_libraries(sink_shader_compiler PRIVATE "${path}")
    endif()
endforeach()

# Prefer the vendored LGPL decode-only FFmpeg (built by vendor/build_ffmpeg.sh).
# Homebrew's ffmpeg is configured --enable-gpl --enable-version3, so bundling it
# into sink.app would relicense the app as GPLv3 and drag in ~33MB of encoders
# sink never calls. Fall back to the system one for development, but warn.
set(SINK_VENDORED_FFMPEG "${CMAKE_CURRENT_SOURCE_DIR}/vendor/ffmpeg")
if(EXISTS "${SINK_VENDORED_FFMPEG}/lib/pkgconfig/libavcodec.pc")
    message(STATUS "Using vendored LGPL FFmpeg: ${SINK_VENDORED_FFMPEG}")
    set(ENV{PKG_CONFIG_PATH} "${SINK_VENDORED_FFMPEG}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
else()
    message(WARNING
        "Vendored FFmpeg not found. Falling back to the system FFmpeg, which is "
        "almost certainly GPL and must not be shipped. Run vendor/build_ffmpeg.sh "
        "before packaging a release.")
endif()

# zlib, for kitty graphics' o=z compression. The SDK's own on macOS; Windows
# has none, so there it's vendored (vendor/build_windows_deps.sh).
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/zlib/include/zlib.h")
    set(ZLIB_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/vendor/zlib")
    set(ZLIB_USE_STATIC_LIBS OFF)
endif()
find_package(ZLIB REQUIRED)

# Little CMS on Linux, for pictures' colour profiles (picture.cpp): macOS and
# Windows convert to sRGB themselves. Static, from vendor/build_lcms2.sh.
if(NOT APPLE AND NOT WIN32)
    set(SINK_LCMS2 "${CMAKE_CURRENT_SOURCE_DIR}/vendor/lcms2")
    if(NOT EXISTS "${SINK_LCMS2}/lib/liblcms2.a")
        message(FATAL_ERROR "Vendored lcms2 not found. Run vendor/build_lcms2.sh.")
    endif()
    add_library(sink_lcms2 STATIC IMPORTED)
    set_target_properties(sink_lcms2 PROPERTIES
        IMPORTED_LOCATION "${SINK_LCMS2}/lib/liblcms2.a"
        INTERFACE_INCLUDE_DIRECTORIES "${SINK_LCMS2}/include"
        INTERFACE_LINK_LIBRARIES "m;pthread")
endif()

# Find FFmpeg. pkg-config on macOS; Windows has no pkg-config, so there the
# same PkgConfig:: targets are made by hand from vendor/ffmpeg's import
# libraries and DLLs.
if(WIN32)
    set(SINK_HAVE_FFMPEG ON)
    foreach(pair "AVCODEC;avcodec" "AVFORMAT;avformat" "AVUTIL;avutil" "SWSCALE;swscale")
        list(GET pair 0 var)
        list(GET pair 1 name)
        file(GLOB dll "${SINK_VENDORED_FFMPEG}/bin/${name}-*.dll")
        set(implib "${SINK_VENDORED_FFMPEG}/lib/${name}.lib")
        if(NOT dll OR NOT EXISTS "${implib}")
            set(SINK_HAVE_FFMPEG OFF)
            break()
        endif()
        add_library(PkgConfig::${var} SHARED IMPORTED)
        set_target_properties(PkgConfig::${var} PROPERTIES
            IMPORTED_LOCATION "${dll}"
            IMPORTED_IMPLIB "${implib}"
            INTERFACE_INCLUDE_DIRECTORIES "${SINK_VENDORED_FFMPEG}/include")
    endforeach()
    if(NOT SINK_HAVE_FFMPEG)
        # Bring-up only: without FFmpeg, the targets that need it (sink itself
        # among them) are left out, and the parser, grid and pty tests build.
        message(WARNING "Vendored FFmpeg not found in ${SINK_VENDORED_FFMPEG}; "
                        "skipping sink and every target that plays video.")
    endif()
else()
    set(SINK_HAVE_FFMPEG ON)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(AVCODEC REQUIRED IMPORTED_TARGET libavcodec)
    pkg_check_modules(AVFORMAT REQUIRED IMPORTED_TARGET libavformat)
    pkg_check_modules(AVUTIL REQUIRED IMPORTED_TARGET libavutil)
    pkg_check_modules(SWSCALE REQUIRED IMPORTED_TARGET libswscale)
endif()

# Windows looks for DLLs next to the executable, so copy every DLL a target
# links (SDL3, SDL3_ttf, FreeType, zlib, FFmpeg...) there after it builds.
# (macOS finds the dylibs through rpaths into vendor/ instead.)
# All of them rather than $<TARGET_RUNTIME_DLLS>, which only knows the
# libraries linked directly and so misses FreeType and HarfBuzz behind SDL3_ttf.
if(WIN32)
    # (and OpenConsole.exe, which the bundled conpty.dll starts: vendor/conpty)
    file(GLOB SINK_RUNTIME_DLLS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/*/bin/*.dll"
                                "${CMAKE_CURRENT_SOURCE_DIR}/vendor/conpty/bin/OpenConsole.exe")
    # And Microsoft's shader compiler from the Windows SDK (dxcompiler.dll,
    # with dxil.dll, which signs what it makes; both redistributable):
    # gpu_shader.cpp compiles shaders to DXIL with it as sink runs.
    set(SINK_SDK_BIN "$ENV{ProgramFiles\(x86\)}/Windows Kits/10/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64")
    foreach(dll dxcompiler dxil)
        if(NOT EXISTS "${SINK_SDK_BIN}/${dll}.dll")
            message(FATAL_ERROR "${dll}.dll isn't in the Windows SDK at ${SINK_SDK_BIN}")
        endif()
        list(APPEND SINK_RUNTIME_DLLS "${SINK_SDK_BIN}/${dll}.dll")
    endforeach()
endif()
function(sink_copy_runtime_dlls target)
    if(WIN32 AND SINK_RUNTIME_DLLS)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SINK_RUNTIME_DLLS} $<TARGET_FILE_DIR:${target}>)
    endif()
endfunction()

# The two sources with a separate Windows implementation behind the same
# header: the pty (ConPTY there) and private_files (ACLs rather than modes).
if(WIN32)
    set(SINK_PTY_SOURCE src/pty_bridge_win.cpp)
    set(SINK_PRIVATE_FILES_SOURCE src/private_files_win.cpp)
else()
    set(SINK_PTY_SOURCE src/pty_bridge.cpp)
    set(SINK_PRIVATE_FILES_SOURCE src/private_files.cpp)
endif()

# Shell integration scripts (shell-integration/), embedded in the binary so
# the app installs exactly the version it was built with. Regenerated when a
# script changes.
set(SHELL_INTEGRATION_INC ${CMAKE_BINARY_DIR}/generated/shell_integration_scripts.inc)
set(SHELL_INTEGRATION_FILES
    ${CMAKE_SOURCE_DIR}/shell-integration/zsh/.zshenv
    ${CMAKE_SOURCE_DIR}/shell-integration/zsh/sink-integration.zsh
    ${CMAKE_SOURCE_DIR}/shell-integration/bash/sink.bash
    ${CMAKE_SOURCE_DIR}/shell-integration/powershell/sink.ps1
)
add_custom_command(
    OUTPUT ${SHELL_INTEGRATION_INC}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/generated
    COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/shell-integration
            -DOUT=${SHELL_INTEGRATION_INC}
            -P ${CMAKE_SOURCE_DIR}/cmake/embed_shell_integration.cmake
    DEPENDS ${SHELL_INTEGRATION_FILES} ${CMAKE_SOURCE_DIR}/cmake/embed_shell_integration.cmake
    COMMENT "Embedding shell integration scripts"
)
# What a target needs to spawn shells (PTYBridge) with the integration.
set(SHELL_SPAWN_SOURCES
    ${SINK_PTY_SOURCE}
    ${SINK_PRIVATE_FILES_SOURCE}
    src/shell_integration.cpp
    ${SHELL_INTEGRATION_INC}
)

# Common Source Files
set(SOURCES
    src/main.cpp
    src/kitty_keyboard.cpp
    src/font_manager.cpp
    src/terminal_grid.cpp
    src/terminal_images.cpp
    src/sync_output.cpp
    src/pane_output.cpp
    ${SHELL_SPAWN_SOURCES}
    src/prompt_editing.cpp
    src/ansi_parser.cpp
    src/video_engine.cpp
    src/hlg_video.cpp
    src/video_d3d12.cpp
    src/settings_ui.cpp
    src/sink_demo.cpp
    src/demo_clock.cpp
    src/config.cpp
    src/themes.cpp
    src/keybindings.cpp
    src/toml_edit.cpp
    src/config_store.cpp
    src/system_fonts.cpp
    src/hue_shift.cpp
    src/crt_shader.cpp
    src/background_shader.cpp
    src/shader_background.cpp
    src/gpu_shader.cpp
    src/sinkview.cpp
    src/picture.cpp
)

# macOS Cocoa Menu Integration
if(APPLE)
    list(APPEND SOURCES src/macos_menu.mm)
elseif(WIN32)
    # The same interface (macos_menu.h), for Windows.
    list(APPEND SOURCES src/platform_win.cpp src/print_win.cpp src/win_frame.cpp src/win_update.cpp src/title_bar.cpp
                        src/crash_log_win.cpp)
    # sink.exe's icon (windows/sink.ico, made by tools/make_windows_icon.ps1)
    # and version information.
    set(SINK_ICON_PATH "${CMAKE_CURRENT_SOURCE_DIR}/windows/sink.ico")
    configure_file(windows/sink.rc.in ${CMAKE_BINARY_DIR}/generated/sink.rc @ONLY)
    list(APPEND SOURCES ${CMAKE_BINARY_DIR}/generated/sink.rc windows/sink.manifest)
else()
    # The same interface again, for Linux (docs/linux-port.md).
    list(APPEND SOURCES src/platform_linux.cpp src/win_frame_linux.cpp src/blur_linux.cpp src/print_linux.cpp
        src/primary_paste_linux.cpp
        src/title_bar.cpp)
    # libdbus's headers only: the library itself is opened at run time
    # (print_linux.cpp, primary_paste_linux.cpp), so a system without it still runs sink.
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SINK_DBUS REQUIRED dbus-1)
endif()

if(SINK_HAVE_FFMPEG)
# Renamed executable target to "sink"
add_executable(sink ${SOURCES})
target_include_directories(sink PRIVATE ${CMAKE_BINARY_DIR}/generated)

target_include_directories(sink PRIVATE src vendor/tomlplusplus)
if(SINK_DBUS_INCLUDE_DIRS)
    target_include_directories(sink SYSTEM PRIVATE ${SINK_DBUS_INCLUDE_DIRS})
endif()

target_link_libraries(sink PRIVATE
    sink_shader_compiler
    SDL3::SDL3
    SDL3_ttf::SDL3_ttf
    SDL3_image::SDL3_image
    ZLIB::ZLIB
    $<TARGET_NAME_IF_EXISTS:sink_lcms2>
    PkgConfig::AVCODEC
    PkgConfig::AVFORMAT
    PkgConfig::AVUTIL
    PkgConfig::SWSCALE
)

# macOS Frameworks
if(APPLE)
    target_link_libraries(sink PRIVATE "-framework Cocoa" "-framework CoreText" "-framework ImageIO")
endif()

# Linux compatibility: link against libutil for forkpty
if(NOT APPLE AND NOT WIN32)
    find_library(UTIL_LIBRARY util)
    if(UTIL_LIBRARY)
        target_link_libraries(sink PRIVATE ${UTIL_LIBRARY})
    endif()
endif()

# Windows and Linux: the resources macOS keeps in sink.app/Contents/Resources
# go in a `resources` folder beside the binary (see get_bundle_resource_path in
# platform_win.cpp and platform_linux.cpp), so a build runs straight from the
# build directory.
if(NOT APPLE)
    set(SINK_RESOURCE_FILES
        backgrounds/sinkpool.mp4
        fonts/MonaspaceNeon-Regular.otf
        fonts/MonaSans-VariableFont.ttf
        logos/sinklogo.svg
        logos/rainlogo.svg)
    list(TRANSFORM SINK_RESOURCE_FILES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
    add_custom_command(TARGET sink POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:sink>/resources/demo
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SINK_RESOURCE_FILES} $<TARGET_FILE_DIR:sink>/resources
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/demo/splash.dat
                $<TARGET_FILE_DIR:sink>/resources/demo)
endif()

# Linux installs the usual way, for the AppImage and the rainsink package
# alike (releases/linux/): the libraries built in vendor/ in lib/sink, where
# only sink looks, and resources in share/sink (platform_linux.cpp). macOS and
# Windows are put together by releases/package.sh and releases/windows.
if(NOT APPLE AND NOT WIN32)
    set_target_properties(sink PROPERTIES INSTALL_RPATH "$ORIGIN/../lib/sink")
    install(TARGETS sink RUNTIME DESTINATION bin)

    # Each under the name programs ask for it by: the file itself, not the
    # symlinks around it.
    foreach(lib sdl3/lib/libSDL3 sdl3_image/lib/libSDL3_image textstack/lib/libSDL3_ttf
                textstack/lib/libfreetype textstack/lib/libharfbuzz textstack/lib/libpng16
                ffmpeg/lib/libavcodec ffmpeg/lib/libavformat ffmpeg/lib/libavutil ffmpeg/lib/libswscale)
        file(GLOB name "${CMAKE_CURRENT_SOURCE_DIR}/vendor/${lib}.so.*")
        list(FILTER name INCLUDE REGEX "\\.so\\.[0-9]+$")
        if(NOT name)
            set(name "${CMAKE_CURRENT_SOURCE_DIR}/vendor/${lib}.so")  # HarfBuzz's has no number
        endif()
        file(REAL_PATH "${name}" real)
        get_filename_component(name "${name}" NAME)
        install(PROGRAMS "${real}" DESTINATION lib/sink RENAME "${name}")
    endforeach()

    install(FILES ${SINK_RESOURCE_FILES} DESTINATION share/sink)
    install(FILES demo/splash.dat DESTINATION share/sink/demo)
    install(FILES linux/com.rainmultimedia.sink.desktop DESTINATION share/applications)
    install(FILES linux/com.rainmultimedia.sink.metainfo.xml DESTINATION share/metainfo)
    foreach(size 16 24 32 48 64 128 256)
        install(FILES linux/icons/${size}.png DESTINATION share/icons/hicolor/${size}x${size}/apps
                RENAME com.rainmultimedia.sink.png)
    endforeach()

    # sink's licence, and every bundled library's and font's, under the names
    # the macOS app uses (releases/package.sh). A missing one stops the
    # install: shipping a library without the licence text it requires isn't
    # allowed.
    foreach(pair
            "LICENSE|LICENSE.txt"
            "vendor/ffmpeg/COPYING.LGPLv2.1|FFmpeg-COPYING.LGPLv2.1"
            "vendor/ffmpeg/README.sink|FFmpeg-README.txt"
            "vendor/textstack/COPYING|HarfBuzz-COPYING"
            "vendor/textstack/LICENSE.txt|SDL3_ttf-LICENSE.txt"
            "vendor/sdl3_image/LICENSE.txt|SDL3_image-LICENSE.txt"
            "vendor/sdl3/LICENSE.txt|SDL3-LICENSE.txt"
            "vendor/textstack/FreeType-LICENSE.txt|FreeType-LICENSE.txt"
            "vendor/textstack/libpng-LICENSE|libpng-LICENSE"
            "vendor/shaderc/glslang-LICENSE.txt|glslang-LICENSE.txt"
            "vendor/shaderc/SPIRV-Cross-LICENSE|SPIRV-Cross-LICENSE"
            "vendor/lcms2/LICENSE|lcms2-LICENSE"
            "vendor/tomlplusplus/LICENSE|tomlplusplus-LICENSE"
            "fonts/MonaspaceNeon-OFL.txt|MonaspaceNeon-OFL.txt"
            "fonts/MonaSans-OFL.txt|MonaSans-OFL.txt"
            "themes/LICENSES.txt|Themes-LICENSES.txt")
        string(REPLACE "|" ";" pair "${pair}")
        list(GET pair 0 from)
        list(GET pair 1 to)
        install(FILES "${from}" DESTINATION share/sink/licenses RENAME "${to}")
    endforeach()
endif()
endif() # SINK_HAVE_FFMPEG

# Parser/grid unit tests: no window or PTY, so only the sources the grid
# pulls in (font_manager, which it draws with) are needed, and title_bar.
enable_testing()
add_executable(sink_tests
    tests/test_ansi_parser.cpp
    src/kitty_keyboard.cpp
    src/sync_output.cpp
    src/sinkview.cpp
    src/picture.cpp
    ${SINK_PTY_SOURCE}
    ${SINK_PRIVATE_FILES_SOURCE}
    src/shell_integration.cpp
    ${SHELL_INTEGRATION_INC}
    src/prompt_editing.cpp
    src/ansi_parser.cpp
    src/terminal_grid.cpp
    src/terminal_images.cpp
    src/font_manager.cpp
    src/title_bar.cpp
    src/themes.cpp
)
target_include_directories(sink_tests PRIVATE src ${CMAKE_BINARY_DIR}/generated)
# The drawing checks use the bundled fonts, so they don't depend on the system's.
target_compile_definitions(sink_tests PRIVATE SINK_TEST_FONTS="${CMAKE_SOURCE_DIR}/fonts")
if(APPLE)
    target_link_libraries(sink_tests PRIVATE "-framework CoreFoundation" "-framework CoreGraphics" "-framework ImageIO")
endif()
target_link_libraries(sink_tests PRIVATE
    SDL3::SDL3
    SDL3_ttf::SDL3_ttf
    SDL3_image::SDL3_image
    ZLIB::ZLIB
    $<TARGET_NAME_IF_EXISTS:sink_lcms2>
)
add_test(NAME ansi_parser COMMAND sink_tests)

# Mouse editing of the command line, end to end. Runs a real zsh in a PTY,
# renders it through the parser and grid, clicks through prompt_edit -- the
# code main.cpp calls -- and asks the shell where its cursor ended up. Never
# opens a window or touches the mouse, so it runs while the machine is in use.
# Labelled "integration" since it spawns shells and depends on their timing.
# On Windows the shells run through PTYBridge (ConPTY, as in the app): Git
# Bash with the bash scenarios, and PowerShell with the single-line ones.
if(WIN32)
    set(SINK_E2E_PTY ${SINK_PTY_SOURCE})
endif()
add_executable(prompt_editing_e2e
    tests/prompt_editing_e2e.cpp
    ${SINK_E2E_PTY}
    ${SINK_PRIVATE_FILES_SOURCE}
    src/shell_integration.cpp
    ${SHELL_INTEGRATION_INC}
    src/prompt_editing.cpp
    src/ansi_parser.cpp
    src/terminal_grid.cpp
    src/terminal_images.cpp
    src/font_manager.cpp
)
target_include_directories(prompt_editing_e2e PRIVATE src ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(prompt_editing_e2e PRIVATE
    SDL3::SDL3
    SDL3_ttf::SDL3_ttf
    SDL3_image::SDL3_image
    ZLIB::ZLIB
)
if(WIN32)
    sink_copy_runtime_dlls(prompt_editing_e2e)  # the bundled ConPTY
    add_test(NAME prompt_editing_gitbash COMMAND prompt_editing_e2e --shell bash)
    add_test(NAME prompt_editing_powershell COMMAND prompt_editing_e2e --shell powershell)
    set_tests_properties(prompt_editing_gitbash prompt_editing_powershell
                         PROPERTIES LABELS integration TIMEOUT 900)
else()
add_test(NAME prompt_editing_zsh COMMAND prompt_editing_e2e --shell zsh)
# bash 4+: Homebrew's on macOS (its own 3.2 cannot report its cursor to the
# test), the system's on Linux; the binary reports a skip and passes when it
# is absent. fish likewise, wherever it's installed; it marks its own prompt,
# so it has no integration run.
add_test(NAME prompt_editing_bash COMMAND prompt_editing_e2e --shell bash)
add_test(NAME prompt_editing_fish COMMAND prompt_editing_e2e --shell fish)
# The same, with each shell started the way sink starts it by default: with
# shell integration, against a scratch HOME of test dotfiles. Adds checks only
# integration makes possible -- startup files loading exactly as without sink,
# typing ahead of the prompt, autosuggestions, the reported directory.
add_test(NAME prompt_editing_zsh_integration COMMAND prompt_editing_e2e --shell zsh --integration)
add_test(NAME prompt_editing_bash_integration COMMAND prompt_editing_e2e --shell bash --integration)
set_tests_properties(prompt_editing_zsh prompt_editing_bash prompt_editing_fish
                     prompt_editing_zsh_integration prompt_editing_bash_integration
                     PROPERTIES LABELS integration TIMEOUT 900)
endif()

# Frees panes mid-flood to prove ~Pane stops the pty reader before anything it
# uses is destroyed (docs/threading-plan.md, phase 2). Meaningful under
# -DSINK_TSAN=ON or AddressSanitizer; without them it only finds crashes.
if(SINK_HAVE_FFMPEG)
add_executable(pane_lifetime_test
    tests/test_pane_lifetime.cpp
    src/sync_output.cpp
    src/pane_output.cpp
    src/ansi_parser.cpp
    src/terminal_grid.cpp
    src/terminal_images.cpp
    src/font_manager.cpp
    ${SHELL_SPAWN_SOURCES}
)
target_include_directories(pane_lifetime_test PRIVATE src vendor/tomlplusplus ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(pane_lifetime_test PRIVATE
    sink_shader_compiler
    SDL3::SDL3
    SDL3_ttf::SDL3_ttf
    SDL3_image::SDL3_image
    ZLIB::ZLIB
    PkgConfig::AVCODEC
    PkgConfig::AVFORMAT
    PkgConfig::AVUTIL
    PkgConfig::SWSCALE
)
# Several panes parsing at once on their reader threads while the test thread
# acts as the main thread (docs/threading-plan.md, phase 5). For
# -DSINK_TSAN=ON: finds state shared between panes without a lock.
# Replays bytes through /bin/sh and cat in raw mode: POSIX only. ConPTY on
# Windows 10 re-renders output, so an exact replay is not possible there.
if(NOT WIN32)
add_executable(concurrent_parse_test
    tests/test_concurrent_parse.cpp
    src/sync_output.cpp
    src/pane_output.cpp
    src/ansi_parser.cpp
    src/terminal_grid.cpp
    src/terminal_images.cpp
    src/font_manager.cpp
    ${SHELL_SPAWN_SOURCES}
)
target_include_directories(concurrent_parse_test PRIVATE src vendor/tomlplusplus ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(concurrent_parse_test PRIVATE
    sink_shader_compiler
    SDL3::SDL3
    SDL3_ttf::SDL3_ttf
    SDL3_image::SDL3_image
    ZLIB::ZLIB
    PkgConfig::AVCODEC
    PkgConfig::AVFORMAT
    PkgConfig::AVUTIL
    PkgConfig::SWSCALE
)
add_test(NAME concurrent_parse COMMAND concurrent_parse_test
         ${CMAKE_SOURCE_DIR}/bench/workloads ${CMAKE_SOURCE_DIR}/tests/fuzz/seeds 10)
set_tests_properties(concurrent_parse PROPERTIES LABELS integration TIMEOUT 900)
endif() # NOT WIN32

add_test(NAME pane_lifetime COMMAND pane_lifetime_test)
add_test(NAME pane_lifetime_threaded COMMAND pane_lifetime_test --threaded)
set_tests_properties(pane_lifetime pane_lifetime_threaded PROPERTIES LABELS integration TIMEOUT 900)
endif() # SINK_HAVE_FFMPEG

# tmux compatibility proof. Drives a real tmux in a PTY, replays what it writes
# through sink's parser, and compares against tmux's own view. Registered only
# when tmux is installed, and labelled "integration" because it spawns servers
# and depends on timing -- exclude with `ctest -LE integration` if that becomes
# a problem in CI.
find_program(TMUX_EXECUTABLE tmux)
if(TMUX_EXECUTABLE)
    add_test(NAME tmux_compat
             COMMAND ${CMAKE_COMMAND} -E env
                     python3 ${CMAKE_CURRENT_SOURCE_DIR}/tests/tmux_compat.py
                     $<TARGET_FILE:tmux_replay>
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(tmux_compat PROPERTIES LABELS integration TIMEOUT 180)
else()
    message(STATUS "tmux not found; skipping the tmux compatibility test")
endif()

# sink.toml version 1: reading, validation, generation and migration.
add_executable(config_tests
    tests/test_config.cpp
    src/config.cpp
    src/themes.cpp
    src/keybindings.cpp
)
target_include_directories(config_tests PRIVATE src vendor/tomlplusplus)
target_compile_definitions(config_tests PRIVATE SINK_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME config COMMAND config_tests)

# In-place edits to TOML text (what Settings uses to change sink.toml).
add_executable(toml_edit_tests
    tests/test_toml_edit.cpp
    src/toml_edit.cpp
)
target_include_directories(toml_edit_tests PRIVATE src vendor/tomlplusplus)
add_test(NAME toml_edit COMMAND toml_edit_tests)

# [keybindings]: reading keys, resolving the user's over the defaults.
add_executable(keybindings_tests
    tests/test_keybindings.cpp
    src/keybindings.cpp
)
target_include_directories(keybindings_tests PRIVATE src)
add_test(NAME keybindings COMMAND keybindings_tests)

# Shader backgrounds: Shadertoy-style .frag files compiled to Metal.
add_executable(user_shader_tests tests/test_user_shader.cpp)
target_link_libraries(user_shader_tests PRIVATE sink_shader_compiler)
add_test(NAME user_shader COMMAND user_shader_tests)

# The sink.toml file on disk: migration, saving, errors, outside changes.
add_executable(config_store_tests
    tests/test_config_store.cpp
    src/config_store.cpp
    src/config.cpp
    src/themes.cpp
    src/keybindings.cpp
    src/toml_edit.cpp
)
target_include_directories(config_store_tests PRIVATE src vendor/tomlplusplus)
add_test(NAME config_store COMMAND config_store_tests)

# Headless parser/grid throughput benchmark (see bench/README.md). Not part
# of `ctest` -- it prints a timing table for humans, not pass/fail checks.
add_executable(sink_bench
    bench/sink_bench.cpp
    src/sync_output.cpp
    src/ansi_parser.cpp
    src/terminal_grid.cpp
    src/terminal_images.cpp
    src/font_manager.cpp
)
target_include_directories(sink_bench PRIVATE src)
target_link_libraries(sink_bench PRIVATE
    SDL3::SDL3
    SDL3_ttf::SDL3_ttf
    SDL3_image::SDL3_image
    ZLIB::ZLIB
)

# Replays a captured terminal byte stream through the parser and prints the
# resulting screen. Used by tests/tmux_compat.py to compare sink's rendering of
# tmux's output against tmux's own view of what it drew.
add_executable(tmux_replay
    tests/tmux_replay.cpp
    src/ansi_parser.cpp
    src/terminal_grid.cpp
    src/terminal_images.cpp
    src/font_manager.cpp
)
target_include_directories(tmux_replay PRIVATE src)
target_link_libraries(tmux_replay PRIVATE
    SDL3::SDL3
    SDL3_ttf::SDL3_ttf
    SDL3_image::SDL3_image
    ZLIB::ZLIB
)

# End-to-end throughput through a real pty and the app's parse path.
if(SINK_HAVE_FFMPEG)
add_executable(pty_bench
    bench/pty_bench.cpp
    src/sync_output.cpp
    src/pane_output.cpp
    src/ansi_parser.cpp
    src/terminal_grid.cpp
    src/terminal_images.cpp
    src/font_manager.cpp
    ${SHELL_SPAWN_SOURCES}
)
target_include_directories(pty_bench PRIVATE src vendor/tomlplusplus ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(pty_bench PRIVATE
    sink_shader_compiler
    SDL3::SDL3
    SDL3_ttf::SDL3_ttf
    SDL3_image::SDL3_image
    ZLIB::ZLIB
    PkgConfig::AVCODEC
    PkgConfig::AVFORMAT
    PkgConfig::AVUTIL
    PkgConfig::SWSCALE
)

# Frames composed the way main.cpp composes them, so it needs every class a
# frame can involve: backgrounds, video, the CRT effect and hue shift.
add_executable(render_bench
    bench/render_bench.cpp
    src/ansi_parser.cpp
    src/terminal_grid.cpp
    src/terminal_images.cpp
    src/font_manager.cpp
    src/hue_shift.cpp
    src/crt_shader.cpp
    src/background_shader.cpp
    src/shader_background.cpp
    src/gpu_shader.cpp
    src/video_engine.cpp
    src/hlg_video.cpp
    src/video_d3d12.cpp
)
target_include_directories(render_bench PRIVATE src)
target_link_libraries(render_bench PRIVATE
    sink_shader_compiler
    SDL3::SDL3
    SDL3_ttf::SDL3_ttf
    SDL3_image::SDL3_image
    ZLIB::ZLIB
    PkgConfig::AVCODEC
    PkgConfig::AVFORMAT
    PkgConfig::AVUTIL
    PkgConfig::SWSCALE
)
if(APPLE)
    target_link_libraries(render_bench PRIVATE "-framework Cocoa" "-framework CoreText" "-framework ImageIO")
endif()
endif() # SINK_HAVE_FFMPEG

# Windows: put the vendored DLLs next to every executable, so each runs (and
# ctest passes) straight from the build directory.
foreach(target sink sink_tests prompt_editing_e2e pane_lifetime_test concurrent_parse_test
               config_tests toml_edit_tests keybindings_tests user_shader_tests config_store_tests
               sink_bench tmux_replay pty_bench render_bench)
    if(TARGET ${target})
        sink_copy_runtime_dlls(${target})
    endif()
endforeach()

# ConPTY end to end with each Windows shell (PowerShell, cmd, Git Bash, WSL;
# the missing ones are skipped). Windows only; "integration" as it starts
# real shells.
if(WIN32)
    add_executable(pty_windows_test
        tests/test_pty_windows.cpp
        ${SINK_PTY_SOURCE}
        ${SINK_PRIVATE_FILES_SOURCE}
        src/shell_integration.cpp
        ${SHELL_INTEGRATION_INC}
    )
    target_include_directories(pty_windows_test PRIVATE src ${CMAKE_BINARY_DIR}/generated)
    sink_copy_runtime_dlls(pty_windows_test)  # the bundled ConPTY
    add_test(NAME pty_windows COMMAND pty_windows_test)
    set_tests_properties(pty_windows PROPERTIES LABELS integration TIMEOUT 300)
endif()

# Printing on Windows (print_win.cpp), into a PDF through Microsoft Print to
# PDF, with no dialog. "integration": it goes through the print spooler.
if(WIN32)
    add_executable(print_windows_test tests/test_print_windows.cpp src/print_win.cpp)
    target_include_directories(print_windows_test PRIVATE src)
    add_test(NAME print_windows COMMAND print_windows_test)
    set_tests_properties(print_windows PROPERTIES LABELS integration TIMEOUT 120)
endif()

# Windows: sink.exe is a GUI program, so starting it from Explorer or the
# Start menu doesn't open a console beside it (its command-line options
# attach to the console they're run from: see main.cpp). sinkview.exe is the
# console program shells in sink run to show pictures, and the sinkdemo and
# sinksing stubs (src/sinkview_main.cpp).
if(WIN32 AND TARGET sink)
    set_target_properties(sink PROPERTIES WIN32_EXECUTABLE ON)
    add_executable(sinkview src/sinkview_main.cpp src/sinkview.cpp src/picture.cpp)
    target_include_directories(sinkview PRIVATE src)
    # zlib linked in: the stub copies run away from sink.exe's DLLs.
    target_include_directories(sinkview SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/vendor/zlib/include")
    target_link_libraries(sinkview PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/vendor/zlib/lib/zlibstatic.lib")
    add_dependencies(sink sinkview)  # copied beside sink.exe, which installs it
endif()

# The embedded shell scripts are made once, by their own target, before any
# target that compiles them. Otherwise the Visual Studio generator gives each
# such project its own copy of the step, and a parallel build from scratch
# ran them all at once, writing over each other's files.
add_custom_target(shell_integration_scripts DEPENDS ${SHELL_INTEGRATION_INC})
get_property(sink_all_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(t ${sink_all_targets})
    get_target_property(type ${t} TYPE)
    if(type STREQUAL "UTILITY")
        continue()
    endif()
    get_target_property(srcs ${t} SOURCES)
    if(srcs AND "${SHELL_INTEGRATION_INC}" IN_LIST srcs)
        add_dependencies(${t} shell_integration_scripts)
    endif()
endforeach()
