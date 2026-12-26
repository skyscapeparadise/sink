#!/usr/bin/env python3
"""make_pkgbuild.py <version> <tag> - the PKGBUILD for rainsink, sink's AUR package.

makepkg downloads everything first and builds without a network, so the
vendored libraries' source has to be listed: this reads the addresses and
checksums out of vendor/build_*.sh, so they're only ever written there.
build.sh runs it.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPTS = ["ffmpeg", "sdl3", "sdl3_image", "text_stack", "shader_compiler", "lcms2"]


def vendored():
    """(file name in vendor/.cache, address, sha256) for each library."""
    found = []
    for script in SCRIPTS:
        text = (ROOT / f"vendor/build_{script}.sh").read_text()
        pins = dict(re.findall(r'^(\w+_(?:VERSION|SHA256))="([^"]+)"', text, re.M))
        code = "\n".join(l for l in text.split("\n") if not l.lstrip().startswith("#"))
        # Quoted addresses only: README text quotes FFmpeg's too, bare.
        urls = re.findall(r'"(https://[^"\s]+\.tar\.[a-z]+)"', code)
        if not urls or len(urls) != len([k for k in pins if k.endswith("_SHA256")]):
            sys.exit(f"vendor/build_{script}.sh: {len(urls)} addresses, but not as many checksums")
        for url in urls:
            var = re.search(r"\$\{(\w+)_VERSION\}", url).group(1)
            url = url.replace("${%s_VERSION}" % var, pins[f"{var}_VERSION"])
            name = url.rsplit("/", 1)[1]
            # GitHub's own archives are named for the tag alone.
            repo = re.match(r"https://github\.com/[^/]+/([^/]+)/archive/refs/tags/", url)
            if repo:
                name = f"{repo.group(1)}-{name}"
            found.append((name, url, pins[f"{var}_SHA256"]))
    return found


def main():
    version, tag = sys.argv[1:3]
    libs = vendored()
    sources = "\n".join(f"        '{name}::{url}'" for name, url, _ in libs)
    sums = "\n".join(f"            '{sha}'" for _, _, sha in libs)
    names = " ".join(f"'{name}'" for name, _, _ in libs)
    text = (ROOT / "releases/linux/PKGBUILD.in").read_text()
    for key, value in {"VERSION": version, "TAG": tag, "SOURCES": sources,
                       "SUMS": sums, "TARBALLS": names}.items():
        text = text.replace(f"@{key}@", value)
    sys.stdout.write(text)


main()
