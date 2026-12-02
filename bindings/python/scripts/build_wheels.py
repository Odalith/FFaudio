#!/usr/bin/env python3
"""Builds the PyPI wheels of the Python bindings, one per platform, with the native libraries inside.

    build_wheels.py <staged-dir> <out-dir> [--version X.Y.Z]

<staged-dir> is what bindings/csharp/scripts/stage-native.sh makes from a release's archives (run on macOS, which
gives the macOS libraries their install names): runtimes/<rid>/native/ with the libraries under the names they load
each other by, and licenses/<rid>/. Each platform there becomes a wheel tagged py3-none-<platform> (the bindings are
ctypes, so any Python 3.9+): the package from bindings/python/ffaudio, the libraries in ffaudio/_libs (where
_native.py looks first), the licenses in ffaudio/_libs/licenses. The version is pyproject.toml's unless given.

Nothing comes from the system (SDL3 is linked into libffaudio since 4.3); the Linux wheels' glibc floor is the
build's (Ubuntu 24.04: 2.39), hence manylinux_2_39. Written with zipfile: a wheel is a zip with a .dist-info folder, and building it
this way needs nothing installed.
"""
import base64
import hashlib
import os
import re
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
BINDINGS = os.path.dirname(HERE)

PLATFORMS = {
    "linux-x64": "manylinux_2_39_x86_64",
    "linux-arm64": "manylinux_2_39_aarch64",
    "win-x64": "win_amd64",
    "osx-x64": "macosx_10_15_x86_64",
    "osx-arm64": "macosx_11_0_arm64",
}


def project_version() -> str:
    with open(os.path.join(BINDINGS, "pyproject.toml"), encoding="utf-8") as f:
        m = re.search(r'^version\s*=\s*"([^"]+)"', f.read(), re.M)
    if not m:
        sys.exit("no version in pyproject.toml")
    return m.group(1)


def metadata(version: str) -> str:
    with open(os.path.join(BINDINGS, "README.md"), encoding="utf-8") as f:
        readme = f.read()
    return "\n".join([
        "Metadata-Version: 2.1",
        "Name: ffaudio",
        f"Version: {version}",
        "Summary: Python bindings (ctypes) for ffaudio, the music playback library on FFmpeg and SDL",
        "Home-page: https://github.com/Odalith/ffAudio",
        "License: LGPL-2.1-or-later",
        "Requires-Python: >=3.9",
        "Classifier: License :: OSI Approved :: GNU Lesser General Public License v2 or later (LGPLv2+)",
        "Classifier: Programming Language :: Python :: 3",
        "Classifier: Topic :: Multimedia :: Sound/Audio :: Players",
        "Description-Content-Type: text/markdown",
        "",
        readme,
    ])


def record_line(name: str, data: bytes) -> str:
    digest = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode()
    return f"{name},sha256={digest},{len(data)}"


def build(rid: str, tag: str, staged: str, out: str, version: str) -> str:
    native = os.path.join(staged, "runtimes", rid, "native")
    licenses = os.path.join(staged, "licenses", rid)
    files = []   # (name in the wheel, bytes, unix mode)
    pkg = os.path.join(BINDINGS, "ffaudio")
    for n in sorted(os.listdir(pkg)):
        if n.endswith(".py"):
            with open(os.path.join(pkg, n), "rb") as f:
                files.append((f"ffaudio/{n}", f.read(), 0o644))
    for n in sorted(os.listdir(native)):
        with open(os.path.join(native, n), "rb") as f:
            files.append((f"ffaudio/_libs/{n}", f.read(), 0o755))
    if os.path.isdir(licenses):
        for root, _, names in sorted(os.walk(licenses)):
            for n in sorted(names):
                p = os.path.join(root, n)
                rel = os.path.relpath(p, licenses).replace(os.sep, "/")
                with open(p, "rb") as f:
                    files.append((f"ffaudio/_libs/licenses/{rel}", f.read(), 0o644))
    info = f"ffaudio-{version}.dist-info"
    files.append((f"{info}/METADATA", metadata(version).encode(), 0o644))
    files.append((f"{info}/WHEEL", "\n".join(["Wheel-Version: 1.0", "Generator: ffaudio build_wheels.py",
                                             "Root-Is-Purelib: false", f"Tag: py3-none-{tag}", ""]).encode(), 0o644))
    files.append((f"{info}/top_level.txt", b"ffaudio\n", 0o644))
    record = [record_line(n, d) for n, d, _ in files] + [f"{info}/RECORD,,"]
    files.append((f"{info}/RECORD", ("\n".join(record) + "\n").encode(), 0o644))

    path = os.path.join(out, f"ffaudio-{version}-py3-none-{tag}.whl")
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        for n, d, mode in files:
            zi = zipfile.ZipInfo(n, date_time=(2026, 1, 1, 0, 0, 0))
            zi.external_attr = (0o100000 | mode) << 16
            zi.compress_type = zipfile.ZIP_DEFLATED
            z.writestr(zi, d)
    return path


def main() -> None:
    args = sys.argv[1:]
    version = None
    if "--version" in args:
        i = args.index("--version")
        version = args[i + 1]
        del args[i:i + 2]
    if len(args) != 2:
        sys.exit(__doc__)
    staged, out = args
    version = version or project_version()
    os.makedirs(out, exist_ok=True)
    made = 0
    for rid, tag in PLATFORMS.items():
        if not os.path.isdir(os.path.join(staged, "runtimes", rid, "native")):
            print(f"note: no {rid} libraries staged: no {tag} wheel")
            continue
        p = build(rid, tag, staged, out, version)
        print(f"{os.path.basename(p)}  {os.path.getsize(p) // 1024} KB")
        made += 1
    if not made:
        sys.exit("no platform staged")


if __name__ == "__main__":
    main()
