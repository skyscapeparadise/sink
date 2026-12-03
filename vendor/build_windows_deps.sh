#!/bin/bash
# build_windows_deps.sh - Build sink's vendored libraries on Windows (x64, MSVC).
#
# The Windows counterpart of build_sdl3.sh, build_sdl3_image.sh,
# build_text_stack.sh and build_shader_compiler.sh. Runs in Git Bash, which
# ships with Git for Windows. It builds with the Visual Studio 2022 toolchain
# through CMake's Visual Studio generator, so it doesn't need a developer
# prompt.
#
# The versions and SHA-256 pins are read out of those macOS scripts rather than
# repeated here, so the two platforms can't drift apart: bump a version there
# and both rebuild. Only zlib is pinned here. macOS uses the SDK's zlib and
# Windows has none.
#
# Output goes to the same prefixes CMakeLists.txt already looks in:
# vendor/{zlib,sdl3,sdl3_image,textstack,shaderc}. DLLs are in each prefix's bin/.
#
# FFmpeg isn't built here yet. Its configure/make build needs an MSYS2
# environment; see docs/windows-port.md.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
CACHE_DIR="${SCRIPT_DIR}/.cache"
BUILD_DIR="${SCRIPT_DIR}/.build-win"
mkdir -p "${CACHE_DIR}" "${BUILD_DIR}"

# ---- pins -------------------------------------------------------------------
# Pull NAME="value" assignments out of a macOS script, failing if any is absent.
pin_from() {
    local script="${SCRIPT_DIR}/$1"; shift
    local name line
    for name in "$@"; do
        line="$(grep -E "^${name}=\"[^\"]+\"$" "${script}" || true)"
        if [ -z "${line}" ]; then
            echo "ERROR: couldn't read ${name} from $(basename "${script}")"
            exit 1
        fi
        eval "${line}"
    done
}
pin_from build_sdl3.sh             SDL_VERSION SDL_SHA256
pin_from build_sdl3_image.sh       SDLIMAGE_VERSION SDLIMAGE_SHA256
pin_from build_text_stack.sh       PNG_VERSION PNG_SHA256 FT_VERSION FT_SHA256 \
                                   HB_VERSION HB_SHA256 TTF_VERSION TTF_SHA256
pin_from build_shader_compiler.sh  GLSLANG_VERSION GLSLANG_SHA256 CROSS_VERSION CROSS_SHA256

ZLIB_VERSION="1.3.1"
ZLIB_SHA256="9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"

# ---- toolchain --------------------------------------------------------------
VSWHERE="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"
if ! command -v cmake > /dev/null; then
    if [ ! -x "${VSWHERE}" ]; then
        echo "ERROR: cmake isn't on PATH and Visual Studio isn't installed."
        exit 1
    fi
    VS_PATH="$("${VSWHERE}" -latest -products '*' \
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | tr -d '\r')"
    VS_CMAKE="$(cygpath -u "${VS_PATH}")/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"
    [ -x "${VS_CMAKE}/cmake.exe" ] || { echo "ERROR: no cmake in ${VS_PATH}"; exit 1; }
    export PATH="${VS_CMAKE}:${PATH}"
fi
GEN=(-G "Visual Studio 17 2022" -A x64)
NCPU="$(nproc)"
winpath() { cygpath -m "$1"; }

# Everything that decides what gets built, so a change to any of it rebuilds.
STAMP_VALUE="$(cat "$0" "${SCRIPT_DIR}"/build_{sdl3,sdl3_image,text_stack,shader_compiler}.sh \
    "${SCRIPT_DIR}"/patches/sdl3-*.patch | sha256sum | cut -c1-12)"

# Skip a step whose prefix carries the current stamp.
built() { [ -f "$1/.sink-win-stamp" ] && [ "$(cat "$1/.sink-win-stamp")" = "${STAMP_VALUE}" ]; }
stamp() { echo "${STAMP_VALUE}" > "$1/.sink-win-stamp"; }

