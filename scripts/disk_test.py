"""Shared serial QEMU guests, offline disk inspection and cold-boot checks."""
import json
from functools import partial
import os
from pathlib import Path
import re
import select
import selectors
import shlex
import signal
import shutil
import socket
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import uuid
import zlib

import uefi_tools
from image_integrity import MIB, checked_image_session, fingerprint, image_baseline, outside_partition_ranges

METADATA_TIMEOUT = 15
DEBUGFS_STDERR_LIMIT = 4096
DEBUGFS_STAT_LIMIT = 4 * MIB  # stat includes the block map, even for large binaries.
FAT_CHECK_TIMEOUT = 60
EXT2_CHECK_TIMEOUT = 120
IMAGE_COPY_TIMEOUT = 120
INSTALL_RANGES = [(2048, 513 * 2048), (513 * 2048, 8705 * 2048)]
RESCUE_HELP = """SzpontOS UEFI rescue: the rescue environment is active.
For the cause, see the earlier [BOOT] message from PID 1.
In rescue, check boot options, devices and current mounts:
  cat /proc/cmdline
  ls /dev
  mount
For disk inspection, boot the original ISO and run:
  szpontinstall --list
Replace /dev/sdX with the correct disk from that list:
  szpontinstall --inspect --disk /dev/sdX"""


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def check_cli_marker(guest, path, token):
    # CLI ships ls (lstat), but not wc. Count encoded bytes including echo's LF.
    listing = guest.command(f"/bin/ls --numeric-stat {path}")
    rows = re.findall(r"^\d+ \d+ ([0-7]+) ([0-9]+) (.+)$", listing, re.M | re.ASCII)
    require(len(rows) == 1 and rows[0][2] == path, f"incorrect marker metadata: {path}: {listing!r}")
    mode, size, _ = rows[0]
    require(stat.S_ISREG(int(mode, 8)), f"incorrect marker type: {path}: {mode}")
    expected = token + "\n"
    require(int(size) == len(expected.encode()), f"incorrect marker size: {path}: {size} bytes")
    output = guest.command(f"cat {path}")
    require(f"\n{expected}__PART_STATUS_0\n" in output, f"incorrect marker content: {path}")


def run(*args, timeout=METADATA_TIMEOUT, **kwargs):
    try:
        command = (uefi_tools.executable(args[0]), *args[1:])
        return subprocess.run(command, check=True, timeout=timeout, **kwargs)
    except subprocess.TimeoutExpired as exc:
        command = shlex.join(map(os.fsdecode, args))
        raise subprocess.SubprocessError(f"host tool timed out after {timeout}s: {command}") from exc


def guest_versions():
    revision = run("git", "rev-parse", "HEAD", stdout=subprocess.PIPE, text=True).stdout
    qemu = run("qemu-system-x86_64", "--version", stdout=subprocess.PIPE, text=True).stdout
    return {"revision": revision.strip(), "qemu": qemu.splitlines()[0]}


def sparse_copy(source, destination, *, timeout=IMAGE_COPY_TIMEOUT):
    run("cp", "--sparse=always", source, destination, timeout=timeout)


def sparse_range(source, destination, skip, seek, count):
    require(min(skip, seek, count) >= 0 and skip + count <= source.stat().st_size,
            "invalid image byte range")
    if not count:
        return
    # dd skips zero blocks with conv=sparse, which would preserve stale bytes
    # when overwriting an existing range. Only skip beyond the old EOF.
    size = destination.stat().st_size if destination.exists() else 0
    conv = "sparse,notrunc" if seek >= size else "notrunc"
    run("dd", f"if={source}", f"of={destination}", "bs=1M", f"skip={skip}B", f"seek={seek}B",
        f"count={count}B", f"conv={conv}", "status=none", timeout=IMAGE_COPY_TIMEOUT)
    if seek + count > size:
        # With notrunc, a final seek over zeros need not extend the file.
        os.truncate(destination, seek + count)


def assemble_image(image, candidate, part, root):
    """Replace one partition while copying the rest of the disk only once."""
    start, end = part["start"] * 512, (part["end"] + 1) * 512
    require(root.stat().st_size == end - start, "unexpected Ext2 size")
    candidate.touch(exist_ok=False)
    sparse_range(image, candidate, 0, 0, start)
    sparse_range(root, candidate, 0, start, end - start)
    sparse_range(image, candidate, end, end, image.stat().st_size - end)


