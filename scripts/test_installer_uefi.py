#!/usr/bin/env python3
"""Qualify CLI ISO installation, cold boots and destructive failure boundaries."""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import tarfile
import tempfile
import uuid

from disk_test import (INSTALL_RANGES, MIB, Guest, boot_check, check_esp, check_ext2, extract,
                       inode, prepared_gpt, run)
from test_kernel import require
from uefi_tools import DependencyError, check_tools


INSTALL = "/usr/bin/szpontinstall --install --disk /dev/sda --confirm-erase /dev/sda"
SIZE = 8706 * MIB
CLUSTER = 4096
STAGES = ("Verifying live system files", "GPT: writing", "FAT32: formatting", "Ext2: formatting",
          "ESP: installing", "Root: /dev/", "Deploying ", "Copied:", "Verified:", "Writing installation commit",
          "Verifying installation commit", "Installation complete.")


def blank(image, size=SIZE):
    with image.open("xb") as disk:
        disk.truncate(size)


def install(iso, image):
    blank(image)
    with Guest(iso, "installer-uefi", [image], 512) as guest:
        output = guest.command(INSTALL, timeout=300)
        require(all(stage in output for stage in STAGES) and sorted(STAGES, key=output.index) == list(STAGES), output)
        require("Installation complete. UEFI boot files and Ext2 system verified." in output, output)
        guest.poweroff()
    print("PASS CLI ISO installation and poweroff", flush=True)


def partitions(image):
    # Validate both GPT copies against the installer geometry before using any offsets.
    return [dict(number=i, start=start, end=end - 1, partuuid=guid)
            for i, (start, end, guid) in enumerate(prepared_gpt(image), 1)]


