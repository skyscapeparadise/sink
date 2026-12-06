#!/bin/bash
# build_ffmpeg_windows.sh - The Windows counterpart of build_ffmpeg.sh: a
# minimal, LGPL-2.1, decode-only FFmpeg, built with MSVC.
#
# Run from Git Bash. FFmpeg's configure and make need a fuller Unix
# environment than Git Bash has, so the build itself runs in MSYS2 (make and
# nasm from pacman) with Visual Studio's compiler environment loaded:
#
#   winget install MSYS2.MSYS2
#   C:\msys64\usr\bin\bash -lc "pacman -S --needed make nasm diffutils pkgconf"
#
# Version, checksum and the codec allowlist follow build_ffmpeg.sh; the
# version and checksum are read from it, so the platforms can't drift. What
# differs, and why:
#   * D3D11VA instead of VideoToolbox, for hardware decoding. The hwaccels
#     are named for the codecs Windows decodes in hardware (H.264, HEVC, VP9,
#     AV1); ProRes has no Windows hardware path and decodes on the CPU.
#   * Windows threads (FFmpeg's default there) instead of pthreads.
#   * zlib from vendor/zlib (built by build_windows_deps.sh), linked in
#     statically: the PNG decoder needs it, and Windows has no system zlib.
#
# Output: vendor/ffmpeg/{include,lib,bin}. CMakeLists.txt picks up the import
# libraries in lib/ and the DLLs in bin/.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PREFIX="${SCRIPT_DIR}/ffmpeg"
CACHE_DIR="${SCRIPT_DIR}/.cache"
BUILD_DIR="${SCRIPT_DIR}/.build-win"
ZLIB_PREFIX="${SCRIPT_DIR}/zlib"
MSYS2_BASH="${MSYS2_ROOT:-/c/msys64}/usr/bin/bash.exe"

