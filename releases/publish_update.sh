#!/bin/bash
# publish_update.sh - Offer a GitHub release to existing installs as an update.
#
# Usage: releases/publish_update.sh <tag> [<windows installer>]
#        e.g. releases/publish_update.sh v0.15 sink-setup.exe
#
# Run it last, after package.sh, signapp.sh and makedmg.sh, once the release
# exists on GitHub with its notes written. It:
#
#   1. reads the version out of the app inside sink.dmg -- the DMG being
#      published, not whatever sink.app happens to be lying around;
#   2. signs sink.dmg with sink's update key (EdDSA, kept in the Keychain);
#   3. writes appcast.xml describing it, with the release's own notes as the
#      text Sparkle shows, and signs the feed too (Info.plist sets
#      SURequireSignedFeed, so an unsigned feed is ignored);
#   4. uploads both to the release, replacing any sink.dmg already there, so
#      the signature always matches the bytes people download.
#
# Given a Windows installer too -- releases/out/<version>/sink_windows_<version>.exe
# from releases/windows/build.ps1, copied to this Mac -- the same feed gets a
# second item for it, and the installer is signed with the same key and
# uploaded beside the DMG. One feed serves both systems: each item's
# enclosure says which system it's for (sparkle:os), Sparkle takes "macos"
# and WinSparkle "windows-x64", and each ignores the other's. Both check the
# same EdDSA key. The installer's version comes from its own version
# information (sink.iss sets it to sink's). Without one, the feed has only
# the Mac item, and Windows copies see no update.
#
# Installed copies of sink read the feed from releases/latest/download/, which
# GitHub points at whichever release is marked latest -- so a draft or a
# pre-release is never offered, and publishing a newer release retires this
# feed automatically.
#
# The signing key was created with
#     vendor/sparkle/bin/generate_keys --account com.rainmultimedia.sink
# Losing it means existing installs can never accept another update, so keep a
# backup somewhere safe:
#     vendor/sparkle/bin/generate_keys --account com.rainmultimedia.sink -x <file>

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "${SCRIPT_DIR}/.."

REPO="skyscapeparadise/sink"
KEY_ACCOUNT="com.rainmultimedia.sink"
DMG="sink.dmg"
APPCAST="appcast.xml"

TAG="${1:-}"
WIN_INSTALLER="${2:-}"
if [ -z "${TAG}" ]; then
    echo "usage: $0 <tag> [<windows installer>]    (e.g. $0 v0.15 sink-setup.exe)" >&2
    exit 1
fi
# The oldest Windows sink runs on: 10 version 1809, the first with ConPTY.
WIN_MIN_SYSTEM="10.0.17763"
# Arguments WinSparkle passes to the installer (Inno Setup, built by
# releases/windows/build.ps1) when it runs it: a progress window only, no
# questions, no cancelling halfway. sink.iss opens sink again afterwards.
WIN_INSTALLER_ARGS="/SILENT /SP- /NOCANCEL /SUPPRESSMSGBOXES"

command -v gh > /dev/null || { echo "ERROR: gh (GitHub CLI) not found" >&2; exit 1; }
[ -f "${DMG}" ] || { echo "ERROR: ${DMG} not found; run releases/makedmg.sh first" >&2; exit 1; }
if [ -n "${WIN_INSTALLER}" ]; then
    [ -f "${WIN_INSTALLER}" ] || { echo "ERROR: ${WIN_INSTALLER} not found" >&2; exit 1; }
    case "${WIN_INSTALLER}" in
        *.exe) ;;
        *) echo "ERROR: ${WIN_INSTALLER}: WinSparkle runs the download as a program; give it the setup .exe" >&2; exit 1 ;;
    esac
fi

./vendor/fetch_sparkle.sh > /dev/null
SIGN_UPDATE="vendor/sparkle/bin/sign_update"

