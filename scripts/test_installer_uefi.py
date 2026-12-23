#!/usr/bin/env python3
"""Qualify CLI ISO installation, cold boots and destructive failure boundaries."""
import argparse
import hashlib
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tarfile
import tempfile
import uuid

from disk_test import (INSTALL_RANGES, MIB, Guest, UefiGuest, boot_check, check_esp, check_ext2, extract,
                       inode, prepared_gpt, run)
from test_kernel import require
from uefi_tools import DependencyError, check_tools


INSTALL = "/usr/bin/szpontinstall --install --disk /dev/sda --confirm-erase /dev/sda"
MARKER = "/etc/szpontinstall.commit"
CHECKPOINT = "SZPONTINSTALL_TEST: VERIFIED_UNMOUNTED_BEFORE_COMMIT"
PREFIX = b"SZPONTINSTALL 1\nPARTUUID="
SIZE = 8706 * MIB
CLUSTER = 4096
SYSTEM_STAGES = ("Verifying live system files", "GPT: writing", "FAT32: formatting", "Ext2: formatting",
                 "ESP: installing", "Root: /dev/", "Deploying ", "Copied:", "Verified:")
COMMIT_STAGES = ("Writing installation commit", "Verifying installation commit", "Installation complete.")
STAGES = SYSTEM_STAGES + COMMIT_STAGES


def blank(image, size=SIZE):
    with image.open("xb") as disk:
        disk.truncate(size)


def check_stages(output, expected):
    require(all(stage in output for stage in expected) and sorted(expected, key=output.index) == list(expected), output)


def install(iso, image):
    blank(image)
    with Guest(iso, "installer-uefi", [image], 512) as guest:
        output = guest.command(INSTALL, timeout=300)
        check_stages(output, STAGES)
        require("Installation complete. UEFI boot files and Ext2 system verified." in output, output)
        guest.poweroff()
    print("PASS CLI ISO installation and poweroff", flush=True)


def partitions(image):
    # Validate both GPT copies against the installer geometry before using any offsets.
    return [dict(number=i, start=start, end=end - 1, partuuid=guid)
            for i, (start, end, guid) in enumerate(prepared_gpt(image), 1)]


def check_missing_commit(root):
    listing = run("debugfs", "-R", "ls -p /etc", root, stdout=subprocess.PIPE, text=True, timeout=30).stdout
    require("/fstab/" in listing and f"/{Path(MARKER).name}/" not in listing, listing)


def inspect(build, image, folder, *, committed=True):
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
    if committed:
        require(contents(MARKER) == PREFIX + guid.encode() + b"\n", "incorrect installation commit")
        require(inode(root, MARKER)[1:5] == ("regular", 0o644, 0, 0), "commit metadata")
    else:
        check_missing_commit(root)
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


def mutate_commit(root, case, guid):
    mode, uid, gid = 0o644, 0, 0
    if case == "missing":
        command = f"rm {MARKER}"
    elif case == "partuuid":
        # Change just the first hex digit, preserving UUID version and variant.
        guid = ("1" if guid[0] == "0" else "0") + guid[1:]
        command = f"zap_block -f {MARKER} -o {len(PREFIX)} -l 1 -p {ord(guid[0])} 0"
    else:
        mode, uid, gid = {"uid": (0o644, 1000, 0), "gid": (0o644, 0, 1000),
                          "mode": (0o600, 0, 0)}[case]
        value = {"mode": f"0{0o100000 | mode:o}", "uid": uid, "gid": gid}[case]
        command = f"set_inode_field {MARKER} {case} {value}"
    run("debugfs", "-w", "-R", command, root, timeout=30)
    check_ext2(root)
    # debugfs may report command errors with exit status zero. Read back independently.
    if case == "missing":
        check_missing_commit(root)
    else:
        require(inode(root, MARKER)[1:5] == ("regular", mode, uid, gid), f"{case}: commit metadata")
        data = run("debugfs", "-R", f"cat {MARKER}", root, stdout=subprocess.PIPE, timeout=30).stdout
        require(data == PREFIX + guid.encode() + b"\n", f"{case}: commit contents {data!r}")


