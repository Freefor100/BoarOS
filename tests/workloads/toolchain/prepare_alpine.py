#!/usr/bin/env python3
"""Verify pinned Alpine APKs and assemble the native compiler root."""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import tempfile
import urllib.request
from pathlib import Path


ROOT = Path(__file__).resolve().parents[3]
ALPINE_MIRROR = "https://dl-cdn.alpinelinux.org/"

# Package name: (v3.22 riscv64 version, v3.23 aarch64 version, license).
PACKAGES = {
    "make": ("4.4.1-r3", "4.4.1-r3", "GPL-3.0-or-later"),
    "binutils": ("2.44-r3", "2.45.1-r0", "GPL-2.0-or-later AND LGPL-2.1-or-later AND BSD-3-Clause"),
    "gcc": ("14.2.0-r6", "15.2.0-r2", "GPL-2.0-or-later AND LGPL-2.1-or-later"),
    "gmp": ("6.3.0-r3", "6.3.0-r4", "LGPL-3.0-or-later OR GPL-2.0-or-later"),
    "isl26": ("0.26-r1", "0.26-r1", "MIT"),
    "jansson": ("2.14.1-r0", "2.14.1-r0", "MIT"),
    "libatomic": ("14.2.0-r6", "15.2.0-r2", "GPL-2.0-or-later AND LGPL-2.1-or-later"),
    "libgcc": ("14.2.0-r6", "15.2.0-r2", "GPL-2.0-or-later AND LGPL-2.1-or-later"),
    "libgomp": ("14.2.0-r6", "15.2.0-r2", "GPL-2.0-or-later AND LGPL-2.1-or-later"),
    "libstdc++": ("14.2.0-r6", "15.2.0-r2", "GPL-2.0-or-later AND LGPL-2.1-or-later"),
    "mpc1": ("1.3.1-r1", "1.3.1-r1", "LGPL-3.0-or-later"),
    "mpfr4": ("4.2.1_p1-r0", "4.2.2-r0", "LGPL-3.0-or-later"),
    "musl": ("1.2.5-r12", "1.2.5-r24", "MIT"),
    "musl-dev": ("1.2.5-r12", "1.2.5-r24", "MIT"),
    "zlib": ("1.3.2-r1", "1.4-r0", "Zlib"),
    "zstd-libs": ("1.5.7-r0", "1.6.0-r1", "BSD-3-Clause OR GPL-2.0-or-later"),
}


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(chunk)
    return value.hexdigest()


def sources(relative, packages):
    selected = {}
    for row in (ROOT / "references/sources.tsv").read_text().splitlines():
        if not row or row.startswith("#"):
            continue
        kind, path, url, revision, sha256 = row.split("\t")
        if Path(path).parent != relative or Path(path).name not in packages:
            continue
        filename = Path(path).name
        if kind != "file" or revision != "-" or url != ALPINE_MIRROR + path or len(sha256) != 64:
            raise ValueError(f"unexpected Alpine source row: {row}")
        if filename in selected:
            raise ValueError(f"duplicate Alpine source: {filename}")
        selected[filename] = sha256
    if selected.keys() != packages.keys():
        raise ValueError(f"Alpine closure differs: {selected.keys() ^ packages.keys()}")
    return selected


def verify_apk(relative, filename, sha256, expected):
    path = ROOT / "references" / relative / filename
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists():
        with tempfile.NamedTemporaryFile(dir=path.parent, prefix=".apk-", delete=False) as temporary:
            pending = Path(temporary.name)
            try:
                with urllib.request.urlopen(ALPINE_MIRROR + (relative / filename).as_posix(),
                                            timeout=120) as response:
                    shutil.copyfileobj(response, temporary)
            except BaseException:
                pending.unlink(missing_ok=True)
                raise
        if digest(pending) != sha256:
            pending.unlink()
            raise ValueError(f"SHA-256 mismatch: {filename}")
        pending.replace(path)
    if digest(path) != sha256:
        raise ValueError(f"SHA-256 mismatch: {filename}")
    text = subprocess.run(("bsdtar", "-xOf", str(path), ".PKGINFO"),
                          check=True, capture_output=True, text=True).stdout
    metadata = dict(line.split(" = ", 1) for line in text.splitlines()
                    if " = " in line and line.split(" = ", 1)[0] in
                    ("pkgname", "pkgver", "license", "arch"))
    if metadata != expected:
        raise ValueError(f"APK metadata mismatch: {filename}: {metadata}")
    listing = subprocess.run(("bsdtar", "-tf", str(path)), check=True,
                             capture_output=True, text=True).stdout
    for member in listing.splitlines():
        if member.startswith("/") or ".." in Path(member).parts:
            raise ValueError(f"unsafe APK member: {filename}: {member}")
    return path