def publish_guest_artifact(path, data):
    """Replace one complete artifact without opening the destination for writing."""
    tmp = tempfile.NamedTemporaryFile(dir=path.parent, delete=False)
    try:
        with tmp:
            tmp.write(data)
        try:
            mode = path.lstat().st_mode
        except FileNotFoundError:
            pass
        else:
            if not stat.S_ISREG(mode):
                raise OSError(f"refusing to replace non-regular guest artifact: {path}")
        os.replace(tmp.name, path)
    except BaseException:
        Path(tmp.name).unlink(missing_ok=True)
        raise


class Guest:
    boot_timeout = 40
    fatal_serial = None

    def machine_args(self, cpus, desktop):
        if desktop:
            self.boot_timeout = 180
        return ["qemu-system-x86_64", "-M", "q35,i8042=on" if desktop else "q35", "-cpu", "max",
                "-m", "2G" if desktop else "512M", "-smp", str(cpus), "-display", "none",
                "-serial", "stdio", "-monitor", "none", "-nic", "none", "-no-reboot"]

    def __init__(self, iso, name, disks, sector, cpus=4, *, fail_write_lba=None, desktop=False, qmp=None):
        self.log = iso.parent / f"partitions-{name}.log"
        self.output = bytearray()
        args = self.machine_args(cpus, desktop) + ["-boot", "d", "-cdrom", str(iso)]
        if qmp:
            self.qmp_path = qmp
            args.extend(["-qmp", f"unix:{qmp},server=on,wait=off"])
        # Leave the third AHCI port to the boot CD.
        require(len(disks) <= 5, "too many AHCI disks")
        for index, (disk, port) in enumerate(zip(disks, (0, 1, 3, 4, 5))):
            if index == 0 and fail_write_lba is not None:
                drive = {'driver': 'blkdebug', 'node-name': 'd0',
                         'image': {'driver': 'file', 'filename': str(disk), 'locking': 'on'},
                         'inject-error': [{'event': 'none', 'iotype': 'write', 'errno': 5, 'sector': fail_write_lba}]}
                args.extend(['-blockdev', json.dumps(drive)])
            else:
                args.extend(["-drive", f"file={str(disk).replace(',', ',,')},format=raw,if=none,id=d{index},file.locking=on"])
            args.extend(["-device", f"ide-hd,drive=d{index},bus=ide.{port},logical_block_size={sector},physical_block_size={sector}"])
        metadata = {**guest_versions(),
                    "profile": "desktop" if desktop else "cli", "firmware": "SeaBIOS", "cpus": cpus, "disk": "AHCI",
                    "logical_sector_size": sector, "command": args}
        self.start(args, metadata)

    def start(self, args, metadata):
        publish_guest_artifact(self.log.with_suffix(".json"), (json.dumps(metadata, indent=2) + "\n").encode())
        self.proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def __enter__(self):
        try:
            self.boot = self.until(r"Type 'help'[\s\S]*?[#$] ", self.boot_timeout)
        except BaseException as exc:
            self.__exit__(type(exc), exc, exc.__traceback__)
            raise
        return self

    def __exit__(self, kind, error, traceback):
        self.proc.terminate()
        try:
            tail, _ = self.proc.communicate(timeout=3)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            tail, _ = self.proc.communicate()
        self.output.extend(tail)
        try:
            publish_guest_artifact(self.log, self.output)
        except OSError as exc:
            if error is None:
                raise
            print(f"cannot publish guest log {self.log}: {exc}", file=sys.stderr)

    def until(self, pattern, timeout=40, *, offset=None):
        if offset is None:
            offset = len(self.output)
        deadline = time.monotonic() + timeout
        while True:
            text = re.sub(r"\x1b\[[0-9;?]*[a-zA-Z]", "", self.output[offset:].decode(errors="replace")).replace("\r", "")
            if self.fatal_serial and (failure := self.fatal_serial.search(text)):
                raise RuntimeError(f"boot failed: {failure[0]}, see {self.log}")
            if re.search(pattern, text):
                return text
            if len(self.output) - offset >= MIB:
                raise RuntimeError(f"serial limit exceeded waiting for {pattern!r}, see {self.log}")
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([self.proc.stdout], [], [], remaining)[0]:
                raise TimeoutError(f"timeout after {timeout}s waiting for {pattern!r}, see {self.log}")
            data = os.read(self.proc.stdout.fileno(), 8192)
            if not data:
                raise RuntimeError(f"QEMU exited waiting for {pattern!r}, see {self.log}")
            self.output.extend(data)

    def command(self, command, status=0, timeout=40):
        self.proc.stdin.write((command + "; echo __PART_STATUS_$?\n").encode())
        self.proc.stdin.flush()
        text = self.until(r"(?m)^__PART_STATUS_\d+\n", timeout)
        actual = int(re.search(r"(?m)^__PART_STATUS_(\d+)", text)[1])
        accepted = status if isinstance(status, tuple) else (status,)
        require(actual in accepted, f"{command}: status {actual}, expected {status}\n{text[-1200:]}")
        return text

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

    def _kill_and_wait(self):
        self.proc.kill()
        require(self.proc.wait(timeout=10) == -signal.SIGKILL, f"unexpected QEMU exit: {self.log}")

    def interrupt_at(self, command, checkpoint, timeout):
        self.proc.stdin.write((command + "\n").encode())
        self.proc.stdin.flush()
        output = self.until(r"(?m)^" + re.escape(checkpoint) + r"\n", timeout)
        self._kill_and_wait()
        return output

    def interrupt_after_sync(self):
        self.interrupt_after_success("/bin/sync", "SYNC")

    def interrupt_after_success(self, command, marker):
        prefix = f"__{marker}_STATUS_"
        self.proc.stdin.write(f"{command}; echo {prefix}$?\n".encode())
        self.proc.stdin.flush()
        pattern = r"(?m)^" + re.escape(prefix) + r"([0-9]+)\n"
        output = self.until(pattern, timeout=40)
        status = re.search(pattern, output)[1]
        require(status == "0", f"{command}: status {status}, see {self.log}")
        self._kill_and_wait()

    def poweroff(self):
        self.proc.stdin.write(b"poweroff\n")
        self.proc.stdin.flush()
        output = self.until(r"System halted|Power down machine", timeout=30)
        self.proc.wait(timeout=15)
        require(self.proc.returncode == 0, f"shutdown failed: {self.log}")
        return output