# 1. The release has to exist already, published rather than a draft, and not
# a pre-release -- otherwise releases/latest never points at it.
echo "checking release ${TAG}..."
RELEASE_STATE="$(gh release view "${TAG}" -R "${REPO}" --json isDraft,isPrerelease \
    -q '"\(.isDraft) \(.isPrerelease)"')" \
    || { echo "ERROR: no release ${TAG} on ${REPO}; create it first" >&2; exit 1; }
if [ "${RELEASE_STATE}" != "false false" ]; then
    echo "ERROR: ${TAG} is a draft or a pre-release; installed copies only see" >&2
    echo "       the release GitHub marks latest. Publish it as a full release." >&2
    exit 1
fi
NOTES="$(gh release view "${TAG}" -R "${REPO}" --json body -q .body)"

# 2. Version numbers from the app actually inside the DMG.
echo "reading version from ${DMG}..."
MOUNT="$(mktemp -d)"
cleanup() { hdiutil detach "${MOUNT}" -quiet 2>/dev/null || true; rmdir "${MOUNT}" 2>/dev/null || true; }
trap cleanup EXIT
hdiutil attach "${DMG}" -nobrowse -readonly -mountpoint "${MOUNT}" -quiet
PLIST="${MOUNT}/sink.app/Contents/Info.plist"
plist_value() { /usr/libexec/PlistBuddy -c "Print :$1" "${PLIST}"; }
VERSION="$(plist_value CFBundleVersion)"
SHORT_VERSION="$(plist_value CFBundleShortVersionString)"
MIN_SYSTEM="$(plist_value LSMinimumSystemVersion)"
plist_value SUPublicEDKey > /dev/null 2>&1 \
    || { echo "ERROR: sink.app in ${DMG} has no SUPublicEDKey; was it built by package.sh?" >&2; exit 1; }
cleanup
trap - EXIT
echo "  version ${SHORT_VERSION} (build ${VERSION}), macOS ${MIN_SYSTEM}+"

# 3. Sign the DMG. Prints: sparkle:edSignature="..." length="..."
echo "signing ${DMG}..."
ENCLOSURE_SIGNATURE="$("${SIGN_UPDATE}" --account "${KEY_ACCOUNT}" "${DMG}")"

# 3b. The Windows installer, if there is one: its version, out of the
# VS_FIXEDFILEINFO block in its version resource (found by that block's
# signature, 0xFEEF04BD), and its signature from the same key.
PUB_DATE="$(LC_ALL=C date -u "+%a, %d %b %Y %H:%M:%S +0000")"
WIN_ITEM=""
if [ -n "${WIN_INSTALLER}" ]; then
    echo "reading version from ${WIN_INSTALLER}..."
    WIN_VERSION="$(python3 - "${WIN_INSTALLER}" <<'PY'
import struct, sys
data = open(sys.argv[1], "rb").read()
at = data.find(struct.pack("<I", 0xFEEF04BD))
if at < 0:
    sys.exit("no version information")
ms, ls = struct.unpack_from("<II", data, at + 8)
parts = [ms >> 16, ms & 0xFFFF, ls >> 16, ls & 0xFFFF]
if parts[3] == 0:
    parts = parts[:3]