eval "$(grep -E '^FFMPEG_(VERSION|SHA256)="[^"]+"$' "${SCRIPT_DIR}/build_ffmpeg.sh")"
if [ -z "${FFMPEG_VERSION:-}" ] || [ -z "${FFMPEG_SHA256:-}" ]; then
    echo "ERROR: couldn't read FFMPEG_VERSION/FFMPEG_SHA256 from build_ffmpeg.sh"
    exit 1
fi

TARBALL="${CACHE_DIR}/ffmpeg-${FFMPEG_VERSION}.tar.xz"
SRC_DIR="${BUILD_DIR}/ffmpeg-${FFMPEG_VERSION}"

if [ "${1:-}" = "--clean" ]; then
    rm -rf "${PREFIX}" "${SRC_DIR}"
    exit 0
fi

STAMP="${PREFIX}/.sink-ffmpeg-stamp"
STAMP_VALUE="${FFMPEG_VERSION}-$(cat "$0" "${SCRIPT_DIR}/build_ffmpeg.sh" | sha256sum | cut -c1-12)"
if [ -f "${STAMP}" ] && [ "$(cat "${STAMP}")" = "${STAMP_VALUE}" ]; then
    echo "vendored ffmpeg ${FFMPEG_VERSION} already built at ${PREFIX}"
    exit 0
fi

# ---- prerequisites ----------------------------------------------------------
if [ ! -x "${MSYS2_BASH}" ]; then
    echo "ERROR: MSYS2 not found at ${MSYS2_BASH} (see the top of this script)."
    exit 1
fi
for tool in make nasm; do
    if ! "${MSYS2_BASH}" -lc "command -v ${tool}" > /dev/null; then
        echo "ERROR: MSYS2 has no ${tool}. Run: C:\\msys64\\usr\\bin\\bash -lc \"pacman -S --needed make nasm diffutils pkgconf\""
        exit 1
    fi
done
if [ ! -f "${ZLIB_PREFIX}/lib/zlibstatic.lib" ]; then
    echo "ERROR: vendor/zlib isn't built. Run vendor/build_windows_deps.sh first."
    exit 1
fi
VSWHERE="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"
VS_PATH="$("${VSWHERE}" -latest -products '*' \
    -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | tr -d '\r')"
VCVARS="${VS_PATH}\\VC\\Auxiliary\\Build\\vcvars64.bat"
if [ -z "${VS_PATH}" ] || [ ! -f "$(cygpath -u "${VCVARS}")" ]; then
    echo "ERROR: Visual Studio's C++ tools aren't installed."
    exit 1
fi

# ---- source -----------------------------------------------------------------
mkdir -p "${CACHE_DIR}" "${BUILD_DIR}"
if [ ! -f "${TARBALL}" ]; then
    echo "downloading ffmpeg ${FFMPEG_VERSION}..."
    curl -fL --retry 3 -o "${TARBALL}.tmp" "https://ffmpeg.org/releases/ffmpeg-${FFMPEG_VERSION}.tar.xz"
    mv "${TARBALL}.tmp" "${TARBALL}"
fi
ACTUAL="$(sha256sum "${TARBALL}" | awk '{print $1}')"
if [ "${ACTUAL}" != "${FFMPEG_SHA256}" ]; then
    echo "ERROR: checksum mismatch for ${TARBALL}"
    echo "  expected ${FFMPEG_SHA256}"
    echo "  actual   ${ACTUAL}"
    exit 1
fi
echo "extracting..."
rm -rf "${SRC_DIR}"
tar -xf "${TARBALL}" -C "${BUILD_DIR}"

# FFmpeg's MSVC build links zlib as zlib.lib. Give it the static zlib under
# that name, in a folder of its own, with its own copy of the headers:
# FFmpeg's config.h defines HAVE_UNISTD_H as 0, and zconf.h only asks
# whether it's defined, then includes the <unistd.h> MSVC doesn't have.
# Windows never has one, so the copy just doesn't ask.
ZDIR="${BUILD_DIR}/ffmpeg-zlib"
rm -rf "${ZDIR}" && mkdir -p "${ZDIR}"
cp "${ZLIB_PREFIX}/lib/zlibstatic.lib" "${ZDIR}/zlib.lib"
cp "${ZLIB_PREFIX}/include/zlib.h" "${ZDIR}/"
sed 's|^#ifdef HAVE_UNISTD_H .*|#if 0 /* sink: no unistd.h on Windows; see build_ffmpeg_windows.sh */|' \
    "${ZLIB_PREFIX}/include/zconf.h" > "${ZDIR}/zconf.h"
grep -q "sink: no unistd.h" "${ZDIR}/zconf.h" || { echo "ERROR: zconf.h changed; update the patch above"; exit 1; }

# ---- the build, inside MSYS2 with the MSVC environment ----------------------
# Same configure line as build_ffmpeg.sh apart from what the header explains.
INNER="${BUILD_DIR}/ffmpeg-build.sh"
cat > "${INNER}" <<EOF
set -euo pipefail
# MSYS2's /usr/bin/link (coreutils) would shadow MSVC's link.exe.
export PATH="\$(dirname "\$(command -v cl)"):\${PATH}"
cd "$(cygpath -u "${SRC_DIR}")"
echo "configuring (LGPL, decode-only, MSVC)..."
./configure \\
    --toolchain=msvc \\
    --arch=x86_64 \\
    --target-os=win64 \\
    --prefix="$(cygpath -u "${PREFIX}")" \\
    --extra-cflags="-I$(cygpath -m "${ZDIR}")" \\
    --extra-ldflags="-LIBPATH:$(cygpath -m "${ZDIR}")" \\
    --disable-gpl \\
    --disable-version3 \\
    --disable-nonfree \\
    --enable-shared \\
    --disable-static \\
    --disable-programs \\
    --disable-doc \\
    --disable-avdevice \\
    --disable-avfilter \\
    --disable-devices \\
    --disable-network \\
    --disable-debug \\
    --enable-zlib \\
    --enable-d3d11va \\
    --enable-d3d12va \\
    --enable-dxva2 \\
    --disable-everything \\
    --enable-decoder=h264,hevc,prores,mpeg4,mpeg2video,mpeg1video,mjpeg,vp8,vp9,av1,theora,rawvideo,qtrle,png \\
    --enable-parser=h264,hevc,mpeg4video,mpegvideo,mjpeg,vp8,vp9,av1,png \\
    --enable-demuxer=mov,matroska,avi,mpegts,mpegps,flv,image2 \\
    --enable-protocol=file \\
    --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,extract_extradata,vp9_superframe,av1_frame_split,prores_metadata \\
    --enable-hwaccel=h264_d3d11va,h264_d3d11va2,hevc_d3d11va,hevc_d3d11va2,vp9_d3d11va,vp9_d3d11va2,av1_d3d11va,av1_d3d11va2,h264_d3d12va,hevc_d3d12va,vp9_d3d12va,av1_d3d12va

for hw in H264 HEVC VP9 AV1; do
    if ! grep -q "^#define CONFIG_\${hw}_D3D11VA2_HWACCEL 1" config_components.h; then
        echo "ERROR: the \${hw} D3D11VA hwaccel is off; videos would decode on the CPU"
        exit 1
    fi
    # D3D12VA: decoding on the renderer's device, so frames stay on the GPU
    # (src/video_d3d12.hpp).
    if ! grep -q "^#define CONFIG_\${hw}_D3D12VA_HWACCEL 1" config_components.h; then
        echo "ERROR: the \${hw} D3D12VA hwaccel is off; video frames would go through the CPU"
        exit 1
    fi
done
if ! grep -q "^#define CONFIG_PNG_DECODER 1" config_components.h; then
    echo "ERROR: the PNG decoder is off (zlib not found?)"
    exit 1
fi

echo "compiling (this takes a few minutes)..."
make -j$(nproc)
echo "installing..."
rm -rf "$(cygpath -u "${PREFIX}")"
make install
EOF

BAT="${BUILD_DIR}/ffmpeg-build.bat"
cat > "${BAT}" <<EOF
@echo off
rem vcvars looks for vswhere.exe on PATH and complains (harmlessly) if it isn't.
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "${VCVARS}" > nul || exit /b 1
set MSYS2_PATH_TYPE=inherit
set CHERE_INVOKING=1
"$(cygpath -w "${MSYS2_BASH}")" -l "$(cygpath -m "${INNER}")" || exit /b 1
EOF
cmd //c "$(cygpath -w "${BAT}")"

# MSVC builds put the import libraries in bin/ beside the DLLs; CMakeLists.txt
# expects them in lib/ as on every other platform.
mkdir -p "${PREFIX}/lib"
for lib in "${PREFIX}"/bin/*.lib; do
    [ -f "${lib}" ] && mv "${lib}" "${PREFIX}/lib/"
done

cp "${SRC_DIR}/COPYING.LGPLv2.1" "${PREFIX}/COPYING.LGPLv2.1"
cp "${ZLIB_PREFIX}/zlib-LICENSE" "${PREFIX}/zlib-LICENSE"
cat > "${PREFIX}/README.sink" <<EOF
FFmpeg ${FFMPEG_VERSION}, built for sink under LGPL-2.1, with zlib linked in.

Unmodified upstream source: https://ffmpeg.org/releases/ffmpeg-${FFMPEG_VERSION}.tar.xz
sha256: ${FFMPEG_SHA256}

Built by vendor/build_ffmpeg_windows.sh; see that script for the exact
configure line. These libraries are dynamically linked, so they can be
replaced with a modified build by substituting the DLLs next to sink.exe.
EOF

# ---- the same LGPL check as on macOS ----------------------------------------
echo
echo "verifying the build is actually LGPL..."
cat > "${BUILD_DIR}/licchk.c" <<'EOF'
#include <stdio.h>
#include <string.h>
const char *avcodec_license(void);
const char *avformat_license(void);
const char *avutil_license(void);
const char *swscale_license(void);
int main(void) {
    const char *l[4] = { avcodec_license(), avformat_license(),
                         avutil_license(), swscale_license() };
    const char *n[4] = { "libavcodec", "libavformat", "libavutil", "libswscale" };
    int bad = 0;
    for (int i = 0; i < 4; i++) {
        printf("  %-12s %s\n", n[i], l[i]);
        if (strncmp(l[i], "LGPL version 2.1", 16) != 0) bad = 1;
    }
    return bad;
}
EOF
CHK_BAT="${BUILD_DIR}/licchk.bat"
cat > "${CHK_BAT}" <<EOF
@echo off
rem vcvars looks for vswhere.exe on PATH and complains (harmlessly) if it isn't.
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "${VCVARS}" > nul || exit /b 1
cd /d "$(cygpath -w "${BUILD_DIR}")"
cl /nologo licchk.c /Fe:licchk.exe "$(cygpath -w "${PREFIX}/lib/avcodec.lib")" "$(cygpath -w "${PREFIX}/lib/avformat.lib")" "$(cygpath -w "${PREFIX}/lib/avutil.lib")" "$(cygpath -w "${PREFIX}/lib/swscale.lib")" || exit /b 1
set PATH=$(cygpath -w "${PREFIX}/bin");%PATH%
rem .\ because cmd may be set not to look in the current folder
rem (NoDefaultCurrentDirectoryInExePath)
.\licchk.exe
EOF
if ! cmd //c "$(cygpath -w "${CHK_BAT}")"; then
    echo "ERROR: vendored ffmpeg is not LGPL-2.1. Refusing to continue."
    exit 1
fi

echo "${STAMP_VALUE}" > "${STAMP}"
echo
echo "vendored ffmpeg ${FFMPEG_VERSION} built at ${PREFIX}"
du -sh "${PREFIX}/bin"
