#!/bin/bash
# build.sh - Builds, tests and packages sink for Linux: the counterpart of
# releases/windows/build.ps1, and of the macOS package.sh -> makedmg.sh.
#
#   1. Checks the tree is clean (any change would be in the package but in no
#      commit), and reads the version from CMakeLists.txt.
#   2. Builds the vendored dependencies and sink, from scratch, inside Ubuntu
#      22.04: a program needs at least the glibc it was built against, so one
#      built on a newer system wouldn't start on an older one.
#   3. Runs the quick tests (ctest without the "integration" label, as CI does).
#   4. Stages the app folder with `cmake --install`: sink, its libraries,
#      resources and every bundled library's licence. Checks that it needs
#      nothing the oldest supported system lacks, that FFmpeg is LGPL, and
#      that no binary names this machine.
#   5. Makes the AppImage, and the .zsync file AppImageUpdate and its like
#      update it with, downloading only what changed.
#   6. Fills in the PKGBUILD for the AUR package, rainsink, which builds sink
#      from source on the user's machine.
#
# Output: releases/out/<version>/sink_linux_<version>.AppImage and .zsync, the
# AUR files in aur/ beside them, and build-linux.txt (commit, size, SHA-256).
#
# Ubuntu here is its official base image, unpacked into build-linux/ and
# entered with unshare: no Docker, no root, nothing installed. It needs user
# namespaces and an /etc/subuid entry for you, which distros set up. The first
# run downloads it and builds every library; later ones keep both.
#
# Usage: releases/linux/build.sh                  package the committed tree
#        releases/linux/build.sh --allow-dirty    package uncommitted changes
#                                                 (for testing only)
#        releases/linux/build.sh --clean          delete build-linux/

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
HERE="${ROOT}/releases/linux"
WORK="${ROOT}/build-linux"      # Ubuntu, and the copy of sink built in it
CACHE="${ROOT}/vendor/.cache"
UBUNTU="${WORK}/ubuntu"
SRC="${WORK}/sink"

# Everything downloaded is pinned, as in vendor/build_*.sh.
UBUNTU_VERSION="22.04.5"        # glibc 2.35: also Debian 12, Fedora 36, and newer
UBUNTU_SHA256="242cd8898b33ea806ef5f13b1076ed7c76f9f989d18384452f7166692438ff1a"
MAX_GLIBC="2.35"
APPIMAGETOOL_VERSION="1.9.1"
APPIMAGETOOL_SHA256="ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0"
RUNTIME_VERSION="20251108"      # what an AppImage starts with: it mounts the rest
RUNTIME_SHA256="2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d"

step() { printf '\n\033[36m%s\033[0m\n' "$1"; }
info() { echo "  - $1"; }
warn() { printf '  \033[33m! %s\033[0m\n' "$1"; }
fail() { printf '\n\033[31mFAILED: %s\033[0m\n' "$1" >&2; exit 1; }

# As root inside a user namespace: this user is its root, and the other users
# Ubuntu's packages make are ones /etc/subuid sets aside for this user.
as_root() { unshare --user --map-root-user --map-auto --mount --pid --fork "$@"; }

# Runs a command in Ubuntu, in /sink (the copy of the source).
in_ubuntu() {
    as_root /bin/bash -c '
        set -e
        ubuntu="$1" src="$2" cache="$3"; shift 3
        mount --rbind /dev "$ubuntu/dev"
        mount -t proc proc "$ubuntu/proc"
        mount -t tmpfs tmpfs "$ubuntu/tmp"
        mkdir -p "$ubuntu/sink"
        mount --bind "$src" "$ubuntu/sink"
        mkdir -p "$ubuntu/sink/vendor/.cache"
        mount --bind "$cache" "$ubuntu/sink/vendor/.cache"
        exec chroot "$ubuntu" /usr/bin/env -i HOME=/root TERM=dumb LC_ALL=C.UTF-8 \
            PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
            DEBIAN_FRONTEND=noninteractive CC=gcc-12 CXX=g++-12 \
            /bin/bash -c "cd /sink && $*"
    ' in_ubuntu "${UBUNTU}" "${SRC}" "${CACHE}" "$@"
}

fetch() { # url sha256 file
    local out="${CACHE}/$3"
    if [ ! -f "${out}" ]; then
        info "downloading $3"
        curl -fsSL --retry 3 -o "${out}.tmp" "$1"
        mv "${out}.tmp" "${out}"
    fi
    [ "$(sha256sum "${out}" | cut -d' ' -f1)" = "$2" ] || fail "checksum mismatch for ${out}"
}

