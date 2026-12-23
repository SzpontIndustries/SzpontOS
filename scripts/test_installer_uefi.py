#!/usr/bin/env python3
"""Install the CLI ISO onto blank AHCI storage, inspect it and boot twice in OVMF."""
import argparse
from pathlib import Path
import subprocess
import tarfile
import tempfile
import uuid

from disk_test import (MIB, Guest, boot_check, check_esp, check_ext2, extract,
                       inode, prepared_gpt, run)
from test_kernel import require
from uefi_tools import DependencyError, check_tools


def install(iso, image):
    with image.open("xb") as disk:
        disk.truncate(8706 * MIB)
    with Guest(iso, "installer-uefi", [image], 512) as guest:
        output = guest.command("/usr/bin/szpontinstall --install --disk /dev/sda --confirm-erase /dev/sda",
                               timeout=300)
        require("Installation complete. UEFI boot files and Ext2 system verified." in output, output)
        guest.poweroff()
    print("PASS CLI ISO installation and poweroff", flush=True)


def inspect(build, image, folder):
    # Validate both GPT copies against the installer geometry before using any offsets.
    parts = [dict(number=i, start=start, end=end - 1, partuuid=guid)
             for i, (start, end, guid) in enumerate(prepared_gpt(image), 1)]
    guid = parts[1]["partuuid"]
    esp, root = folder / "esp.img", folder / "root.img"
    extract(image, parts[0], esp)
    extract(image, parts[1], root)
    with esp.open("rb") as disk:
        disk.seek(82)
        require(disk.read(8) == b"FAT32   ", "unexpected ESP format")
    check_esp(esp, folder, build / "szpontos-kernel", Path(__file__).resolve().parents[1] / "limine-bin", guid)
    check_ext2(root)
    with root.open("rb") as disk:
        disk.seek(1024 + 104)
        require(uuid.UUID(bytes=disk.read(16)).version == 4, "missing Ext2 UUID")

    def contents(path):
        return run("debugfs", "-R", f"cat {path}", root, stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout

    require(contents("/etc/fstab") == f"PARTUUID={guid} / ext2 rw 0 1\n".encode(), "incorrect installed fstab")
    require(inode(root, "/etc/fstab")[1:5] == ("regular", 0o644, 0, 0), "fstab metadata")
    with tarfile.open(build / "initramfs.tar") as live:
        require((folder / "rescue.tar").read_bytes() == live.extractfile("szpontinstall/initramfs.tar").read(),
                "ESP rescue archive differs from live payload")
        for name in ("bin/init", "bin/sh", "bin/uname", "usr/bin/szpontinstall", "etc/rc", "etc/shadow",
                     "tmp", "home/szpont"):
            info = live.getmember(name)
            actual = inode(root, "/" + name)
            require(actual[2:5] == (info.mode, info.uid, info.gid), f"metadata: {name}")
            if info.isfile():
                data = contents("/" + name)
                require(data == live.extractfile(info).read(), f"installed bytes: {name}")
                if name == "bin/uname":
                    require(b"libc.so\0" in data, "expected dynamic uname")
    for directory, forbidden in (("/", "szpontinstall"), ("/etc", "szpontinstall.manifest")):
        listing = run("debugfs", "-R", f"ls -p {directory}", root, stdout=subprocess.PIPE,
                      stderr=subprocess.PIPE, text=True).stdout
        require("/./" in listing and f"/{forbidden}/" not in listing, f"live-only entry: {forbidden}")
    print("PASS installer GPT, FAT32, Limine, rescue, Ext2, fstab and system metadata", flush=True)
    return parts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path)
    iso = parser.parse_args().iso.resolve(strict=True)
    try:
        code, template = check_tools("uefi")
    except DependencyError as exc:
        parser.exit(1, f"{exc}\n")
    with tempfile.TemporaryDirectory(prefix="installer-uefi-", dir=iso.parent) as tmp:
        folder = Path(tmp)
        image = folder / "installed.img"
        install(iso, image)
        parts = inspect(iso.parent, image, folder)
        boot_check(iso.parent, image, folder, parts, code, template)


if __name__ == "__main__":
    main()