print(".".join(map(str, parts)))
PY
)" || { echo "ERROR: could not read a version from ${WIN_INSTALLER}" >&2; exit 1; }
    echo "  version ${WIN_VERSION}, Windows ${WIN_MIN_SYSTEM}+"
    if [ "${WIN_VERSION}" != "${VERSION}" ]; then
        echo "  note: the Mac build is ${VERSION}; each system compares against its own item"
    fi

    echo "signing ${WIN_INSTALLER}..."
    WIN_SIGNATURE="$("${SIGN_UPDATE}" --account "${KEY_ACCOUNT}" "${WIN_INSTALLER}")"

    # WinSparkle shows the description as HTML, not markdown, so the notes
    # go through GitHub's own renderer -- the same HTML the release page shows.
    WIN_NOTES_HTML="$(gh api markdown -f text="${NOTES}" -f mode=gfm -f context="${REPO}")"
    WIN_NOTES_CDATA="${WIN_NOTES_HTML//]]>/]]]]><![CDATA[>}"
    WIN_ARGS_ATTR=""
    if [ -n "${WIN_INSTALLER_ARGS}" ]; then
        WIN_ARGS_ATTR="sparkle:installerArguments=\"${WIN_INSTALLER_ARGS}\""
    fi
    WIN_ITEM="
        <item>
            <title>sink ${WIN_VERSION}</title>
            <pubDate>${PUB_DATE}</pubDate>
            <sparkle:version>${WIN_VERSION}</sparkle:version>
            <sparkle:shortVersionString>${WIN_VERSION}</sparkle:shortVersionString>
            <sparkle:minimumSystemVersion>${WIN_MIN_SYSTEM}</sparkle:minimumSystemVersion>
            <description><![CDATA[${WIN_NOTES_CDATA}]]></description>
            <enclosure url=\"https://github.com/${REPO}/releases/download/${TAG}/$(basename "${WIN_INSTALLER}")\"
                       sparkle:os=\"windows-x64\"
                       type=\"application/octet-stream\"
                       ${WIN_ARGS_ATTR}
                       ${WIN_SIGNATURE} />
        </item>"
fi

# 4. The feed. Release notes go in as markdown inside CDATA; the only sequence
# that can break out of CDATA is "]]>", so split any that appear. The Mac
# item's enclosure says sparkle:os="macos": WinSparkle takes an enclosure that
# names no system as its own, and would offer Windows the DMG.
NOTES_CDATA="${NOTES//]]>/]]]]><![CDATA[>}"
cat > "${APPCAST}" <<EOF
<?xml version="1.0" encoding="utf-8"?>
<rss version="2.0" xmlns:sparkle="http://www.andymatuschak.org/xml-namespaces/sparkle">
    <channel>
        <title>sink</title>
        <link>https://github.com/${REPO}</link>
        <item>
            <title>sink ${SHORT_VERSION}</title>
            <pubDate>${PUB_DATE}</pubDate>
            <sparkle:version>${VERSION}</sparkle:version>
            <sparkle:shortVersionString>${SHORT_VERSION}</sparkle:shortVersionString>
            <sparkle:minimumSystemVersion>${MIN_SYSTEM}</sparkle:minimumSystemVersion>
            <sparkle:fullReleaseNotesLink>https://github.com/${REPO}/releases</sparkle:fullReleaseNotesLink>
            <description sparkle:format="markdown"><![CDATA[${NOTES_CDATA}]]></description>
            <enclosure url="https://github.com/${REPO}/releases/download/${TAG}/${DMG}"
                       sparkle:os="macos"
                       type="application/octet-stream"
                       ${ENCLOSURE_SIGNATURE} />
        </item>${WIN_ITEM}
    </channel>
</rss>
EOF
echo "signing ${APPCAST}..."
"${SIGN_UPDATE}" --account "${KEY_ACCOUNT}" "${APPCAST}" > /dev/null

# 5. Upload. This is what makes the update live for everyone running sink,
# so confirm first.
echo
echo "ready to publish sink ${SHORT_VERSION} as an update via ${TAG}:"
if [ -n "${WIN_INSTALLER}" ]; then
    echo "  and to Windows as ${WIN_VERSION}"
    echo "  uploads ${DMG} and ${WIN_INSTALLER} (replacing any on the release) and ${APPCAST}"
else
    echo "  (Mac only: no Windows installer given)"
    echo "  uploads ${DMG} (replacing the one on the release) and ${APPCAST}"
fi
printf "go ahead? [y/N] "
read -r ANSWER
case "${ANSWER}" in
    y|Y|yes) ;;
    *) echo "not published. ${APPCAST} is left here to look over."; exit 1 ;;
esac
gh release upload "${TAG}" -R "${REPO}" "${DMG}" ${WIN_INSTALLER:+"${WIN_INSTALLER}"} "${APPCAST}" --clobber
rm -f "${APPCAST}"

echo
echo "published. installed copies will see ${SHORT_VERSION} on their next check"
echo "(daily), or right away from Check for Updates… (the sink menu on a Mac,"
echo "sink's own menu on Windows)"