class UefiGuest(Guest):
    def __init__(self, build, image, variables, code, cpus, phase, spare=None, fault=None, qmp=None, *, desktop=False):
        self.log = build / f"uefi-{cpus}cpu-{phase}.log"
        self.output = bytearray()
        self.qmp_path = qmp
        args = [*self.machine_args(cpus, desktop),
                "-drive", f"if=pflash,format=raw,readonly=on,file={str(code).replace(',', ',,')}",
                "-drive", f"if=pflash,format=raw,file={str(variables).replace(',', ',,')}",
                ]
        if desktop:
            args.extend(["-vga", "virtio"])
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
        metadata = {**guest_versions(),
                    "firmware": str(code), "profile": "desktop installed" if desktop else "cli installed",
                    "cpus": cpus, "disk": "AHCI", "command": args}
        self.start(args, metadata)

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


def validate_gpt(raw, sector, total, ranges, *, failed_primary_header=False):
    last = total - 1
    first_usable = 2 + 16384 // sector
    backup = last - 16384 // sector
    split = first_usable * sector
    require(len(raw) == 3 * sector + 32768, 'metadata size')
    pmbr = bytearray(sector)
    struct.pack_into('<8sII', pmbr, 446, bytes.fromhex('00000200eeffffff'), 1, min(last, 0xffffffff))
    pmbr[510:512] = b'\x55\xaa'
    headers = [(sector, 1, last, 2), (len(raw)-sector, last, 1, backup)]
    if failed_primary_header:
        # Entries precede the primary header; the protective MBR is written last.
        require(raw[:2 * sector] == bytes(2 * sector), 'unexpected PMBR or primary header')
        headers = headers[1:]
    else:
        require(raw[:sector] == pmbr, 'protective MBR')
    table = raw[2 * sector:split]
    require(table == raw[split:-sector] and not any(table[256:]), 'GPT entry copies')
    disk_id = headers[0][0] + 56
    ids = [uuid.UUID(bytes_le=raw[disk_id:disk_id+16])]
    for offset, current, other, entries in headers:
        header = bytearray(raw[offset:offset+sector])
        crc, = struct.unpack_from('<I', header, 16)
        struct.pack_into('<I', header, 16, 0)
        require(crc == zlib.crc32(header[:92]) and not any(header[92:]), 'GPT header CRC/padding')
        require(struct.unpack_from('<8sIIIIQQQQ16sQIII', header) ==
                (b'EFI PART', 65536, 92, 0, 0, current, other, first_usable, backup-1,
                 ids[0].bytes_le, entries, 128, 128, zlib.crc32(table)), 'GPT header fields')
    types = ['c12a7328-f81f-11d2-ba4b-00a0c93ec93b', '0fc63daf-8483-4772-8e79-3d69d8477de4']
    partitions = []
    for i, (start, end) in enumerate(ranges):
        kind, guid, first, final, attrs, name = struct.unpack_from('<16s16sQQQ72s', table, 128*i)
        ids.append(uuid.UUID(bytes_le=guid))
        partitions.append((first, final + 1, str(ids[-1])))
        label = ('SzpontESP', 'SzpontRoot')[i]
        require(kind == uuid.UUID(types[i]).bytes_le and name == label.encode('utf-16le').ljust(72, b'\0')
                and not attrs and first_usable <= first <= final < backup
                and (first, final + 1) == (start, end), f'GPT entry {i+1}')
    require(len(set(ids)) == 3 and all(g.version == 4 for g in ids), 'GPT GUIDs')
    return partitions