fetch() {  # url file sha256
    local out="${CACHE_DIR}/$2"
    if [ ! -f "${out}" ]; then
        echo "downloading $2..."
        curl -fL --retry 3 -o "${out}.tmp" "$1"
        mv "${out}.tmp" "${out}"
    fi
    local got
    got="$(sha256sum "${out}" | awk '{print $1}')"
    if [ "${got}" != "$3" ]; then
        echo "ERROR: checksum mismatch for $2"
        echo "  expected $3"
        echo "  actual   ${got}"
        exit 1
    fi
}

extract() {  # file -> echoes the directory it made
    local dir="${BUILD_DIR}/$2"
    rm -rf "${dir}"
    tar -xf "${CACHE_DIR}/$1" -C "${BUILD_DIR}"
    echo "${dir}"
}

cmake_build() {  # src prefix [cmake args...]
    local src="$1" prefix="$2"; shift 2
    cmake -S "$(winpath "${src}")" -B "$(winpath "${src}/build")" "${GEN[@]}" \
        -DCMAKE_INSTALL_PREFIX="$(winpath "${prefix}")" \
        "$@" > "${src}/configure.log" || { cat "${src}/configure.log"; exit 1; }
    cmake --build "$(winpath "${src}/build")" --config Release --parallel "${NCPU}" -- -v:minimal -nologo
    cmake --install "$(winpath "${src}/build")" --config Release > /dev/null
}

ZLIB_PREFIX="${SCRIPT_DIR}/zlib"
SDL3_PREFIX="${SCRIPT_DIR}/sdl3"
IMG_PREFIX="${SCRIPT_DIR}/sdl3_image"
TEXT_PREFIX="${SCRIPT_DIR}/textstack"
SHADERC_PREFIX="${SCRIPT_DIR}/shaderc"

# ---- zlib -------------------------------------------------------------------
if built "${ZLIB_PREFIX}"; then echo "zlib ${ZLIB_VERSION} already built"; else
    fetch "https://github.com/madler/zlib/releases/download/v${ZLIB_VERSION}/zlib-${ZLIB_VERSION}.tar.gz" \
          "zlib-${ZLIB_VERSION}.tar.gz" "${ZLIB_SHA256}"
    src="$(extract "zlib-${ZLIB_VERSION}.tar.gz" "zlib-${ZLIB_VERSION}")"
    rm -rf "${ZLIB_PREFIX}"
    echo "building zlib..."
    cmake_build "${src}" "${ZLIB_PREFIX}" -DZLIB_BUILD_EXAMPLES=OFF
    cp "${src}/LICENSE" "${ZLIB_PREFIX}/zlib-LICENSE"
    stamp "${ZLIB_PREFIX}"
fi

# ---- SDL3, with sink's patches ----------------------------------------------
if built "${SDL3_PREFIX}"; then echo "SDL3 ${SDL_VERSION} already built"; else
    fetch "https://github.com/libsdl-org/SDL/releases/download/release-${SDL_VERSION}/SDL3-${SDL_VERSION}.tar.gz" \
          "SDL3-${SDL_VERSION}.tar.gz" "${SDL_SHA256}"
    src="$(extract "SDL3-${SDL_VERSION}.tar.gz" "SDL3-${SDL_VERSION}")"
    for p in "${SCRIPT_DIR}"/patches/sdl3-*.patch; do
        echo "applying $(basename "$p")..."
        patch -p1 --forward --silent -d "${src}" < "$p" || { echo "ERROR: $(basename "$p") doesn't apply"; exit 1; }
    done
    rm -rf "${SDL3_PREFIX}"
    echo "building SDL3..."
    cmake_build "${src}" "${SDL3_PREFIX}" \
        -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF
    cp "${src}/LICENSE.txt" "${SDL3_PREFIX}/SDL3-LICENSE.txt"
    stamp "${SDL3_PREFIX}"
fi