def tree_digest(tree):
    value = hashlib.sha256()
    for entry in sorted(tree.rglob("*")):
        relative = entry.relative_to(tree).as_posix()
        value.update(relative.encode() + b"\0")
        value.update(f"{entry.lstat().st_mode & 0o7777:o}".encode() + b"\0")
        if entry.is_symlink():
            value.update(b"link\0" + str(entry.readlink()).encode() + b"\0")
        elif entry.is_file():
            value.update(b"file\0" + digest(entry).encode() + b"\0")
        elif entry.is_dir():
            value.update(b"dir\0")
        else:
            raise ValueError(f"unsupported compiler tree entry: {relative}")
    return value.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arch", choices=("riscv", "aarch64"), default="riscv")
    args = parser.parse_args()
    riscv = args.arch == "riscv"
    apk_arch = "riscv64" if riscv else "aarch64"
    relative = Path(f"alpine/{'v3.22' if riscv else 'v3.23'}/main/{apk_arch}")
    destination = ROOT / ("build/offline-c" if riscv else "build/aarch64/offline-c") / "alpine-tree"
    identity_path = destination.with_suffix(".identity.json")
    expected = {}
    for name, (rv_version, arm_version, license_expression) in PACKAGES.items():
        version = rv_version if riscv else arm_version
        expected[f"{name}-{version}.apk"] = {"pkgname": name, "pkgver": version,
                                             "license": license_expression, "arch": apk_arch}
    selected = sources(relative, expected)
    packages = [verify_apk(relative, name, selected[name], expected[name]) for name in sorted(selected)]
    manifest = hashlib.sha256(json.dumps(selected, sort_keys=True).encode()).hexdigest()
    if destination.exists():
        if not identity_path.is_file():
            raise ValueError("compiler tree exists without identity; remove stale ignored tree")
        recorded = json.loads(identity_path.read_text())
        if recorded.get("tree_sha256") != tree_digest(destination):
            raise ValueError("compiler tree differs from its pinned identity")
        if recorded.get("manifest_sha256") == manifest:
            print(f"Alpine native compiler: {len(packages)} verified APKs, cached tree verified")
            return
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="alpine-tree.", dir=destination.parent) as temporary:
        tree = Path(temporary)
        for archive in packages:
            subprocess.run(("bsdtar", "-xf", str(archive), "-C", str(tree),
                            "--exclude", ".PKGINFO", "--exclude", ".SIGN.*"),
                           check=True)
        for executable in ("usr/bin/gcc", "usr/bin/as", f"lib/ld-musl-{apk_arch}.so.1"):
            if not (tree / executable).is_file():
                raise ValueError(f"compiler payload lacks {executable}")
        identity = {"manifest_sha256": manifest,
                    "tree_sha256": tree_digest(tree)}
        # Prepare completely before replacing an unchanged older package closure.
        previous = destination.with_name("alpine-tree.previous")
        if previous.exists(): raise ValueError("unfinished compiler cache replacement")
        if destination.exists(): os.rename(destination, previous)
        try:
            os.rename(tree, destination)
        except BaseException:
            if previous.exists(): os.rename(previous, destination)
            raise
        if previous.exists(): shutil.rmtree(previous)
    identity_path.write_text(json.dumps(identity, sort_keys=True, indent=2) + "\n")
    print(f"Alpine native compiler: {len(packages)} verified APKs, "
          f"tree SHA-256 {identity['tree_sha256']}")


if __name__ == "__main__":
    main()