def inspect(build, image, folder):
    parts = partitions(image)
    guid = parts[1]["partuuid"]
    esp, root = folder / "esp.img", folder / "root.img"
    extract(image, parts[0], esp)
    extract(image, parts[1], root)
    with esp.open("rb") as disk:
        disk.seek(82)
        require(disk.read(8) == b"FAT32   ", "unexpected ESP format")
    check_esp(esp, folder, build / "szpontos-kernel", Path(__file__).resolve().parents[1] / "limine-bin", guid)
    config = run("mtype", "-i", esp, "::/boot/limine/limine.conf", stdout=subprocess.PIPE, text=True).stdout
    require(re.findall(r"^ +cmdline: (.*)$", config, re.M) == [
        f"root=PARTUUID={guid} rootfstype=ext2 rw szpontinstall.require_commit", "rescue"], "Limine commit policy")
    check_ext2(root)
    with root.open("rb") as disk:
        disk.seek(1024 + 104)
        require(uuid.UUID(bytes=disk.read(16)).version == 4, "missing Ext2 UUID")

    def contents(path):
        return run("debugfs", "-R", f"cat {path}", root, stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout

    require(contents("/etc/fstab") == f"PARTUUID={guid} / ext2 rw 0 1\n".encode(), "incorrect installed fstab")
    require(inode(root, "/etc/fstab")[1:5] == ("regular", 0o644, 0, 0), "fstab metadata")
    marker = "/etc/szpontinstall.commit"
    require(contents(marker) == f"SZPONTINSTALL 1\nPARTUUID={guid}\n".encode(), "incorrect installation commit")
    require(inode(root, marker)[1:5] == ("regular", 0o644, 0, 0), "commit metadata")
    with tarfile.open(build / "initramfs.tar") as live:
        require((folder / "rescue.tar").read_bytes() == live.extractfile("szpontinstall/initramfs.tar").read(),
                "ESP rescue archive differs from live payload")
        for name in ("bin/init", "bin/sh", "bin/uname", "usr/bin/szpontinstall", "etc/rc", "etc/shadow",
                     "tmp", "home/szpont", "run", "rescue", "newroot"):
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


def esp_fault_lba():
    # install_fat32_geometry: two FATs, 32 reserved sectors, 4-byte entries.
    start, end = INSTALL_RANGES[0]
    spc = CLUSTER // 512
    divisor = spc * (512 // 4) + 2
    fat = (end - start - 32 + 2 * spc + divisor - 1) // divisor
    # Format ends after cluster 2. Directories occupy 2..6; fail the second
    # cluster of BOOTX64.EFI so the first proves streaming actually started.
    return start + 32 + 2 * fat + (8 - 2) * spc


def check_esp_failure(image, folder):
    parts = partitions(image)
    esp, root = folder / "esp.img", folder / "root.img"
    extract(image, parts[0], esp)
    run("fsck.fat", "-n", esp, timeout=30)
    with esp.open("rb") as disk, tarfile.open(folder.parent / "initramfs.tar") as live:
        bpb = disk.read(512)
        sector, spc, reserved, copies = struct.unpack_from("<HBHB", bpb, 11)
        fat, = struct.unpack_from("<I", bpb, 36)
        require((sector, spc, reserved, copies, bpb[82:90]) == (512, 8, 32, 2, b"FAT32   "), "ESP BPB")
        data = reserved + copies * fat
        require(parts[0]["start"] + data + 6 * spc == esp_fault_lba(), "ESP fault outside cluster 8")
        disk.seek(data * sector)
        require(disk.read(5 * CLUSTER) == bytes(5 * CLUSTER), "ESP directories published")
        loader = live.extractfile("szpontinstall/BOOTX64.EFI")
        require(disk.read(CLUSTER) == loader.read(CLUSTER), "missing first EFI cluster")
        require(any(loader.read(CLUSTER)) and disk.read(CLUSTER) == bytes(CLUSTER), "EFI fault cluster")
    extract(image, parts[1], root)
    check_ext2(root)
    listing = run("debugfs", "-R", "ls -p /", root, text=True, stdout=subprocess.PIPE, timeout=30).stdout
    require(re.findall(r"^/\d+/\d+/\d+/\d+/([^/]+)/", listing, re.M) == [".", ".."], listing)


def fingerprint(image):
    with image.open("rb") as disk:
        return hashlib.file_digest(disk, "sha256").digest()


def failures(iso, folder):
    neighbor = folder / "neighbor.img"
    blank(neighbor, 32 * MIB)
    with neighbor.open("r+b") as disk:
        disk.seek(MIB)
        disk.write(b"adjacent AHCI disk")
    untouched = fingerprint(neighbor)
    aborted = "installation aborted; disk was not modified"
    incomplete = "installation incomplete; disk may have been modified"
    cases = (
        ("partitioned", None, (), "existing partition nodes; deployment requires a fresh disk"),
        ("gpt", 1, STAGES[:2], "possible partial GPT write; no rollback", "primary GPT header write failed"),
        ("esp", esp_fault_lba(), STAGES[:5], "GPT written; filesystems may be partially modified",
         "ESP: boot file or metadata write failed"),
    )
    for name, fault, stages, *errors in cases:
        image = folder / f"target-{name}.img"
        blank(image)
        if fault is None:
            run("sfdisk", "--quiet", image, input="label: gpt\nstart=2048, size=16384\n", text=True, timeout=30)
            before = fingerprint(image)
        with Guest(iso, f"installer-{name}", [image, neighbor], 512, fail_write_lba=fault) as guest:
            output = guest.command(INSTALL, status=1, timeout=300)
            guest.poweroff()
        require(fingerprint(neighbor) == untouched, f"{name}: modified /dev/sdb")
        require(image.stat().st_size == SIZE, f"{name}: target size changed")
        markers = (*STAGES, *errors, aborted, incomplete)
        observed = re.findall("|".join(map(re.escape, markers)), output)
        require(observed == [*stages, *errors, aborted if fault is None else incomplete], output)
        if fault is None:
            require(fingerprint(image) == before, "refusal modified target")
        elif name == "gpt":
            prepared_gpt(image, failed_primary_header=True)
            with image.open("rb") as disk:
                zero = bytes(MIB)
                for start, end in INSTALL_RANGES:
                    disk.seek(start * 512)
                    for offset in range(start * 512, end * 512, MIB):
                        require(disk.read(MIB) == zero, f"GPT failure modified byte range at {offset}")
        else:
            check_esp_failure(image, folder)
        print(f"PASS --install {name}: exit 1, stage boundary, offline state and neighbor", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path)
    parser.add_argument("--failures", action="store_true", help="exercise refusal and injected write failures")
    args = parser.parse_args()
    iso = args.iso.resolve(strict=True)
    try:
        firmware = check_tools("partitions" if args.failures else "uefi")
    except DependencyError as exc:
        parser.exit(1, f"{exc}\n")
    with tempfile.TemporaryDirectory(prefix="installer-uefi-", dir=iso.parent) as tmp:
        folder = Path(tmp)
        if args.failures:
            return failures(iso, folder)
        image = folder / "installed.img"
        install(iso, image)
        parts = inspect(iso.parent, image, folder)
        boot_check(iso.parent, image, folder, parts, *firmware)


if __name__ == "__main__":
    main()