# ---- SDL3_image (same format set as macOS: SVG plus stb's PNG/JPEG) ----------
if built "${IMG_PREFIX}"; then echo "SDL3_image ${SDLIMAGE_VERSION} already built"; else
    fetch "https://github.com/libsdl-org/SDL_image/releases/download/release-${SDLIMAGE_VERSION}/SDL3_image-${SDLIMAGE_VERSION}.tar.gz" \
          "SDL3_image-${SDLIMAGE_VERSION}.tar.gz" "${SDLIMAGE_SHA256}"
    src="$(extract "SDL3_image-${SDLIMAGE_VERSION}.tar.gz" "SDL3_image-${SDLIMAGE_VERSION}")"
    rm -rf "${IMG_PREFIX}"
    echo "building SDL3_image..."
    cmake_build "${src}" "${IMG_PREFIX}" \
        -DCMAKE_PREFIX_PATH="$(winpath "${SDL3_PREFIX}")" \
        -DBUILD_SHARED_LIBS=ON -DSDLIMAGE_SAMPLES=OFF -DSDLIMAGE_TESTS=OFF \
        -DSDLIMAGE_VENDORED=OFF -DSDLIMAGE_BACKEND_STB=ON -DSDLIMAGE_BACKEND_WIC=OFF \
        -DSDLIMAGE_AVIF=OFF -DSDLIMAGE_JXL=OFF -DSDLIMAGE_TIF=OFF -DSDLIMAGE_WEBP=OFF \
        -DSDLIMAGE_SVG=ON -DSDLIMAGE_PNG=ON -DSDLIMAGE_JPG=ON
    cp "${src}/LICENSE.txt" "${IMG_PREFIX}/SDL3_image-LICENSE.txt"
    stamp "${IMG_PREFIX}"
fi

# ---- text stack: libpng, FreeType, HarfBuzz, SDL3_ttf -----------------------
if built "${TEXT_PREFIX}"; then echo "text stack already built"; else
    fetch "https://download.sourceforge.net/libpng/libpng-${PNG_VERSION}.tar.xz" \
          "libpng-${PNG_VERSION}.tar.xz" "${PNG_SHA256}"
    fetch "https://download.savannah.gnu.org/releases/freetype/freetype-${FT_VERSION}.tar.xz" \
          "freetype-${FT_VERSION}.tar.xz" "${FT_SHA256}"
    fetch "https://github.com/harfbuzz/harfbuzz/releases/download/${HB_VERSION}/harfbuzz-${HB_VERSION}.tar.xz" \
          "harfbuzz-${HB_VERSION}.tar.xz" "${HB_SHA256}"
    fetch "https://github.com/libsdl-org/SDL_ttf/releases/download/release-${TTF_VERSION}/SDL3_ttf-${TTF_VERSION}.tar.gz" \
          "SDL3_ttf-${TTF_VERSION}.tar.gz" "${TTF_SHA256}"
    rm -rf "${TEXT_PREFIX}"
    deps="$(winpath "${TEXT_PREFIX}");$(winpath "${ZLIB_PREFIX}");$(winpath "${SDL3_PREFIX}")"

    src="$(extract "libpng-${PNG_VERSION}.tar.xz" "libpng-${PNG_VERSION}")"
    echo "building libpng..."
    cmake_build "${src}" "${TEXT_PREFIX}" -DCMAKE_PREFIX_PATH="${deps}" \
        -DPNG_SHARED=ON -DPNG_STATIC=OFF -DPNG_TESTS=OFF -DPNG_TOOLS=OFF
    cp "${src}/LICENSE" "${TEXT_PREFIX}/libpng-LICENSE"

    src="$(extract "freetype-${FT_VERSION}.tar.xz" "freetype-${FT_VERSION}")"
    echo "building FreeType..."
    cmake_build "${src}" "${TEXT_PREFIX}" -DCMAKE_PREFIX_PATH="${deps}" \
        -DBUILD_SHARED_LIBS=ON -DFT_REQUIRE_PNG=ON -DFT_REQUIRE_ZLIB=ON \
        -DFT_DISABLE_BROTLI=ON -DFT_DISABLE_BZIP2=ON -DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_HVF=ON
    cp "${src}/LICENSE.TXT" "${TEXT_PREFIX}/FreeType-LICENSE.txt"

    src="$(extract "harfbuzz-${HB_VERSION}.tar.xz" "harfbuzz-${HB_VERSION}")"
    echo "building HarfBuzz..."
    cmake_build "${src}" "${TEXT_PREFIX}" -DCMAKE_PREFIX_PATH="${deps}" \
        -DBUILD_SHARED_LIBS=ON -DHB_HAVE_FREETYPE=ON -DHB_HAVE_GLIB=OFF -DHB_HAVE_GRAPHITE2=OFF \
        -DHB_HAVE_ICU=OFF -DHB_HAVE_CAIRO=OFF -DHB_HAVE_GOBJECT=OFF -DHB_HAVE_INTROSPECTION=OFF \
        -DHB_HAVE_UNISCRIBE=OFF -DHB_HAVE_DIRECTWRITE=OFF -DHB_HAVE_GDI=OFF \
        -DHB_BUILD_UTILS=OFF -DHB_BUILD_SUBSET=OFF -DHB_BUILD_RASTER=OFF -DHB_BUILD_VECTOR=OFF -DHB_BUILD_GPU=OFF
    cp "${src}/COPYING" "${TEXT_PREFIX}/HarfBuzz-COPYING"

    src="$(extract "SDL3_ttf-${TTF_VERSION}.tar.gz" "SDL3_ttf-${TTF_VERSION}")"
    echo "building SDL3_ttf..."
    cmake_build "${src}" "${TEXT_PREFIX}" -DCMAKE_PREFIX_PATH="${deps}" \
        -DBUILD_SHARED_LIBS=ON -DSDLTTF_VENDORED=OFF -DSDLTTF_HARFBUZZ=ON -DSDLTTF_PLUTOSVG=OFF \
        -DSDLTTF_SAMPLES=OFF -DSDLTTF_INSTALL=ON
    cp "${src}/LICENSE.txt" "${TEXT_PREFIX}/SDL3_ttf-LICENSE.txt"
    stamp "${TEXT_PREFIX}"