def commit_variant(image, candidate, parts, case):
    if case == "valid":
        run("cp", "--sparse=always", image, candidate, timeout=120)
        return
    part = parts[1]
    root = candidate.parent / "root.img"
    run("cp", "--sparse=always", image.parent / "root.img", root, timeout=120)
    mutate_commit(root, case, part["partuuid"])
    # Assemble a fresh sparse disk, including both original GPT copies and ESP.
    start, end = part["start"] * 512, (part["end"] + 1) * 512
    require(root.stat().st_size == end - start, "unexpected Ext2 size")
    for source, skip, seek, count in ((image, 0, 0, start), (root, 0, start, end - start),
                                      (image, end, end, SIZE - end)):
        run("dd", f"if={source}", f"of={candidate}", "bs=1M", f"skip={skip}B", f"seek={seek}B",
            f"count={count}B", "conv=sparse,notrunc", "status=none", timeout=120)
    require(partitions(candidate) == parts, f"{case}: changed GPT")


def check_commit_rescue(guest, guid):
    reason = f"[BOOT] Missing or invalid {MARKER} for PARTUUID={guid}; using rescue"
    require(reason in guest.boot and "SzpontOS UEFI rescue:" in guest.boot, f"expected {reason}: {guest.log}")
    require("[BOOT] Starting /bin/init from" not in guest.boot and
            "Cannot unmount rejected root" not in guest.boot, str(guest.log))
    mounts = guest.command("mount")
    require("rootfs on / type ramfs" in mounts and "ext2" not in mounts, mounts)
    require("SzpontOS" in guest.command("uname -s").splitlines(), f"rescue shell: {guest.log}")


def interruption(iso, image, folder, code, template):
    blank(image)
    with Guest(iso, "installer-interruption", [image], 512) as guest:
        output = guest.interrupt_at(INSTALL, CHECKPOINT, timeout=300)
        check_stages(output, (*SYSTEM_STAGES, CHECKPOINT))
        require(not any(stage in output for stage in COMMIT_STAGES), output)
    parts = inspect(iso.parent, image, folder, committed=False)
    variables = folder / "vars.fd"
    shutil.copyfile(template, variables)
    with UefiGuest(iso.parent, image, variables, code, 4, "installer-interruption") as guest:
        check_commit_rescue(guest, parts[1]["partuuid"])
    print("PASS interrupted installation before commit and UEFI rescue without ISO", flush=True)


def commit_rescue(build, image, folder, parts, code, template):
    guid = parts[1]["partuuid"]
    for case in ("valid", "missing", "uid", "gid", "mode", "partuuid"):
        with tempfile.TemporaryDirectory(prefix=f"{case}-", dir=folder) as tmp:
            candidate = Path(tmp) / "disk.img"
            variables = Path(tmp) / "vars.fd"
            shutil.copyfile(template, variables)
            commit_variant(image, candidate, parts, case)
            with UefiGuest(build, candidate, variables, code, 4, f"installer-commit-{case}") as guest:
                if case == "valid":
                    mounts = guest.command("mount")
                    require("[BOOT] Starting /bin/init from /dev/sda2 as PID 1" in guest.boot, str(guest.log))
                    require("/dev/sda2 on / type ext2 (rw)" in mounts, mounts)
                    cmdline = guest.command("cat /proc/cmdline")
                    require(f"root=PARTUUID={guid} rootfstype=ext2 rw szpontinstall.require_commit" in cmdline, cmdline)
                    guest.poweroff()
                else:
                    check_commit_rescue(guest, guid)
            print(f"PASS UEFI installation commit: {case}", flush=True)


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
    scenario = parser.add_mutually_exclusive_group()
    scenario.add_argument("--failures", action="store_true", help="exercise refusal and injected write failures")
    scenario.add_argument("--commit-rescue", action="store_true", help="boot valid and rejected installation commits")
    scenario.add_argument("--interruption", action="store_true", help="kill QEMU after verification, before commit")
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
        if args.interruption:
            return interruption(iso, image, folder, *firmware)
        install(iso, image)
        parts = inspect(iso.parent, image, folder)
        if args.commit_rescue:
            return commit_rescue(iso.parent, image, folder, parts, *firmware)
        boot_check(iso.parent, image, folder, parts, *firmware)


if __name__ == "__main__":
    main()
