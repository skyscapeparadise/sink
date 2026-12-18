#!/bin/bash
# build.sh - Configure and compile the sink project

# Exit on any error
set -e

echo "🔨 Setting up and compiling sink..."

# 0. On macOS, choose the SDK and deployment target (see sdk_env.sh for why
# this is not just whatever xcrun reports). Exports SDKROOT and
# MACOSX_DEPLOYMENT_TARGET, which the vendored builds below inherit. Linux has
# neither (see docs/linux-port.md); Windows builds through
# vendor/build_windows_deps.sh (docs/windows-port.md).
CMAKE_HOST_ARGS=()
if [ "$(uname -s)" = Darwin ]; then
    source ./sdk_env.sh
    CMAKE_HOST_ARGS=(-DCMAKE_OSX_SYSROOT="${SDKROOT}")
fi

# 1. Build the vendored LGPL decode-only FFmpeg if it isn't there yet.
# Without this, CMake falls back to Homebrew's ffmpeg, which is GPLv3 and must
# not be shipped. No-op once built (see the stamp check in the script).
echo "  checking vendored ffmpeg..."
./vendor/build_ffmpeg.sh

# SDL3 first: SDL3_image and SDL3_ttf build against it.
echo "  checking vendored SDL3..."
./vendor/build_sdl3.sh

echo "  checking vendored SDL3_image..."
./vendor/build_sdl3_image.sh

echo "  checking vendored text stack (libpng, freetype, harfbuzz, SDL3_ttf)..."
./vendor/build_text_stack.sh

echo "  checking vendored shader compiler (glslang, SPIRV-Cross)..."
./vendor/build_shader_compiler.sh

if [ "$(uname -s)" = Linux ]; then
    echo "  checking vendored lcms2..."
    ./vendor/build_lcms2.sh
fi

# 2. Configure. This runs every time rather than only when build/ is missing.
# CMake is a no-op when nothing has changed, and skipping it meant an existing
# build/ kept whatever sysroot it was first configured with -- so the one case
# that most needs reconfiguring, a toolchain that moved under an existing build
# directory, was the one case that silently did not get it.
echo "  configuring CMake..."
cmake -B build ${CMAKE_HOST_ARGS[@]+"${CMAKE_HOST_ARGS[@]}"}

# 3. Compile the project
echo "  compiling binary..."
cmake --build build

echo "✅ Build complete!"
echo "👉 Run ./releases/package.sh to bundle sink.app, or run ./build/sink directly."