fi

# ---- shader compiler: glslang + SPIRV-Cross (static) ------------------------
# Unlike macOS, the HLSL backend is on: Direct3D 12 wants HLSL-derived DXIL.
if built "${SHADERC_PREFIX}"; then echo "shader compiler already built"; else
    fetch "https://github.com/KhronosGroup/glslang/archive/refs/tags/${GLSLANG_VERSION}.tar.gz" \
          "glslang-${GLSLANG_VERSION}.tar.gz" "${GLSLANG_SHA256}"
    fetch "https://github.com/KhronosGroup/SPIRV-Cross/archive/refs/tags/${CROSS_VERSION}.tar.gz" \
          "SPIRV-Cross-${CROSS_VERSION}.tar.gz" "${CROSS_SHA256}"
    rm -rf "${SHADERC_PREFIX}"

    src="$(extract "glslang-${GLSLANG_VERSION}.tar.gz" "glslang-${GLSLANG_VERSION}")"
    echo "building glslang..."
    cmake_build "${src}" "${SHADERC_PREFIX}" -DBUILD_SHARED_LIBS=OFF -DENABLE_OPT=OFF \
        -DENABLE_GLSLANG_BINARIES=OFF -DGLSLANG_TESTS=OFF -DENABLE_CTEST=OFF -DENABLE_HLSL=OFF \
        -DBUILD_EXTERNAL=OFF
    cp "${src}/LICENSE.txt" "${SHADERC_PREFIX}/glslang-LICENSE.txt"

    src="$(extract "SPIRV-Cross-${CROSS_VERSION}.tar.gz" "SPIRV-Cross-${CROSS_VERSION}")"
    echo "building SPIRV-Cross..."
    cmake_build "${src}" "${SHADERC_PREFIX}" -DSPIRV_CROSS_SHARED=OFF -DSPIRV_CROSS_STATIC=ON \
        -DSPIRV_CROSS_CLI=OFF -DSPIRV_CROSS_ENABLE_TESTS=OFF -DSPIRV_CROSS_ENABLE_HLSL=ON \
        -DSPIRV_CROSS_ENABLE_CPP=OFF -DSPIRV_CROSS_ENABLE_REFLECT=OFF -DSPIRV_CROSS_ENABLE_C_API=OFF \
        -DSPIRV_CROSS_ENABLE_UTIL=OFF
    cp "${src}/LICENSE" "${SHADERC_PREFIX}/SPIRV-Cross-LICENSE"
    stamp "${SHADERC_PREFIX}"
fi

echo
echo "Windows dependencies built under ${SCRIPT_DIR}"
