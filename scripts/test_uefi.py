#!/usr/bin/env python3
"""Validate GPT/FAT/Ext2 images and boot twice from AHCI in OVMF without a CD."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import tarfile
import tempfile

from make_initramfs import fix_ownership
from make_system_disk import MAX_FILE, MAX_VOLUME, MIB, ROOT, build_image, run, target_path, verify_gpt
from test_kernel import require
from disk_test import UefiGuest, boot_check, check_esp, check_ext2, extract, inode
from uefi_tools import DependencyError, check_tools


def verify_contents(image, folder, rootfs, kernel, limine):
    parts = verify_gpt(image)
    require(len(parts) == 3 and len({part["partuuid"] for part in parts}) == 3, "GPT partition identifiers")
    require(parts[0]["type"] == "c12a7328-f81f-11d2-ba4b-00a0c93ec93b", "ESP partition type")
    files = [folder / "check-esp.img", folder / "check-root.img", folder / "check-home.img"]
    for part, file in zip(parts, files):
        extract(image, part, file)
    check_esp(files[0], folder, kernel, limine, parts[1]["partuuid"])
    for file in files[1:]:
        check_ext2(file)
    with tarfile.open(folder / "metadata.tar", "w") as metadata:
        for name in ("bin/init", "bin/sh", "etc/shadow", "tmp", "home/szpont", "home/user/welcome.txt",
                     "etc/image-test.txt", "etc/image-test-hardlink", "etc/image-test-symlink", "etc/image-test-absolute"):
            info = fix_ownership(metadata.gettarinfo(rootfs / name, arcname=name))
            actual = inode(files[1], "/" + name)
            require(actual[2:5] == (stat.S_IMODE(info.mode), info.uid, info.gid), f"metadata {name}: {actual[2:5]}")
            if name.startswith("etc/image-test-") and not stat.S_ISLNK((rootfs / name).lstat().st_mode):
                text = run("debugfs", "-R", f"cat /{name}", files[1], stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout
                require(text == b"UEFI-system-image\n", f"bytes {name}")
    require(inode(files[1], "/etc/image-test.txt")[0] == inode(files[1], "/etc/image-test-hardlink")[0], "hardlink inode")
    for name, target in (("etc/image-test-symlink", "image-test.txt"), ("etc/image-test-absolute", "/etc/image-test.txt"),
                         ("lib/libm.so", "/lib/real-libm.so")):
        require(f'Fast link dest: "{target}"' in inode(files[1], "/" + name)[5], "symlink target")
    require(inode(files[2], "/szpont")[3:5] == (1000, 1000), "home ownership")
    fstab = run("debugfs", "-R", "cat /etc/fstab", files[1], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True).stdout
    require(f'PARTUUID={parts[1]["partuuid"]} / ext2 rw' in fstab and
            f'PARTUUID={parts[2]["partuuid"]} /home ext2 rw' in fstab, "fstab identifiers")
    # Validate the dynamic executable and libraries actually copied into Ext2.
    dumped = folder / "dumped-init"
    run("debugfs", "-R", f'dump /bin/init "{dumped}"', files[1], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    require(dumped.read_bytes() == (rootfs / "bin/init").read_bytes(), "Ext2 executable bytes")
    print("PASS GPT/FAT/Ext2 contents, ownership, permissions, links, ELF and identifiers", flush=True)
    return parts, files


DIRECTORY_CASES = {
    "mount-symlink": ("/run", "newroot"),
    "rescue-symlink": ("/rescue", "newroot"),
    "dangling-symlink": ("/proc", "absent-target"),
    "regular-file": ("/sys", None),
}


def replace_boot_directory(root, path, target):
    if target == "newroot":
        require(inode(root, "/newroot")[1] == "directory", "missing symlink destination")
    replacement = f"symlink {path} {target}" if target else f"write /dev/null {path}"
    for command in (f"rmdir {path}", replacement):
        run("debugfs", "-w", "-R", command, root, timeout=30)
    # debugfs can return success even when the command failed.
    actual = inode(root, path)
    if target:
        require(actual[1] == "symlink" and f'Fast link dest: "{target}"' in actual[5], path)
    else:
        require(actual[1] == "regular", path)
    check_ext2(root)


INIT_CASES = ("init-symlink", "bin-symlink", "empty-init", "nonexec-init")


def invalidate_init(root, case):
    original = inode(root, "/bin/init")
    executable = "/bin/init"
    if case in ("init-symlink", "bin-symlink"):
        path, saved = ("/bin/init", "/bin/real-init") if case == "init-symlink" else ("/bin", "/real-bin")
        target = Path(saved).name
        # Rename within the same parent without changing the inode's link count.
        commands = (f"ln {path} {saved}", f"unlink {path}", f"symlink {path} {target}")
        executable = saved if case == "init-symlink" else saved + "/init"
    elif case == "empty-init":
        commands = ("rm /bin/init", "write /dev/null /bin/init", "set_inode_field /bin/init mode 0100755")
    else:
        commands = ("set_inode_field /bin/init mode 0100644",)
    for command in commands:
        run("debugfs", "-w", "-R", command, root, timeout=30)
    actual = inode(root, executable)
    size = re.search(r"\bSize:\s+(\d+)", actual[5])
    require(actual[1] == "regular" and size and (int(size[1]) == 0) == (case == "empty-init"), case)
    require(bool(actual[2] & 0o111) == (case != "nonexec-init"), case)
    if case in ("init-symlink", "bin-symlink"):
        link = inode(root, path)
        require(link[1] == "symlink" and f'Fast link dest: "{target}"' in link[5], case)
        require(actual[0] == original[0], f"lost original init in {case}")
        if case == "bin-symlink":
            require(inode(root, saved)[1] == "directory", saved)
    check_ext2(root)


LIBRARY_CASES = {
    "missing-library": ("/lib/libc.so", "absent/libc.so"),
    "rescue-only-library": ("/lib/libm.so", "/lib/real-libm.so"),
    "library-cycle": ("/lib/libc.so", "cycle"),
    "library-escape": ("/lib/libm.so", "../../lib/real-libm.so"),
    "empty-library": ("/lib/libc.so", "empty"),
    "library-directory": ("/lib/libm.so", "/etc"),
    "long-library": ("/lib/libm.so", "/" * 256 + "lib/real-libm.so"),
    "library-16-links": ("/lib/libm.so", "../alias/step0"),
    "library-17-links": ("/lib/libm.so", "../alias/step0"),
}


def mutate_library(root, case):
    path, target = LIBRARY_CASES[case]
    commands = [f"rm {path}", f"symlink {path} {target}"]
    if case == "rescue-only-library":
        # Keep the absolute link intact; only the rescue tar retains its target.
        commands = [f"rm {target}"]
    elif case == "library-cycle":
        commands.append("symlink /lib/cycle libc.so")
    elif case == "empty-library":
        commands.append("write /dev/null /lib/empty")
    elif case in ("library-16-links", "library-17-links"):
        # Count the directory link as well as the initial and step links.
        last = 13 if case == "library-16-links" else 14
        commands.append("symlink /alias /lib")
        commands.extend(f"symlink /lib/step{i} step{i+1}" for i in range(last))
        commands.append(f"symlink /lib/step{last} real-libm.so")
    for command in commands:
        run("debugfs", "-w", "-R", command, root, timeout=30)
        if command.startswith("symlink "):
            _, link, dest = command.split()
            info = inode(root, link)
            require(info[1] == "symlink" and re.search(rf"\bSize:\s+{len(dest)}\b", info[5]), command)
            if len(dest) < 60:
                require(f'Fast link dest: "{dest}"' in info[5], command)
    if case == "rescue-only-library":
        require(f'Fast link dest: "{target}"' in inode(root, path)[5], case)
        result = run("debugfs", "-R", f"stat {target}", root, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        require(b"File not found" in result.stderr, case)
    elif case == "empty-library":
        require(re.search(r"\bSize:\s+0\b", inode(root, "/lib/empty")[5]), case)
    check_ext2(root)


def check_rescue_shell(guest):
    require("SzpontOS UEFI rescue:" in guest.boot, str(guest.log))
    mounts = guest.command("mount")
    require("rootfs on / type ramfs" in mounts and "ext2" not in mounts, mounts)
    require("SzpontOS" in guest.command("uname -s"), "rescue shell")
    return mounts


def check_root_failure(guest, guid, mount_error=None):
    missing = f"[BOOT] Root device for PARTUUID={guid} not found; using rescue"
    if mount_error is None:
        require(missing in guest.boot and "Cannot mount" not in guest.boot, str(guest.log))
    else:
        expected = f"[BOOT] Cannot mount /dev/sda2 on /newroot for PARTUUID={guid} ({mount_error}); using rescue"
        require(guest.boot.count(expected) == 1 and missing not in guest.boot, str(guest.log))
    require("Cannot enumerate /sys/class/block" not in guest.boot and
            "Starting /bin/init from" not in guest.boot, str(guest.log))


def boot_mutation_checks(build, image, folder, parts, code, template):
    for case in ("missing", "dirty", "bad-init", "bad-library", "segment-error", *DIRECTORY_CASES, *INIT_CASES,
                 *LIBRARY_CASES):
        candidate = folder / f"{case}.img"
        shutil.copyfile(image, candidate)
        root = folder / f"{case}-root.img"
        extract(candidate, parts[1], root)
        fault = None
        if case == "missing":
            run("sgdisk", "--delete=2", candidate, stdout=subprocess.DEVNULL)
        else:
            if case == "dirty":
                with root.open("r+b") as file:
                    file.seek(1024 + 58)
                    file.write(b"\0\0")
            elif case in DIRECTORY_CASES:
                replace_boot_directory(root, *DIRECTORY_CASES[case])
            elif case in INIT_CASES:
                invalidate_init(root, case)
            elif case in LIBRARY_CASES:
                mutate_library(root, case)
            elif case == "segment-error":
                blocks = run("debugfs", "-R", "blocks /bin/init", root, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True).stdout
                block = int(blocks.split()[1])
                fault = folder / "read-error.conf"
                sector = parts[1]["start"] + block * 8
                fault.write_text('[inject-error]\nevent = "none"\niotype = "read"\nerrno = "5"\nonce = "on"\n'
                                 f'sector = "{sector}"\n')
            else:
                path = "/bin/init" if case == "bad-init" else "/lib/libc.so"
                # Keep inode size and metadata valid while breaking ELF magic.
                blocks = run("debugfs", "-R", f"blocks {path}", root, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True).stdout
                block = int(blocks.split()[0])
                with root.open("r+b") as file:
                    file.seek(block * 4096)
                    file.write(b"BAD!")
            with candidate.open("r+b") as disk, root.open("rb") as source:
                disk.seek(parts[1]["start"] * 512)
                shutil.copyfileobj(source, disk)
        before = hashlib.sha256(candidate.read_bytes()).digest() if case in ("missing", "dirty") else None
        variables = folder / f"vars-{case}.fd"
        shutil.copyfile(template, variables)
        with UefiGuest(build, candidate, variables, code, 4, case, fault=fault) as guest:
            if case == "library-16-links":
                require("Starting /bin/init from" in guest.boot, str(guest.log))
                require("/dev/sda2 on / type ext2 (rw)" in guest.command("mount"), case)
                require("SzpontOS" in guest.command("uname -s"), case)
                guest.poweroff()
                print(f"PASS boot with {case}", flush=True)
                continue
            mounts = check_rescue_shell(guest)
            if case == "missing":
                check_root_failure(guest, parts[1]["partuuid"])
            elif case == "dirty":
                check_root_failure(guest, parts[1]["partuuid"], "Read-only file system")
            if case in ("bad-init", "bad-library", "segment-error"):
                require("Starting /bin/init from" in guest.boot and "Disk init failed" in guest.boot and
                        "previous root at /newroot" in guest.boot, "failed to restore rescue root")
            if case == "segment-error":
                require("Short read or I/O error loading PT_LOAD" in guest.boot, "ELF segment read error was ignored")
            if case in DIRECTORY_CASES or case in INIT_CASES or case in LIBRARY_CASES:
                reason = "executable /bin/init" if case in INIT_CASES else "mount directories"
                if case in LIBRARY_CASES:
                    reason = f"library {LIBRARY_CASES[case][0]}"
                require(f"[BOOT] Missing or invalid {reason}; using rescue" in guest.boot and
                        "Starting /bin/init from" not in guest.boot and
                        "Cannot unmount rejected root" not in guest.boot, str(guest.log))
                for path in ("/dev", "/proc", "/sys"):
                    require(f" on {path} type " in mounts, mounts)
                guest.command("cat /dev/null")
                guid = parts[1]["partuuid"]
                require(f"root=PARTUUID={guid}" in guest.command("cat /proc/cmdline"), case)
                require(guid in guest.command("cat /sys/class/block/sda2/partuuid").lower(), case)
        if before:
            require(hashlib.sha256(candidate.read_bytes()).digest() == before, f"modified {case} system")
        candidate.unlink()
        root.unlink()
        print(f"PASS rescue after {case}", flush=True)


def flush_failure(build, image, folder, parts, code, template):
    fault = folder / "flush.conf"
    fault.write_text('[inject-error]\nevent = "none"\niotype = "flush"\nerrno = "5"\nonce = "on"\n')
    variables = folder / "vars-flush.fd"
    shutil.copyfile(template, variables)
    # The first flush follows mounting rw. Refuse the switch and retain rescue.
    candidate = folder / "flush-error.img"
    shutil.copyfile(image, candidate)
    with UefiGuest(build, candidate, variables, code, 4, "flush-error", fault=fault) as guest:
        check_root_failure(guest, parts[1]["partuuid"], "Input/output error")
        check_rescue_shell(guest)
    print("PASS root mount flush error returns to rescue", flush=True)


def shutdown_failure(build, image, folder, parts, code, template):
    candidate = folder / "shutdown-error.img"
    shutil.copyfile(image, candidate)
    variables = folder / "vars-shutdown.fd"
    shutil.copyfile(template, variables)
    gap = (parts[-1]["end"] + 1) * 512
    require(gap + 512 <= candidate.stat().st_size - 33 * 512, "missing unused GPT alignment gap")
    with candidate.open("rb") as disk:
        disk.seek(gap)
        require(disk.read(512) == bytes(512), "fault-release sector contains data")
    # Keep the QMP socket path short even when the checkout is deeply nested.
    with tempfile.TemporaryDirectory(prefix="szuefi-") as tmp:
        with UefiGuest(build, candidate, variables, code, 4, "shutdown-error", qmp=Path(tmp) / "qmp") as guest:
            require("[BOOT] Starting /bin/init" in guest.boot, "disk init did not start")
            guest.command("umount /home")
            guest.flush_errors(True)
            guest.command("echo flush-retry > /etc/flush-retry.txt")
            guest.proc.stdin.write(b"poweroff\n")
            guest.proc.stdin.flush()
            output = guest.until(r"Type 'help'[\s\S]*?[#$] ", timeout=30)
            require("Root flush failed; shutdown cancelled" in output, "shutdown ignored the root flush error")
            require("Power down machine" not in output, "hardware shutdown continued after flush error")
            require("/dev/sda2 on / type ext2 (rw)" in guest.command("mount"), "failed remount became readonly")
            with candidate.open("rb") as disk:
                disk.seek(parts[1]["start"] * 512 + 1024 + 58)
                require(disk.read(2) == b"\0\0", "failed flush marked root clean")
            require("flush-retry" in guest.command("cat /etc/flush-retry.txt"), "lost bytes after failed flush")
            guest.flush_errors(False, gap)
            output = guest.poweroff()
            require("Power down machine" in output and "Remounted '/' read-only" in output, "retry did not freeze root")
    for part in parts[1:]:
        extracted = folder / f"after-shutdown-retry-{part['number']}.img"
        extract(candidate, part, extracted)
        check_ext2(extracted)
        if part["number"] == 2:
            data = run("debugfs", "-R", "cat /etc/flush-retry.txt", extracted,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout
            require(data == b"flush-retry\n", "shutdown retry did not preserve file bytes")
    print("PASS root flush failure cancels shutdown; retry flushes and powers off cleanly", flush=True)


def rejection_checks(root, kernel, limine, folder):
    kwargs = dict(profile="cli", root_mib=64, esp_mib=64)
    def reject(name, **overrides):
        output = folder / f"reject-{name}.img"
        options = {**kwargs, **overrides}
        try:
            build_image(root, kernel, limine, output, **options)
        except (ValueError, RuntimeError):
            require(not output.exists(), f"published invalid {name} image")
        else:
            raise RuntimeError(f"accepted invalid {name} input")
    reject("volume-limit", root_mib=MAX_VOLUME // MIB + 1)
    reject("invalid-home", home_mib=-1)
    reject("small-esp", esp_mib=16)
    huge = root / "etc/too-large"
    with huge.open("xb") as file:
        file.truncate(MAX_FILE + 1)
    reject("file-limit")
    huge.unlink()
    library = target_path(root, "lib/libc.so")
    saved = library.with_name("libc.saved")
    library.rename(saved)
    reject("missing-library")
    saved.rename(library)
    # All required files exist, but a binary still has an unresolved dependency.
    binary = root / "bin/uname"
    original = binary.read_bytes()
    require(b"libc.so\0" in original, "dependency test requires a dynamic uname")
    binary.write_bytes(original.replace(b"libc.so\0", b"lost.so\0"))
    reject("unresolved-dependency")
    binary.write_bytes(original)
    output = folder / "existing.img"
    output.write_bytes(b"preserve-user-data")
    try:
        build_image(root, kernel, limine, output, **kwargs)
    except FileExistsError:
        require(output.read_bytes() == b"preserve-user-data", "existing image replaced")
    else:
        raise RuntimeError("replaced existing image")
    print("PASS reject unsupported volumes/files, missing libraries and existing output", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="CLI build directory containing rootfs and szpontos-kernel")
    args = parser.parse_args()
    try:
        code, template = check_tools("uefi")
    except DependencyError as exc:
        parser.exit(1, f"{exc}\n")
    build = args.build.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="uefi-test-", dir=build) as tmp:
        folder = Path(tmp)
        root = folder / "rootfs"
        shutil.copytree(build / "rootfs", root, symlinks=True)
        (root / "etc/image-test.txt").write_text("UEFI-system-image\n")
        (root / "etc/image-test.txt").chmod(0o640)
        os.link(root / "etc/image-test.txt", root / "etc/image-test-hardlink")
        (root / "etc/image-test-symlink").symlink_to("image-test.txt")
        (root / "etc/image-test-absolute").symlink_to("/etc/image-test.txt")
        # Required shared libraries can also use absolute guest symlinks.
        (root / "lib/libm.so").rename(root / "lib/real-libm.so")
        (root / "lib/libm.so").symlink_to("/lib/real-libm.so")
        kernel, limine = build / "szpontos-kernel", ROOT / "limine-bin"
        rejection_checks(root, kernel, limine, folder)
        image = folder / "system.img"
        build_image(root, kernel, limine, image, profile="cli", root_mib=64, esp_mib=64, home_mib=32)
        parts, _ = verify_contents(image, folder, root, kernel, limine)
        with tarfile.open(folder / "rescue.tar") as rescue:
            require(rescue.getmember("lib/real-libm.so").size > 0, "missing rescue-only library fixture")
        boot_check(build, image, folder, parts, code, template)
        boot_mutation_checks(build, image, folder, parts, code, template)
        flush_failure(build, image, folder, parts, code, template)
        shutdown_failure(build, image, folder, parts, code, template)


if __name__ == "__main__":
    main()
