#!/usr/bin/env python3
"""Create a minimal ext4 root disk for a BoarOS serial shell."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile


REPOSITORY = Path(__file__).resolve().parents[1]
PACKAGES = {
    "riscv64": "busybox-static-1.37.0-r30.apk",
    "loongarch64": "busybox-static-1.37.0-r30.apk",
    "aarch64": "busybox-static-1.37.0-r31.apk",
}


def build_image(arch, output, dynamic_musl_loader=None):
    if output.is_file():
        return
    package_name = "busybox-1.37.0-r31.apk" if dynamic_musl_loader else PACKAGES[arch]
    key = f"alpine/v3.23/main/{arch}/{package_name}"
    manifest = REPOSITORY / "references/sources.tsv"
    for line in manifest.read_text().splitlines():
        if line.startswith(f"file\t{key}\t"):
            _, _, url, _, checksum = line.split("\t")
            break
    else:
        raise ValueError(f"missing package in {manifest}: {key}")

    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".rootfs-", dir=output.parent) as temporary:
        work = Path(temporary)
        package = work / package_name
        subprocess.run(["curl", "-fsSL", url, "-o", package], check=True)
        if hashlib.sha256(package.read_bytes()).hexdigest() != checksum:
            raise ValueError(f"package checksum mismatch: {url}")

        root = work / "root"
        for directory in ("bin", "dev", "etc", "proc"):
            (root / directory).mkdir(parents=True)
        init = root / "init"
        # APK v2 concatenates tar streams for the signature, metadata and files.
        member = "bin/busybox" if dynamic_musl_loader else "bin/busybox.static"
        with tarfile.open(package, "r:gz", ignore_zeros=True) as archive:
            with archive.extractfile(member) as binary, init.open("wb") as dest:
                shutil.copyfileobj(binary, dest)
        init.chmod(0o755)
        if dynamic_musl_loader:
            lib = root / "lib"
            lib.mkdir()
            loader = lib / "ld-musl-aarch64.so.1"
            shutil.copyfile(dynamic_musl_loader, loader)
            loader.chmod(0o755)
            (lib / "libc.musl-aarch64.so.1").symlink_to(loader.name)
        (root / "bin/busybox").symlink_to("../init")
        for applet in ("sh", "cat", "ls", "uname", "mount", "umount", "ps", "poweroff"):
            (root / "bin" / applet).symlink_to("busybox")
        (root / "etc/inittab").write_text(
            "::sysinit:/bin/mount -t proc proc /proc\n"
            "ttyS0::askfirst:-/bin/sh\n"
        )

        image = work / "root.img"
        with image.open("wb") as disk:
            disk.truncate(64 * 1024 * 1024)
        subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "4096",
                        "-O", "^metadata_csum,^64bit,^orphan_file",
                        "-d", root, image], check=True)
        subprocess.run(["debugfs", "-w", "-f", "-", image], check=True, text=True,
                       input="cd /dev\nmknod console c 5 1\nmknod null c 1 3\n"
                             "mknod tty c 5 0\nmknod ttyS0 c 4 64\n",
                       stdout=subprocess.DEVNULL)

        # Publish a complete disk without replacing one created concurrently.
        try:
            os.link(image, output)
        except FileExistsError:
            if not output.is_file():
                raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("arch", choices=PACKAGES)
    parser.add_argument("output", type=Path)
    parser.add_argument("--dynamic-musl-loader", type=Path,
                        help="use the original dynamic AArch64 BusyBox with this musl loader")
    args = parser.parse_args()
    if args.dynamic_musl_loader and args.arch != "aarch64":
        parser.error("--dynamic-musl-loader requires aarch64")
    try:
        build_image(args.arch, args.output, args.dynamic_musl_loader)
    except (OSError, ValueError, KeyError, tarfile.TarError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"mkrootfs: {error}\n")


if __name__ == "__main__":
    main()