ALLOW_DIRTY=""
case "${1:-}" in
    "") ;;
    --allow-dirty) ALLOW_DIRTY=1 ;;
    --clean)
        # Some of Ubuntu's files belong to its own users, so only its root can.
        if [ -d "${WORK}" ]; then as_root rm -rf --one-file-system "${WORK}"; fi
        exit 0 ;;
    *) fail "unknown option $1" ;;
esac

[ "$(uname -s)-$(uname -m)" = Linux-x86_64 ] || fail "this packages sink for x86_64 Linux, on one"
as_root true 2> /dev/null || fail "user namespaces aren't available (or /etc/subuid has no entry for $(id -un))"

# --- 1. version and tree --------------------------------------------------
step '1. Version and tree'
cd "${ROOT}"
VERSION="$(sed -nE 's/^project\(SinkTerminal VERSION ([0-9.]+).*/\1/p' CMakeLists.txt)"
[ -n "${VERSION}" ] || fail 'could not read the version from CMakeLists.txt'
TAG="v${VERSION%.0}-beta"        # as releases are tagged: 1.1.0 is v1.1-beta
info "version ${VERSION} (${TAG})"
COMMIT="$(git rev-parse --short HEAD)"
DIRTY="$(git status --porcelain)"
if [ -n "${DIRTY}" ]; then
    [ -n "${ALLOW_DIRTY}" ] || fail "uncommitted changes (commit them, or --allow-dirty for a test build):
${DIRTY}"
    warn 'uncommitted changes are being packaged (--allow-dirty)'
    COMMIT="${COMMIT} plus uncommitted changes"
fi
info "commit ${COMMIT}"

NAME="sink_linux_${VERSION}"
OUT="${ROOT}/releases/out/${VERSION}"
mkdir -p "${OUT}" "${CACHE}" "${WORK}"

# --- 2. build ---------------------------------------------------------------
step '2. Dependencies and build (release configuration, from scratch)'
if [ ! -f "${UBUNTU}/.sink-ready-${UBUNTU_VERSION}" ]; then
    fetch "https://cdimage.ubuntu.com/ubuntu-base/releases/22.04/release/ubuntu-base-${UBUNTU_VERSION}-base-amd64.tar.gz" \
          "${UBUNTU_SHA256}" "ubuntu-base-${UBUNTU_VERSION}-base-amd64.tar.gz"
    info "unpacking Ubuntu ${UBUNTU_VERSION}"
    if [ -d "${UBUNTU}" ]; then as_root rm -rf --one-file-system "${UBUNTU}"; fi
    mkdir -p "${UBUNTU}" "${SRC}"
    # dev/ is this machine's, mounted over it; making its nodes takes real root.
    as_root tar -xzf "${CACHE}/ubuntu-base-${UBUNTU_VERSION}-base-amd64.tar.gz" -C "${UBUNTU}" --exclude='dev/*'
    cp /etc/resolv.conf "${UBUNTU}/etc/resolv.conf"
    info 'installing the compilers and headers'
    in_ubuntu "apt-get -qq update && apt-get -qq -y install --no-install-recommends \
        ca-certificates curl gcc-12 g++-12 make cmake ninja-build nasm patch pkg-config python3 perl \
        file xz-utils zsync desktop-file-utils appstream git procps zsh \
        libwayland-dev wayland-protocols libxkbcommon-dev libegl-dev libgles-dev libdecor-0-dev \
        libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxfixes-dev libxss-dev libxtst-dev \
        libdrm-dev libgbm-dev libva-dev libpipewire-0.3-dev libpulse-dev libasound2-dev libdbus-1-dev \
        libibus-1.0-dev libudev-dev zlib1g-dev libfontconfig-dev \
        > /var/log/sink-apt.log 2>&1 || { tail -20 /var/log/sink-apt.log; exit 1; }
        ln -sf gcc-12 /usr/bin/cc; ln -sf g++-12 /usr/bin/c++; ln -sf gcc-12 /usr/bin/gcc; ln -sf g++-12 /usr/bin/g++"
    touch "${UBUNTU}/.sink-ready-${UBUNTU_VERSION}"
fi

# The source as git has it (what's ignored stays behind), into the copy built
# in Ubuntu, beside the libraries earlier runs built there.
mkdir -p "${SRC}"
find "${SRC}" -mindepth 1 -maxdepth 1 ! -name vendor -exec rm -rf {} +
if [ -d "${SRC}/vendor" ]; then
    find "${SRC}/vendor" -maxdepth 1 -type f -delete
    rm -rf "${SRC}/vendor/patches"
