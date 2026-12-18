#!/bin/bash
# build_lcms2.sh - Build Little CMS (lcms2) for sink on Linux.
#
# Pictures with an embedded colour profile (a Display P3 photo from a phone,
# an Adobe RGB scan) are converted to sRGB before they're drawn, as ImageIO
# does on macOS and WIC on Windows (src/picture.cpp). Linux has no system
# colour management to ask, so sink brings lcms2: MIT licensed, a few hundred
# KB, no dependencies. Built static, into sink itself.
#
# Output: vendor/lcms2/{include,lib}. Picked up by CMakeLists.txt.

set -euo pipefail

LCMS2_VERSION="2.20"
# The release tarball was checked file for file against the lcms2.20 tag in
# github.com/mm2/Little-CMS, which publishes no signatures.
LCMS2_SHA256="18ff5504fa9cc8a2b1f3591180d90ead16c8a2ea78e530523b46eab70e1ca6b9"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "${SCRIPT_DIR}/host.sh"
PREFIX="${SCRIPT_DIR}/lcms2"
CACHE_DIR="${SCRIPT_DIR}/.cache"
BUILD_DIR="${SCRIPT_DIR}/.build"
TARBALL="${CACHE_DIR}/lcms2-${LCMS2_VERSION}.tar.gz"
SRC_DIR="${BUILD_DIR}/lcms2-${LCMS2_VERSION}"

if [ "${1:-}" = "--clean" ]; then
    echo "removing ${PREFIX}..."
    rm -rf "${PREFIX}" "${SRC_DIR}"
    exit 0
fi

STAMP="${PREFIX}/.sink-lcms2-stamp"
STAMP_VALUE="${LCMS2_VERSION}-${SINK_TARGET}-$(shasum -a 256 "$0" | cut -c1-12)"
if [ -f "${STAMP}" ] && [ "$(cat "${STAMP}")" = "${STAMP_VALUE}" ]; then
    echo "vendored lcms2 ${LCMS2_VERSION} already built at ${PREFIX}"
    echo "(run '$0 --clean' to force a rebuild)"
    exit 0
fi

mkdir -p "${CACHE_DIR}" "${BUILD_DIR}"

if [ ! -f "${TARBALL}" ]; then
    echo "downloading lcms2 ${LCMS2_VERSION}..."
    curl -fL --retry 3 -o "${TARBALL}.tmp" \
        "https://github.com/mm2/Little-CMS/releases/download/lcms${LCMS2_VERSION}/lcms2-${LCMS2_VERSION}.tar.gz"
    mv "${TARBALL}.tmp" "${TARBALL}"
fi

echo "verifying checksum..."
ACTUAL="$(shasum -a 256 "${TARBALL}" | awk '{print $1}')"
if [ "${ACTUAL}" != "${LCMS2_SHA256}" ]; then
    echo "ERROR: checksum mismatch for ${TARBALL}"
    echo "  expected ${LCMS2_SHA256}"
    echo "  actual   ${ACTUAL}"
    exit 1
fi

echo "extracting..."
rm -rf "${SRC_DIR}"
tar -xzf "${TARBALL}" -C "${BUILD_DIR}"

# The library only: its tools would want libjpeg and libtiff.
echo "configuring..."
(
    cd "${SRC_DIR}"
    ./configure --prefix="${PREFIX}" --disable-shared --enable-static --with-pic \
        --without-jpeg --without-tiff --without-zlib >/dev/null
)

echo "compiling..."
make -C "${SRC_DIR}/src" -j"$(sink_ncpu)" >/dev/null

echo "installing to ${PREFIX}..."
rm -rf "${PREFIX}"
make -C "${SRC_DIR}/src" install >/dev/null
make -C "${SRC_DIR}/include" install >/dev/null
cp "${SRC_DIR}/LICENSE" "${PREFIX}/LICENSE" 2>/dev/null || cp "${SRC_DIR}/COPYING" "${PREFIX}/LICENSE"
echo "${STAMP_VALUE}" > "${STAMP}"

if [ ! -f "${PREFIX}/lib/liblcms2.a" ] || [ ! -f "${PREFIX}/include/lcms2.h" ]; then
    echo "ERROR: liblcms2.a or lcms2.h missing from ${PREFIX}"
    exit 1
fi

echo
echo "vendored lcms2 ${LCMS2_VERSION} built at ${PREFIX}"
du -sh "${PREFIX}/lib/liblcms2.a"