def prepared_gpt(image, *, failed_primary_header=False):
    size = image.stat().st_size
    with image.open('rb') as disk:
        primary = disk.read(34 * 512)
        disk.seek(size - 33 * 512)
        return validate_gpt(primary + disk.read(), 512, size // 512, INSTALL_RANGES,
                            failed_primary_header=failed_primary_header)


def extract(image, part, output):
    length = (part["end"] - part["start"] + 1) * 512
    with image.open("rb") as source, output.open("xb") as destination:
        source.seek(part["start"] * 512)
        while length:
            data = source.read(min(length, MIB))
            require(data, "short partition read")
            if data.count(0) != len(data):
                destination.write(data)
            else:
                destination.seek(len(data), os.SEEK_CUR)
            length -= len(data)
        destination.truncate()


def check_debugfs_errors(stderr, command):
    # debugfs can exit successfully even after a partial read.
    for line in stderr.splitlines():
        if not re.fullmatch(r"debugfs [0-9.]+ \(.*\)", line):
            raise RuntimeError(f"debugfs {command}: {line!r}"[:512])


def stream_debugfs(root, operation, path, limit, consume, timeout=30, *, executable="debugfs"):
    args = (uefi_tools.executable(executable), "-R", f"{operation} {path}", root)
    name = operation.split()[0]
    deadline = time.monotonic() + timeout
    errors = bytearray()
    total = 0
    with selectors.DefaultSelector() as pipes, subprocess.Popen(
            args, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
        try:
            pipes.register(child.stdout, selectors.EVENT_READ)
            pipes.register(child.stderr, selectors.EVENT_READ)
            while pipes.get_map():
                remaining = deadline - time.monotonic()
                ready = pipes.select(remaining) if remaining > 0 else []
                if not ready:
                    raise subprocess.TimeoutExpired(args, timeout)
                for key, _ in ready:
                    stdout = key.fileobj is child.stdout
                    budget = limit - total if stdout else DEBUGFS_STDERR_LIMIT - len(errors)
                    # Probe for overflow only after delivering the full budget.
                    chunk = os.read(key.fd, min(8192, budget or 1))
                    if not chunk:
                        pipes.unregister(key.fd)
                        continue
                    if stdout:
                        total += len(chunk)
                        require(total <= limit, f"debugfs {name} exceeded {limit} bytes on stdout: {path}"[:512])
                        consume(chunk)
                    else:
                        errors.extend(chunk)
                        require(len(errors) <= DEBUGFS_STDERR_LIMIT,
                                f"debugfs {name} {path}: excessive diagnostics on stderr (limit {DEBUGFS_STDERR_LIMIT} bytes)"[:512])
            status = child.wait(timeout=max(0, deadline - time.monotonic()))
            if status:
                raise subprocess.CalledProcessError(status, args)
        finally:
            if child.returncode is None:
                child.kill()  # Popen.__exit__ waits for the child.
    check_debugfs_errors(errors.decode(errors="replace"), f"{name} {path}")


def inode(image, name):
    data = bytearray()
    command = f'stat "{name}"'
    try:
        stream_debugfs(image, "stat", f'"{name}"', DEBUGFS_STAT_LIMIT, data.extend, METADATA_TIMEOUT)
    except subprocess.TimeoutExpired as exc:
        raise subprocess.SubprocessError(
            f"host tool timed out after {METADATA_TIMEOUT}s: debugfs -R {command}"[:512]) from exc
    except subprocess.CalledProcessError as exc:
        raise subprocess.SubprocessError(f"debugfs {command}: exit status {exc.returncode}"[:512]) from exc

    text = data.decode(errors="replace")
    header = re.match(r"Inode:[ \t]+([0-9]{1,10})[ \t]+Type:[ \t]+(\S+)[ \t]+Mode:[ \t]+(0?[0-7]{4})(?=\s)", text)
    owner = re.search(r"^User:[ \t]+([0-9]{1,10})[ \t]+Group:[ \t]+([0-9]{1,10})"
                      r"(?:[ \t]+Project:[ \t]+[0-9]+)?[ \t]+Size:[ \t]+[0-9]{1,20}[ \t]*\n", text, re.M)
    require(header and owner, f"debugfs {command}: incomplete or invalid inode metadata"[:512])
    return int(header[1]), header[2], int(header[3], 8), int(owner[1]), int(owner[2]), text


def inode_size(text):
    # debugfs also reports a separate Size in the Fragment line.
    fields = re.findall(r"\bSize:([^\n]*)", text.partition("Fragment:")[0])
    require(len(fields) == 1 and re.fullmatch(r"[ \t]+[0-9]+[ \t]*", fields[0]),
            "missing or invalid inode size")
    return int(fields[0])


def check_ext2_structure(image):
    run("e2fsck", "-fn", image, timeout=EXT2_CHECK_TIMEOUT)


def check_ext2(image):
    with image.open("rb") as disk:
        disk.seek(1024 + 58)
        require(disk.read(2) == b"\x01\0", f"unclean volume: {image}")
    check_ext2_structure(image)


def check_esp(esp, folder, kernel, limine, partuuid):
    run("fsck.fat", "-n", esp, timeout=FAT_CHECK_TIMEOUT)
    for path, expected in (("EFI/BOOT/BOOTX64.EFI", limine / "BOOTX64.EFI"), ("boot/szpontos-kernel", kernel)):
        output = folder / Path(path).name
        run("mcopy", "-i", esp, "::/" + path, output, timeout=IMAGE_COPY_TIMEOUT)
        require(fingerprint(output) == fingerprint(expected), f"ESP {path}")
    config = run("mtype", "-i", esp, "::/boot/limine/limine.conf", stdout=subprocess.PIPE, text=True).stdout
    require(re.findall(r"\broot=(\S+)", config) == [f"PARTUUID={partuuid}"], "Limine root identifier")
    rescue = folder / "rescue.tar"
    run("mcopy", "-i", esp, "::/boot/initramfs.tar", rescue, timeout=IMAGE_COPY_TIMEOUT)
    with tarfile.open(rescue) as archive:
        names = set(archive.getnames())
        require({"bin/init", "bin/sh", "lib/libc.so", "etc/rc"}.issubset(names), "incomplete rescue")
        require("usr/tbin/compattest" not in names, "full rootfs was copied into rescue")


def check_installer(guest, disk, partuuid):
    cli = "/usr/bin/szpontinstall"
    require(f"PARTUUID={partuuid} / ext2 rw 0 1" in guest.command("cat /etc/fstab").splitlines(), "installed fstab")
    require("--confirm-erase" in guest.command(f"{cli} --help"), "installed help")
    require(f"PARTUUID={partuuid}" in guest.command(f"{cli} --list"), "installed disk listing")
    refusal = guest.command(f"{cli} --dry-run --disk /dev/{disk}", status=1)
    require("disk or child partition is mounted" in refusal, refusal)
    if disk == "sdb":
        plan = guest.command(f"{cli} --dry-run --disk /dev/sda")
        require("GPT dry-run: /dev/sda" in plan and "No writes." in plan, plan)


def check_replacement_counts(output):
    samples = []
    for line in output.splitlines():
        if line.startswith("EXT2_REPLACE"):
            match = re.fullmatch(r"EXT2_REPLACE series=(\d+) blocks=(\d+) inodes=(\d+)", line)
            require(match, f"invalid Ext2 replacement sample: {line}")
            samples.append(tuple(map(int, match.groups())))
    require([s[0] for s in samples] == list(range(5)), f"invalid Ext2 replacement series: {samples}")
    # Series 0 precedes directory creation. Only compare equal-size, warmed states.
    _, blocks, inodes = samples[1]
    for series, free_blocks, free_inodes in samples[2:]:
        require((free_blocks, free_inodes) == (blocks, inodes),
                f"Ext2 rename series={series}: blocks={blocks}->{free_blocks} ({free_blocks-blocks:+d}), "
                f"inodes={inodes}->{free_inodes} ({free_inodes-inodes:+d}); samples={samples}")


def retry_fsync(guest, gap):
    guest.flush_errors(True)
    guest.proc.stdin.write(b"ext2writecheck flush-retry; echo __RETRY_STATUS_$?\n")
    guest.proc.stdin.flush()
    output = guest.until(r"(?m)^(?:FSYNC_EIO attempt=2 inode=\d+|__RETRY_STATUS_\d+)\n")
    attempts = re.findall(r"(?m)^FSYNC_EIO attempt=(\d+) inode=([1-9]\d*)\n", output)
    require(len(attempts) == 2 and attempts == [('1', attempts[0][1]), ('2', attempts[0][1])]
            and not re.search(r"(?m)^(?:FSYNC_RECOVERED|__RETRY_STATUS_)", output),
            f"expected two fsync EIOs on one inode: {output[-1200:]}")
    ino = int(attempts[0][1])
    guest.flush_errors(False, gap)
    guest.proc.stdin.write(b"\n")
    guest.proc.stdin.flush()
    output = guest.until(r"(?m)^__RETRY_STATUS_\d+\n")
    require(re.findall(r"(?m)^__RETRY_STATUS_(\d+)\n", output) == ['0'] and
            f"FSYNC_RECOVERED inode={ino}" in output.splitlines(), f"fsync retry failed: {output[-1200:]}")
    return ino


def check_persistent_bytes(phase, path, expected, actual):
    if actual == expected:
        return
    for offset, (want, got) in enumerate(zip(expected, actual)):
        if want != got:
            reason = "content changed"
            break
    else:
        offset = min(len(expected), len(actual))
        reason = "truncated" if len(actual) < len(expected) else "extra data"
    _persistent_bytes_error(phase, path, len(expected), len(actual), reason, offset)


def _persistent_bytes_error(phase, path, expected_length, actual_length, reason, offset, *, lower_bound=False):
    relation = ">=" if lower_bound else "="
    raise RuntimeError(f"{phase} boot: persistent bytes: {path}: {reason}: "
                       f"expected={expected_length} actual{relation}{actual_length} "
                       f"first differing byte offset={offset}")


def stream_persistent_bytes(image, phase, path, expected, *, guest_path=None, size=None, timeout=30):
    """Compare partition-relative path, allowing one byte beyond the expected EOF."""
    label = guest_path or path
    offset = 0

    def compare(chunk):
        nonlocal offset
        end = offset + len(chunk)
        want = expected[offset:end]
        if chunk != want:
            index = next((i for i, (a, b) in enumerate(zip(want, chunk)) if a != b), len(want))
            reason = "extra data" if index == len(want) else "content changed"
            unknown = size is None or size < end
            _persistent_bytes_error(phase, label, len(expected), end if unknown else size,
                                    reason, offset + index, lower_bound=unknown)
        offset = end

    stream_debugfs(image, "cat", path, len(expected) + 1, compare, timeout)
    # Only a clean exit (including stderr validation) establishes EOF.
    if offset < len(expected):
        _persistent_bytes_error(phase, label, len(expected), offset, "truncated", offset)


def diagnostic_name(value):
    """Render filesystem names without allowing hostile bytes to break diagnostics."""
    if isinstance(value, bytes):
        return os.fsdecode(value)
    return str(value).encode(errors="surrogateescape").decode(errors="replace")


def check_cli_inode(root, phase, path, expected=None, *, replace=False):
    try:
        number, kind, _, _, _, text = inode(root, path)
        require(kind == "regular", f"type expected regular, got {kind}")
        links = re.findall(r"^Links:[ \t]+([0-9]+)(?=\s|$)", text, re.M)
        require(links == ["1"], f"Links expected 1, got {links}")
        if expected is not None:
            if replace:
                require(number != expected, f"inode was not replaced: still {number}")
            else:
                require(number == expected, f"inode expected {expected}, got {number}")
        return number
    except (RuntimeError, OSError, subprocess.SubprocessError) as exc:
        raise RuntimeError(f"{diagnostic_name(phase)} boot: {diagnostic_name(path)}: {exc}") from exc


def boot_check(build, image, folder, parts, code, template, *, check_document=None,
               check_settings_directory=None):
    separate_home = len(parts) == 3
    variables = folder / "OVMF_VARS.fd"
    shutil.copyfile(template, variables)
    spare = folder / "spare.img"
    with spare.open("xb") as file:
        file.truncate((8 if separate_home else 8706) * MIB)
    writable = [("root", parts[1])]
    if separate_home:
        writable.append(("/home", parts[2]))
    else:
        gap = (parts[0]["start"] - 1) * 512
        require(gap >= 34 * 512, "missing unused GPT alignment gap before ESP")
        with image.open("rb") as disk:
            disk.seek(gap)
            require(disk.read(512) == bytes(512), "fault-release sector contains data")
        # retry_fsync writes zeroes back to this sector; hash it like any other gap.
    size = image.stat().st_size
    prefix = "" if separate_home else "installer-"
    regions = outside_partition_ranges(writable, size, f"UEFI CLI first: {image.name} (/dev/sda)",
                                       build / f"uefi-1cpu-{prefix}first.log")
    if separate_home:
        require(parts[0]["end"] < parts[1]["start"], "root overlaps ESP; QEMU not started")
    baseline = image_baseline([(image, "/dev/sda", size, regions)])

    boots = [("first", 1, "create"), ("second", 4, "update")]
    if not separate_home:
        boots.append(("third", 1, "verify-updated"))
    inode_state = {}
    for phase, cpus, action in boots:
        name = prefix + phase
        neighbor = spare if phase == "second" else None
        disk = "sdb" if neighbor else "sda"

        def session(tmp):
            start = partial(UefiGuest, build, image, variables, code, cpus, name, spare=neighbor,
                            qmp=Path(tmp) / "qmp" if not separate_home and phase == "first" else None)
            disks = [(image, f"/dev/{disk}", size, regions)]
            if neighbor is not None:
                spare_size = neighbor.stat().st_size
                adjacent = (neighbor, "/dev/sda", spare_size, [("whole disk", 0, spare_size)])
                baseline.update(image_baseline([adjacent]))
                disks.append(adjacent)
            log = build / f"uefi-{cpus}cpu-{name}.log"
            return checked_image_session(start, disks, baseline, f"UEFI CLI {phase}", log)

        with tempfile.TemporaryDirectory(prefix="szuefi-") as tmp, session(tmp) as guest:
            require(f"[BOOT] Starting /bin/init from /dev/{disk}2 as PID 1" in guest.boot, "disk init did not start")
            mounts = guest.command("mount")
            require(f"/dev/{disk}2 on / type ext2 (rw)" in mounts, mounts)
            if separate_home:
                require(f"/dev/{disk}3 on /home type ext2 (rw)" in mounts, mounts)
            else:
                require(" on /home " not in mounts, mounts)
                check_installer(guest, disk, parts[1]["partuuid"])
            refusal = guest.command(f"szpontinstall --prepare-disk --disk /dev/{disk} --confirm-erase /dev/{disk}", status=1)
            require('disk or child partition is mounted' in refusal, refusal)
            require(f'root=PARTUUID={parts[1]["partuuid"]}' in guest.command("cat /proc/cmdline").split(), "real boot command line")
            if separate_home:
                require("UEFI-system-image" in guest.command("cat /etc/image-test.txt"), "system partition bytes")
            require("SzpontOS" in guest.command("/bin/uname -s"), "dynamic executable from disk")
            if phase == "first":
                guest.command("echo persistent-etc > /etc/persist.txt")
                guest.command("echo persistent-usr > /usr/persist.txt")
                guest.command("cat /bin/uname > /usr/bin/persistent-uname")
                guest.command("chmod 755 /usr/bin/persistent-uname")
                guest.command("chmod 640 /etc/persist.txt")
            else:
                for path, content in (("etc", "persistent-etc"), ("usr", "persistent-usr")):
                    require(content in guest.command(f"cat /{path}/persist.txt").splitlines(), path)
                require("SzpontOS" in guest.command("/usr/bin/persistent-uname -s").splitlines(), "installed program did not persist")
            home_data = b"persistent-home\n"
            if separate_home:
                if phase == "first":
                    guest.command("echo persistent-home > /home/szpont/persist.txt")
                    guest.command("chmod 600 /home/szpont/persist.txt")
                    guest.command("chown 1000:1000 /home/szpont/persist.txt")
                else:
                    require("persistent-home" in guest.command("cat /home/szpont/persist.txt").splitlines(), "home/szpont")
                    require("ROOT_FREEZE_PASS" in guest.command("blockcheck freeze"), "root readonly transition")
            else:
                output = guest.command(f"homecheck {action}")
                require("HOMECHECK_PASS uid=1000 gid=1000" in output.splitlines(), f"homecheck {action}: {output}")
                if phase == "first":
                    replacements = guest.command("ext2writecheck replace")
                    retry_ino = retry_fsync(guest, gap)
                else:
                    output = guest.command("ext2writecheck flush-check")
                    require(f"FSYNC_RECOVERED inode={retry_ino}" in output.splitlines(), output)
                    home_data = b"persistent-home-updated\n"
            if not separate_home and phase == "first":
                output = guest.command("homecheck utf8-crash")
                require(any(line.startswith("HOMECHECK_INTERRUPTED phase=utf8-crash path=")
                            and "entry=" in line for line in output.splitlines()),
                        f"utf8-crash first boot: {output}")
            elif not separate_home and phase == "second":
                output = guest.command("homecheck utf8-recover")
                require(any(line.startswith("HOMECHECK_PASS phase=utf8-recover path=")
                            and "entry=" in line for line in output.splitlines()),
                        f"utf8-recover second boot: {output}")
            guest.poweroff()
        for part in parts[1:]:
            extracted = folder / f"after-{phase}-{part['number']}.img"
            extract(image, part, extracted)
            check_ext2(extracted)
            paths = []
            if not separate_home:
                if check_document is not None:
                    check_document(extracted, phase)
                if check_settings_directory is not None:
                    check_settings_directory(extracted, phase)
                if phase == "first":
                    check_replacement_counts(replacements)
                profile = "/home/szpont/.config/szpontos/appearance.conf"
                profile_stat = inode(extracted, profile)
                require(profile_stat[1:5] == ("regular", 0o600, 1000, 1000),
                        f"{phase} boot: persistent metadata: {profile}")
                appearance = (b"theme=light\nscale=125\nwallpaper=\ntaskbar_align=center\n"
                              if phase == "first" else
                              b"theme=dark\nscale=150\nwallpaper=\ntaskbar_align=right\n")
                paths.append((profile, appearance, inode_size(profile_stat[5])))
                document = "/home/szpont/Documents/cli-check.txt"
                for persistent_path in (document, profile):
                    try:
                        inode_state[persistent_path] = check_cli_inode(
                            extracted, phase, persistent_path, inode_state.get(persistent_path),
                            replace=phase == "second")
                    except RuntimeError:
                        raise
                paths.append(("/home/szpont/rename-check/document.txt", b"X" * 8193, None))
                retry = "/home/szpont/rename-check/retry.txt"
                retry_stat = inode(extracted, retry)
                require(retry_stat[:5] == (retry_ino, "regular", 0o600, 0, 0),
                        f"fsync retry metadata after {phase} boot")
                paths.append((retry, b"fsync-recovered\n", inode_size(retry_stat[5])))
            if part["number"] == 2:
                etc_stat = inode(extracted, "/etc/persist.txt")
                require(etc_stat[2:5] == (0o640, 0, 0), "persistent mode and owner")
                require(inode(extracted, "/usr/bin/persistent-uname")[2:5] == (0o755, 0, 0), "installed program metadata")
                binary = folder / f"persistent-uname-{phase}"
                run("debugfs", "-R", f'dump /usr/bin/persistent-uname "{binary}"', extracted,
                    stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
                check_persistent_bytes(phase, "/usr/bin/persistent-uname",
                                       (build / "rootfs/bin/uname").read_bytes(), binary.read_bytes())
                paths.extend([("/etc/persist.txt", b"persistent-etc\n", inode_size(etc_stat[5])),
                              ("/usr/persist.txt", b"persistent-usr\n", None)])
            if not separate_home or part["number"] == 3:
                home = "/szpont/persist.txt" if separate_home else "/home/szpont/persist.txt"
                home_stat = inode(extracted, home)
                require(home_stat[1:5] == ("regular", 0o600, 1000, 1000), "persistent home metadata")
                paths.append((home, home_data, inode_size(home_stat[5])))
            for path, content, file_size in paths:
                guest_path = f"/home{path}" if part["number"] == 3 else path
                stream_persistent_bytes(extracted, phase, path, content, guest_path=guest_path, size=file_size)
        print(f"PASS UEFI AHCI without ISO: {phase} boot, {cpus} CPU", flush=True)
