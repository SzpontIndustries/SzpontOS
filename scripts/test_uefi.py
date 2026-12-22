#!/usr/bin/env python3
"""Validate GPT/FAT/Ext2 images and boot twice from AHCI in OVMF without a CD."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import socket
import stat
import subprocess
import tarfile
import tempfile

from make_initramfs import fix_ownership
from make_system_disk import MAX_FILE, MAX_VOLUME, MIB, ROOT, build_image, run, target_path, verify_gpt
from test_kernel import require
from test_partitions import Guest
from uefi_tools import DependencyError, check_tools


def extract(image, part, output):
    length = (part["end"] - part["start"] + 1) * 512
    with image.open("rb") as source, output.open("xb") as destination:
        source.seek(part["start"] * 512)
        while length:
            data = source.read(min(length, MIB))
            require(data, "short partition read")
            if data.strip(b"\0"):
                destination.write(data)
            else:
                destination.seek(len(data), os.SEEK_CUR)
            length -= len(data)
        destination.truncate()


def inode(image, name):
    text = run("debugfs", "-R", f'stat "{name}"', image, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True).stdout
    match = re.search(r"Inode: (\d+).*?Type: (\S+).*?Mode:\s+0*(\d+).*?User:\s+(\d+)\s+Group:\s+(\d+)", text, re.S)
    require(match, f"missing inode {name}: {text}")
    return int(match[1]), match[2], int(match[3], 8), int(match[4]), int(match[5]), text


def verify_contents(image, folder, rootfs, kernel, limine):
    parts = verify_gpt(image)
    require(len(parts) == 3 and len({part["partuuid"] for part in parts}) == 3, "GPT partition identifiers")
    require(parts[0]["type"] == "c12a7328-f81f-11d2-ba4b-00a0c93ec93b", "ESP partition type")
    files = [folder / "check-esp.img", folder / "check-root.img", folder / "check-home.img"]
    for part, file in zip(parts, files):
        extract(image, part, file)
    run("fsck.fat", "-n", files[0])
    for file in files[1:]:
        run("e2fsck", "-fn", file)
    for path, expected in (("EFI/BOOT/BOOTX64.EFI", limine / "BOOTX64.EFI"), ("boot/szpontos-kernel", kernel)):
        output = folder / Path(path).name
        run("mcopy", "-i", files[0], "::/" + path, output)
        require(hashlib.sha256(output.read_bytes()).digest() == hashlib.sha256(expected.read_bytes()).digest(), f"ESP {path}")
    config = run("mtype", "-i", files[0], "::/boot/limine/limine.conf", stdout=subprocess.PIPE, text=True).stdout
    require(f'root=PARTUUID={parts[1]["partuuid"]}' in config, "Limine root identifier")
    rescue = folder / "rescue.tar"
    run("mcopy", "-i", files[0], "::/boot/initramfs.tar", rescue)
    with tarfile.open(rescue) as archive:
        names = set(archive.getnames())
        require({"bin/init", "bin/sh", "lib/libc.so", "etc/rc"}.issubset(names), "incomplete rescue")
        require("usr/tbin/compattest" not in names, "full rootfs was copied into rescue")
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
    for name, target in (("etc/image-test-symlink", "image-test.txt"), ("etc/image-test-absolute", "/etc/image-test.txt")):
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


class UefiGuest(Guest):
    def __init__(self, build, image, variables, code, cpus, phase, spare=None, fault=None, qmp=None):
        self.log = build / f"uefi-{cpus}cpu-{phase}.log"
        self.output = bytearray()
        self.qmp_path = qmp
        args = ["qemu-system-x86_64", "-M", "q35", "-cpu", "max", "-m", "512M", "-smp", str(cpus),
                "-display", "none", "-serial", "stdio", "-monitor", "none", "-nic", "none", "-no-reboot",
                "-drive", f"if=pflash,format=raw,readonly=on,file={str(code).replace(',', ',,')}",
                "-drive", f"if=pflash,format=raw,file={str(variables).replace(',', ',,')}",
                ]
        if spare:
            args.extend(["-drive", f"if=none,id=spare,format=raw,file={str(spare).replace(',', ',,')},file.locking=on",
                         "-device", "ide-hd,drive=spare,bus=ide.0"])
        if qmp:
            args.extend(["-qmp", f"unix:{qmp},server=on,wait=off"])
        if fault:
            drive = {"driver": "blkdebug", "config": str(fault), "node-name": "system",
                     "image": {"driver": "file", "filename": str(image), "locking": "on"}}
            args.extend(["-blockdev", json.dumps(drive)])
        elif qmp:
            drive = {"driver": "raw", "node-name": "system",
                     "file": {"driver": "file", "node-name": "system-file", "filename": str(image), "locking": "on"}}
            args.extend(["-blockdev", json.dumps(drive)])
        else:
            args.extend(["-drive", f"if=none,id=system,format=raw,file={str(image).replace(',', ',,')},file.locking=on"])
        args.extend(["-device", f"ide-hd,id=uefi-system,drive=system,bus=ide.{1 if spare else 0},bootindex=0,werror=report"])
        metadata = {"revision": subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip(),
                    "qemu": subprocess.check_output(["qemu-system-x86_64", "--version"], text=True).splitlines()[0],
                    "firmware": str(code), "profile": "cli installed", "cpus": cpus, "disk": "AHCI", "command": args}
        self.log.with_suffix(".json").write_text(json.dumps(metadata, indent=2) + "\n")
        self.proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def qmp(self, command, **arguments):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as connection:
            connection.settimeout(10)
            connection.connect(str(self.qmp_path))
            with connection.makefile("rwb", buffering=0) as channel:
                require("QMP" in json.loads(channel.readline()), "missing QMP greeting")
                for request, params in (("qmp_capabilities", {}), (command, arguments)):
                    channel.write((json.dumps({"execute": request, "arguments": params}) + "\n").encode())
                    while True:
                        reply = json.loads(channel.readline())
                        require("error" not in reply, f"QMP {request}: {reply}")
                        if "return" in reply:
                            break
                return reply["return"]

    def flush_errors(self, enabled, release_offset=None):
        """Arm blkdebug after boot, without depending on a count of early flushes."""
        self.qmp("stop")
        try:
            if enabled:
                self.qmp("blockdev-add", driver="blkdebug", **{
                    "node-name": "flush-errors", "image": "system-file",
                    "inject-error": [{"event": "none", "iotype": "flush", "errno": 5},
                                     {"event": "pwritev_zero", "iotype": "flush", "errno": 0}]})
            else:
                # Reopen flushes the old child, so first clear its error rule.
                # Only this host command uses WRITE_ZEROES; guest AHCI writes
                # use ordinary writes. The caller reserves an unused GPT gap.
                require(release_offset is not None, "missing fault-release sector")
                output = self.qmp("human-monitor-command", **{
                    "command-line": f'qemu-io -d uefi-system "write -z -q {release_offset} 512"'})
                require(not output.strip(), f"cannot clear flush fault: {output}")
            self.qmp("blockdev-reopen", options=[{
                "driver": "raw", "node-name": "system", "file": "flush-errors" if enabled else "system-file"}])
            if not enabled:
                self.qmp("blockdev-del", **{"node-name": "flush-errors"})
        finally:
            self.qmp("cont")


def boot_check(build, image, folder, parts, code, template):
    variables = folder / "OVMF_VARS.fd"
    shutil.copyfile(template, variables)
    spare = folder / "spare.img"
    with spare.open("xb") as file:
        file.truncate(8 * MIB)
    for phase, cpus in (("first", 1), ("second", 4)):
        disk = "sda" if phase == "first" else "sdb"
        with UefiGuest(build, image, variables, code, cpus, phase, spare=spare if phase == "second" else None) as guest:
            require("[BOOT] Starting /bin/init" in guest.boot, "disk init did not start")
            mounts = guest.command("mount")
            require(f"/dev/{disk}2 on / type ext2 (rw)" in mounts and f"/dev/{disk}3 on /home type ext2 (rw)" in mounts, mounts)
            refusal = guest.command(f"szpontinstall --prepare-disk --disk /dev/{disk} --confirm-erase /dev/{disk}", status=1)
            require('disk or child partition is mounted' in refusal, refusal)
            require(f'root=PARTUUID={parts[1]["partuuid"]}' in guest.command("cat /proc/cmdline"), "real boot command line")
            require("UEFI-system-image" in guest.command("cat /etc/image-test.txt"), "system partition bytes")
            require("SzpontOS" in guest.command("/bin/uname -s"), "dynamic executable from disk")
            if phase == "first":
                guest.command("echo persistent-etc > /etc/persist.txt")
                guest.command("echo persistent-usr > /usr/persist.txt")
                guest.command("cat /bin/uname > /usr/bin/persistent-uname")
                guest.command("chmod 755 /usr/bin/persistent-uname")
                guest.command("echo persistent-home > /home/szpont/persist.txt")
                guest.command("chmod 640 /etc/persist.txt")
                guest.command("chown 1000:1000 /home/szpont/persist.txt")
            else:
                for path, content in (("etc", "persistent-etc"), ("usr", "persistent-usr"),
                                      ("home/szpont", "persistent-home")):
                    require(content in guest.command(f"cat /{path}/persist.txt").splitlines(), path)
                require("SzpontOS" in guest.command("/usr/bin/persistent-uname -s").splitlines(), "installed program did not persist")
                require("ROOT_FREEZE_PASS" in guest.command("blockcheck freeze"), "root readonly transition")
            guest.proc.stdin.write(b"poweroff\n")
            guest.proc.stdin.flush()
            guest.until(r"System halted|Power down machine", timeout=30)
            guest.proc.wait(timeout=15)
            require(guest.proc.returncode == 0, "UEFI shutdown failed")
        print(f"PASS UEFI AHCI without ISO: {phase} boot, {cpus} CPU", flush=True)
        for part in parts[1:]:
            extracted = folder / f"after-{phase}-{part['number']}.img"
            extract(image, part, extracted)
            with extracted.open("rb") as disk:
                disk.seek(1024 + 58)
                require(disk.read(2) == b"\x01\0", "shutdown left an unclean volume")
            run("e2fsck", "-fn", extracted)
            if part["number"] == 2:
                require(inode(extracted, "/etc/persist.txt")[2] == 0o640, "persistent mode")
                require(inode(extracted, "/usr/bin/persistent-uname")[2] == 0o755, "installed program mode")
                binary = folder / f"persistent-uname-{phase}"
                run("debugfs", "-R", f'dump /usr/bin/persistent-uname "{binary}"', extracted,
                    stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
                require(binary.read_bytes() == (build / "rootfs/bin/uname").read_bytes(), "installed program bytes")
                paths = (("/etc/persist.txt", b"persistent-etc\n"), ("/usr/persist.txt", b"persistent-usr\n"))
            else:
                require(inode(extracted, "/szpont/persist.txt")[3:5] == (1000, 1000), "persistent owner")
                paths = (("/szpont/persist.txt", b"persistent-home\n"),)
            for path, content in paths:
                data = run("debugfs", "-R", f"cat {path}", extracted, stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout
                require(data == content, f"persistent bytes: {path}")


def rescue_checks(build, image, folder, parts, code, template):
    for case in ("missing", "dirty", "bad-init", "bad-library", "segment-error"):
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
            require("SzpontOS UEFI rescue:" in guest.boot, f"no rescue for {case}")
            if case in ("bad-init", "bad-library", "segment-error"):
                require("Disk init failed" in guest.boot and "previous root at /newroot" in guest.boot, "failed to restore rescue root")
            if case == "segment-error":
                require("Short read or I/O error loading PT_LOAD" in guest.boot, "ELF segment read error was ignored")
            mounts = guest.command("mount")
            require("rootfs on / type ramfs" in mounts and "ext2" not in mounts, mounts)
            require("SzpontOS" in guest.command("uname -s"), "rescue shell")
        if before:
            require(hashlib.sha256(candidate.read_bytes()).digest() == before, f"modified {case} system")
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
        require("using rescue" in guest.boot, "flush error did not stop root mount")
        require("ext2" not in guest.command("mount"), "failed root mount was published")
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
            guest.proc.stdin.write(b"poweroff\n")
            guest.proc.stdin.flush()
            output = guest.until(r"Power down machine", timeout=30)
            require("Remounted '/' read-only" in output, "retry did not freeze root")
            guest.proc.wait(timeout=15)
            require(guest.proc.returncode == 0, "shutdown retry failed")
    for part in parts[1:]:
        extracted = folder / f"after-shutdown-retry-{part['number']}.img"
        extract(candidate, part, extracted)
        with extracted.open("rb") as disk:
            disk.seek(1024 + 58)
            require(disk.read(2) == b"\x01\0", "shutdown retry left an unclean volume")
        run("e2fsck", "-fn", extracted)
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
        boot_check(build, image, folder, parts, code, template)
        rescue_checks(build, image, folder, parts, code, template)
        flush_failure(build, image, folder, parts, code, template)
        shutdown_failure(build, image, folder, parts, code, template)


if __name__ == "__main__":
    main()