fi
git ls-files -z --cached --others --exclude-standard \
    | while IFS= read -r -d '' f; do if [ -e "$f" ]; then printf '%s\0' "$f"; fi; done \
    | tar -c --null -T - | tar -x -C "${SRC}"

LOG="${WORK}/build.log"
info "building (log in ${LOG#"${ROOT}/"})"
# The C++ library goes into sink itself: the one this compiler needs is newer
# than the oldest supported systems'.
in_ubuntu "set -e
    for lib in ffmpeg sdl3 sdl3_image text_stack shader_compiler lcms2; do ./vendor/build_\$lib.sh; done
    cmake -S . -B build-release -G Ninja -DCMAKE_INSTALL_PREFIX=/usr \
        -DCMAKE_EXE_LINKER_FLAGS='-static-libstdc++ -static-libgcc -Wl,-z,relro,-z,now'
    cmake --build build-release" > "${LOG}" 2>&1 || { tail -40 "${LOG}"; fail 'the build'; }

# --- 3. tests ---------------------------------------------------------------
step '3. Tests'
in_ubuntu "ctest --test-dir build-release -j4 -LE integration --output-on-failure" || fail 'the tests'

# --- 4. stage and check -------------------------------------------------------
step '4. Stage and check'
in_ubuntu "set -e
    rm -rf AppDir
    DESTDIR=/sink/AppDir cmake --install build-release --strip > /dev/null
    desktop-file-validate AppDir/usr/share/applications/*.desktop
    # For a system without libva (AppRun): Ubuntu's, and the libdrm it needs.
    mkdir -p AppDir/usr/lib/sink/fallback
    cp -L /usr/lib/x86_64-linux-gnu/libva.so.2 /usr/lib/x86_64-linux-gnu/libva-drm.so.2 \
        /usr/lib/x86_64-linux-gnu/libdrm.so.2 AppDir/usr/lib/sink/fallback/
    cp /usr/share/doc/libva2/copyright AppDir/usr/share/sink/licenses/libva-copyright
    cp /usr/share/doc/libdrm2/copyright AppDir/usr/share/sink/licenses/libdrm-copyright"
STAGE="${SRC}/AppDir"
cp "${HERE}/AppRun" "${STAGE}/AppRun"
cp "${STAGE}/usr/share/applications/com.rainmultimedia.sink.desktop" "${STAGE}/"
cp "${STAGE}/usr/share/icons/hicolor/256x256/apps/com.rainmultimedia.sink.png" "${STAGE}/"
ln -s com.rainmultimedia.sink.png "${STAGE}/.DirIcon"

LIBS="${STAGE}/usr/lib/sink"
BINARIES=("${STAGE}/usr/bin/sink" "${LIBS}"/*.so* "${LIBS}"/fallback/*.so*)
info "$(ls "${LIBS}"/*.so* | wc -l) libraries, $(ls "${STAGE}/usr/share/sink/licenses" | wc -l) licences"

# What may come from the system: glibc, zlib, and libva with libdrm (which
# have the fallback). Anything else has to be in the package.
for f in "${BINARIES[@]}"; do
    for dep in $(readelf -d "${f}" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'); do
        case "${dep}" in
            libc.so.6|libm.so.6|libpthread.so.0|libdl.so.2|libutil.so.1|ld-linux-x86-64.so.2|libz.so.1) ;;
            libva.so.2|libva-drm.so.2|libdrm.so.2) ;;
            *) [ -f "${LIBS}/${dep}" ] || fail "$(basename "${f}") needs ${dep}, which isn't in the package" ;;
        esac
    done
    newest="$(objdump -T "${f}" | grep -oE 'GLIBC_[0-9.]+' | sed 's/GLIBC_//' | sort -Vu | tail -1)"
    if [ "$(printf '%s\n' "${newest:-0}" "${MAX_GLIBC}" | sort -V | tail -1)" != "${MAX_GLIBC}" ]; then
        fail "$(basename "${f}") needs glibc ${newest}; the oldest supported system has ${MAX_GLIBC}"
    fi
done
info "self-contained, for glibc ${MAX_GLIBC} and later"

# sink is LGPL-2.1 and must not ship a GPL FFmpeg.
if grep -aq -- '--enable-gpl' "${LIBS}"/libavcodec.so.*; then fail 'the FFmpeg packaged is a GPL build'; fi
info 'FFmpeg is LGPL'

# As the Windows build: nothing shipped may name this machine.
for f in "${BINARIES[@]}"; do
    for path in "${ROOT}" "${HOME}"; do
        if grep -aqF -- "${path}" "${f}"; then fail "$(basename "${f}") names a build-machine path: ${path}"; fi
    done
done
info 'no build-machine paths'

# --- 5. AppImage ----------------------------------------------------------------
step '5. AppImage'
fetch "https://github.com/AppImage/appimagetool/releases/download/${APPIMAGETOOL_VERSION}/appimagetool-x86_64.AppImage" \
      "${APPIMAGETOOL_SHA256}" "appimagetool-${APPIMAGETOOL_VERSION}.AppImage"
fetch "https://github.com/AppImage/type2-runtime/releases/download/${RUNTIME_VERSION}/runtime-x86_64" \
      "${RUNTIME_SHA256}" "appimage-runtime-${RUNTIME_VERSION}"
# The update information names the newest release on GitHub, whatever its
# version, so an installed copy finds the next one. appimagetool writes the
# .zsync too, since zsyncmake is there.
in_ubuntu "set -e
    cp vendor/.cache/appimagetool-${APPIMAGETOOL_VERSION}.AppImage /tmp/appimagetool
    chmod +x /tmp/appimagetool
    ARCH=x86_64 VERSION=${VERSION} /tmp/appimagetool --appimage-extract-and-run \
        --runtime-file vendor/.cache/appimage-runtime-${RUNTIME_VERSION} \
        --updateinformation 'gh-releases-zsync|skyscapeparadise|sink|latest|sink_linux_*.AppImage.zsync' \
        AppDir ${NAME}.AppImage" > "${WORK}/appimage.log" 2>&1 \
    || { tail -30 "${WORK}/appimage.log"; fail 'appimagetool'; }
[ -f "${SRC}/${NAME}.AppImage.zsync" ] || fail 'no .zsync file was made'
mv "${SRC}/${NAME}.AppImage" "${SRC}/${NAME}.AppImage.zsync" "${OUT}/"
APPIMAGE_FILE="${OUT}/${NAME}.AppImage"

# It has to run here too, through its own launcher.
RAN="$("${APPIMAGE_FILE}" --version 2>&1 || true)"
case "${RAN}" in
    *"${VERSION}"*) info "runs: ${RAN}" ;;
    *) fail "the AppImage doesn't run: ${RAN}" ;;
esac

# --- 6. AUR ---------------------------------------------------------------------
step '6. AUR package'
mkdir -p "${OUT}/aur"
python3 "${HERE}/make_pkgbuild.py" "${VERSION}" "${TAG}" > "${OUT}/aur/PKGBUILD"
bash -n "${OUT}/aur/PKGBUILD" || fail 'the PKGBUILD'
if command -v makepkg > /dev/null; then
    (cd "${OUT}/aur" && makepkg --printsrcinfo > .SRCINFO)
    info 'PKGBUILD and .SRCINFO'
else
    warn 'no makepkg here: make .SRCINFO on Arch, with makepkg --printsrcinfo > .SRCINFO'
fi

HASH="$(sha256sum "${APPIMAGE_FILE}" | cut -d' ' -f1)"
SIZE="$(stat -c %s "${APPIMAGE_FILE}")"
cat > "${OUT}/build-linux.txt" <<TXT
sink ${VERSION} for Linux
commit:    ${COMMIT}
download:  ${NAME}.AppImage (${SIZE} bytes)
sha256:    ${HASH}
needs:     x86_64, glibc ${MAX_GLIBC} or later, a Vulkan driver
built:     $(date '+%Y-%m-%d %H:%M')
TXT

step 'Done'
info "${APPIMAGE_FILE}"
info "$(awk -v s="${SIZE}" 'BEGIN { printf "%.1f", s / 1048576 }') MB, SHA-256 ${HASH}"
if [ -n "${ALLOW_DIRTY}" ] && [ -n "${DIRTY}" ]; then warn 'uncommitted changes: for testing only'; fi
echo
echo "to publish: gh release upload ${TAG} ${APPIMAGE_FILE#"${ROOT}/"} ${APPIMAGE_FILE#"${ROOT}/"}.zsync"
echo "then the AUR (it builds from that tag, so push the tag first): copy aur/PKGBUILD and aur/.SRCINFO into the rainsink repository and push"
