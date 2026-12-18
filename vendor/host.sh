#!/bin/bash
# host.sh - What the vendored builds need to know about the machine they run on.
#
# Sourced by vendor/build_*.sh (not the Windows ones, which have their own
# build_windows_deps.sh). macOS and Linux build the same versions from the same
# checksums; what differs is collected here, so each script asks once:
#
#   SINK_HOST          macos | linux
#   SINK_TARGET        what the libraries are built for, for the stamps:
#                      the macOS deployment target, or linux-<arch>
#   SINK_SO_RE         a regex matching a shared library's file-name suffix
#                      (".62.dylib", ".so.62"), for the leak checks
#   SINK_CMAKE_HOST    extra CMake arguments: the deployment target on macOS;
#                      on Linux an $ORIGIN rpath, so vendored libraries find
#                      their siblings as they do through @loader_path on macOS
#   sink_ncpu          the number of cores, for -j
#   sink_require_target
#                      fails unless the target is set (macOS: sdk_env.sh)
#   sink_shlib DIR NAME [VERSION]
#                      the path of a shared library: DIR/libNAME.VERSION.dylib
#                      or DIR/libNAME.so.VERSION
#   sink_needed FILE...
#                      the libraries each file links, one per line
#                      (otool -L / readelf's NEEDED)
#   sink_check_self_built PREFIX
#                      fails if a library in PREFIX/lib links a copy of one of
#                      its siblings from elsewhere (Homebrew on macOS, /usr/lib
#                      on Linux), or on macOS targets a newer macOS than
#                      SINK_TARGET

case "$(uname -s)" in
    Darwin) SINK_HOST=macos ;;
    Linux)  SINK_HOST=linux ;;
    *) echo "ERROR: vendor/build_*.sh build for macOS and Linux; on Windows use build_windows_deps.sh"; exit 1 ;;
esac

if [ "${SINK_HOST}" = macos ]; then
    SINK_TARGET="${MACOSX_DEPLOYMENT_TARGET:-unset}"
    SINK_SO_RE='(\.[0-9]+)*\.dylib'
    SINK_CMAKE_HOST=(-DCMAKE_OSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-}")
else
    SINK_TARGET="linux-$(uname -m)"
    SINK_SO_RE='\.so(\.[0-9]+)*'
    # $ORIGIN, literally: the dynamic loader expands it to the library's own
    # directory. Not -Wl,-z,origin-only tricks; CMake writes it as RUNPATH.
    SINK_CMAKE_HOST=(-DCMAKE_INSTALL_RPATH='$ORIGIN' -DCMAKE_POSITION_INDEPENDENT_CODE=ON)
fi

sink_ncpu() {
    if [ "${SINK_HOST}" = macos ]; then sysctl -n hw.ncpu; else nproc; fi
}

sink_require_target() {
    if [ "${SINK_HOST}" = macos ] && [ -z "${MACOSX_DEPLOYMENT_TARGET:-}" ]; then
        echo "ERROR: MACOSX_DEPLOYMENT_TARGET is not set. Run via ./build.sh, or"
        echo "       'source ./sdk_env.sh' first, so $1 targets the macOS sink supports."
        exit 1
    fi
}

sink_shlib() {
    local dir="$1" name="$2" ver="${3:-}"
    if [ "${SINK_HOST}" = macos ]; then
        echo "${dir}/lib${name}${ver:+.${ver}}.dylib"
    else
        echo "${dir}/lib${name}.so${ver:+.${ver}}"
    fi
}

sink_needed() {
    local f
    for f in "$@"; do
        if [ ! -f "${f}" ]; then
            # A missing file would otherwise read as "links nothing".
            echo "ERROR: expected build output missing: ${f}" >&2
            exit 1
        fi
        if [ "${SINK_HOST}" = macos ]; then
            otool -L "${f}" | tail -n +2 | awk '{print $1}'
        else
            readelf -d "${f}" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'
        fi
    done
}

sink_check_self_built() {
    local prefix="$1" f dep resolved minos
    for f in "${prefix}"/lib/*.dylib "${prefix}"/lib/*.so*; do
        [ -e "${f}" ] || continue
        [ -L "${f}" ] && continue
        if [ "${SINK_HOST}" = macos ]; then
            if otool -L "${f}" | tail -n +2 | grep -q "/opt/homebrew"; then
                echo "ERROR: ${f} links a Homebrew library:"
                otool -L "${f}" | grep "/opt/homebrew" | sed 's/^/    /'
                exit 1
            fi
            minos="$(otool -l "${f}" | awk '/LC_BUILD_VERSION/{f=1} f && /minos/{print $2; exit}')"
            if [ "${minos}" != "${MACOSX_DEPLOYMENT_TARGET}" ]; then
                echo "ERROR: ${f} targets macOS ${minos}, not ${MACOSX_DEPLOYMENT_TARGET}"
                exit 1
            fi
        else
            # Each sibling it links has to resolve to the sibling, through
            # $ORIGIN, and not to the distro's copy in /usr/lib.
            for dep in $(sink_needed "${f}"); do
                [ -e "${prefix}/lib/${dep}" ] || continue
                resolved="$(ldd "${f}" | awk -v d="${dep}" '$1 == d {print $3}')"
                if [ "$(readlink -f "${resolved}")" != "$(readlink -f "${prefix}/lib/${dep}")" ]; then
                    echo "ERROR: ${f} loads ${dep} from ${resolved:-nowhere}, not ${prefix}/lib"
                    exit 1
                fi
            done
        fi
    done
}
