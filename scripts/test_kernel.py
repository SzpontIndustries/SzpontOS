#!/usr/bin/env python3
"""Exercise the standalone CLI ISO in QEMU with disposable disks."""
import argparse
from contextlib import contextmanager
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import select
import socket
import subprocess
import tempfile
import time

from disk_test import EXT2_CHECK_TIMEOUT, require, run as host_run, stream_debugfs
from make_ext2_disk import make_ext2_image, tool


def check_gpu(boot, monitor, packed, indirect, screen, color=None):
    """Verify what QEMU negotiated and what actually reached scanout 0."""
    require("VirtIO-GPU: Shared split queue initialized" in boot, "GPU did not use the shared split queue")
    require("VirtIO-GPU: Shared modern PCI transport initialized" in boot, "GPU did not use the shared modern PCI transport")
    sg = re.search(r"VirtIO-GPU: SG DMA payload attached \((\d+) image entries, (\d+) payload pages\)", boot)
    require(sg and int(sg[1]) > 256 and int(sg[2]) > 1, "GPU did not attach backing through a multi-page SG chain")
    require(f"VirtIO-GPU: Payload descriptors: {'indirect' if indirect == 'on' else 'direct'}" in boot,
            "GPU did not use the expected descriptor format")
    require("VirtIO-GPU: Display query: host" in boot and "DRM/KMS: Initialized with VirtIO-GPU" in boot,
            "VirtIO-GPU did not initialize the display")
    require("VirtIO-GPU: Command timeout" not in boot, "VirtIO-GPU command timed out")
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(10)
        sock.connect(str(monitor))
        with sock.makefile("rwb") as channel:
            def query(name, **arguments):
                channel.write((json.dumps({"execute": name, "arguments": arguments}) + "\n").encode())
                channel.flush()
                while True:
                    reply = json.loads(channel.readline())
                    if "event" not in reply:
                        require("return" in reply, reply)
                        return reply["return"]

            require("QMP" in json.loads(channel.readline()), "QMP greeting missing")
            query("qmp_capabilities")
            gpu = next(dev for dev in query("x-query-virtio") if dev["name"] == "virtio-gpu")
            status = query("x-query-virtio-status", path=gpu["path"])
            offered = {s.split(":")[0] for s in status["host-features"]["transports"]}
            accepted = {s.split(":")[0] for s in status["guest-features"]["transports"]}
            require(("VIRTIO_F_RING_PACKED" in offered) == (packed == "on"), offered)
            require("VIRTIO_F_VERSION_1" in accepted and "VIRTIO_F_RING_PACKED" not in accepted, accepted)
            require(any("INDIRECT_DESC" in s for s in accepted) == (indirect == "on"), accepted)
            require(not any("EVENT_IDX" in s for s in accepted), accepted)
            require(not status["broken"] and not status["disabled"], status)
            query("screendump", filename=str(screen))
            magic, dimensions, scale, pixels = screen.read_bytes().split(b"\n", 3)
            width, height = map(int, dimensions.split())
            require(magic == b"P6" and scale == b"255" and len(pixels) == width * height * 3, dimensions)
            require(pixels != pixels[:3] * (width * height), "blank VirtIO scanout")
            if color is not None:
                for x, y in ((100, 100), (500, 500)):
                    offset = (y * width + x) * 3
                    require(pixels[offset:offset + 3] == bytes(color),
                            f"stale/corrupt staged scanout at {x},{y}: {pixels[offset:offset + 3]!r}, expected {color}")
            print(f"  VirtIO-GPU packed={packed}, indirect={indirect}, negotiated {sorted(accepted)}, scanout {width}x{height}")


@dataclass(frozen=True)
class RetryFault:
    config: Path
    offset: int
    expected: bytes

    def verify_raw(self, image):
        with image.open("rb") as disk:
            actual = os.pread(disk.fileno(), len(self.expected), self.offset)
        require(len(actual) == len(self.expected),
                f"short RAW read at {self.offset}: {len(actual)} of {len(self.expected)} bytes")
        require(actual == self.expected,
                f"RAW /szpont.txt after fdatasync at {self.offset}: expected {self.expected!r}, got {actual!r}")


def debugfs_read(image, operation, path, limit):
    data = bytearray()
    stream_debugfs(image, operation, path, limit, data.extend, timeout=30, executable=tool("debugfs"))
    return bytes(data)


def prepare_retry(image, block):
    original = debugfs_read(image, "cat", "/szpont.txt", block)
    prefix = b"retry"
    require(len(prefix) < len(original) <= block and not original.startswith(prefix),
            "debugfs: expected a single-block /szpont.txt with a distinct prefix and a suffix")
    mapping = debugfs_read(image, "blocks", "/szpont.txt", 64).strip()
    require(mapping.isdigit() and 0 < int(mapping) < image.stat().st_size // block,
            f"debugfs: expected one data block for /szpont.txt, got {mapping!r}")
    offset = int(mapping) * block
    config = image.parent / "blkdebug.conf"
    config.write_text('[inject-error]\nevent = "none"\nerrno = "5"\nonce = "on"\n'
                      f'iotype = "write"\nsector = "{offset // 512}"\n')
    return RetryFault(config, offset, prefix + original[len(prefix):])


def run(iso, machine, cpus, image=None, spare=None, block_size=None, verify_only=False, fallback=False, fault=None,
        packed=None, monitor=None, indirect="on", vectors=3):
    phase = 'fallback' if fallback else 'verify' if verify_only else 'save' if image else 'live'
    if fault:
        phase = 'retry'
    if packed:
        phase = f"gpu-packed-{packed}-indirect-{indirect}-vectors-{vectors}"
    name = f"{machine}-{cpus}cpu-{phase}"
    log = iso.parent / (name + ".log")
    args = ["qemu-system-x86_64", "-M", machine, "-cpu", "max", "-m", "512M", "-smp", str(cpus),
            "-display", "none", "-serial", "stdio", "-monitor", "none", "-nic", "none", "-no-reboot",
            "-boot", "d", "-cdrom", str(iso)]
    if packed:
        args.extend(["-vga", "none", "-device", f"virtio-vga,packed={packed},indirect_desc={indirect},vectors={vectors}",
                     "-qmp", f"unix:{monitor},server=on,wait=off"])
    for index, path in enumerate((spare, image) if verify_only else (image, spare)):
        if fault and path == image:
            drive = {"driver": "blkdebug", "config": str(fault.config), "node-name": "fault-disk",
                     "image": {"driver": "file", "filename": str(image), "locking": "on"}}
            args.extend(["-blockdev", json.dumps(drive), "-device", "ide-hd,drive=fault-disk,bus=ide.0,werror=report"])
        elif path:
            args.extend(["-drive", f"file={str(path).replace(',', ',,')},format=raw,if=ide,index={index},file.locking=on"])
    start = time.monotonic()
    log.with_suffix(".json").write_text(json.dumps(args, indent=2) + "\n")
    proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    output = bytearray()

    def until(pattern, timeout=30):
        offset = len(output)
        end = time.monotonic() + timeout
        while time.monotonic() < end and len(output) - offset < 1024 * 1024:
            if not select.select([proc.stdout], [], [], max(0, end - time.monotonic()))[0]:
                break
            data = os.read(proc.stdout.fileno(), 8192)
            if not data:
                break
            output.extend(data)
            text = re.sub(r"\x1b\[[0-9;?]*[a-zA-Z]", "", output[offset:].decode(errors="replace")).replace("\r", "")
            if re.search(pattern, text):
                return text
        raise RuntimeError(f"{name} missing {pattern!r}, see {log}")

    def command(cmd, known_failure=None, timeout=30):
        proc.stdin.write((cmd + "; echo __STATUS_$?\n").encode())
        proc.stdin.flush()
        text = until(r"(?m)^__STATUS_\d+\n", timeout)
        status = int(re.search(r"(?m)^__STATUS_(\d+)", text)[1])
        if status == 1 and known_failure and known_failure in text:
            print(f"  XFAIL {cmd} — {known_failure}")
        else:
            require(status == 0, f"{name} {cmd} exited with {status}\n{text[-750:]}")
        return text

    try:
        if packed:
            boot = until(r"Type 'help'[\s\S]*?[#$] |VirtIO-GPU: Command timeout")
            require("VirtIO-GPU: Deferred 2D presentation worker ready" in boot, "GPU did not start its presentation worker")
            screen = log.with_suffix(".ppm")
            check_gpu(boot, monitor, packed, indirect, screen)

            def counter(attribute):
                text = command(f"cat /sys/class/drm/card0/{attribute}")
                values = re.findall(r"(?m)^(-?\d+)\n", text)
                require(len(values) == 1, text)
                return int(values[0])

            frames_before = counter("present_count")
            # Flood console damage, then clear it to two exact colors. The
            # worker must eventually present the newest staging bytes while
            # the shell/timer keep running; stale boot pixels are not enough.
            for r, g, b in ((17, 83, 149), (203, 47, 91)):
                command("for i in " + " ".join(map(str, range(60))) +
                        "; do echo staged-presentation-$i > /dev/console; done; " +
                        f"printf '\\033[48;2;{r};{g};{b}m\\033[2J\\033[H' > /dev/console; sleep 1")
                check_gpu(boot, monitor, packed, indirect, screen, (r, g, b))
            require(counter("present_count") > frames_before, "GPU did not finish runtime presentation")
            sleeps = counter("wait_sleeps")
            require(sleeps > 0, "GPU did not use sleepable completion waits")
            irq_vector = command("cat /sys/class/drm/card0/irq_vector")
            irq_count = command("cat /sys/class/drm/card0/irq_count")
            vector_values = re.findall(r"(?m)^(-?\d+)\n", irq_vector)
            count_values = re.findall(r"(?m)^(\d+)\n", irq_count)
            require(len(vector_values) == len(count_values) == 1, irq_vector + irq_count)
            vector, count = int(vector_values[0]), int(count_values[0])
            if vectors:
                require("VirtIO-GPU: Control queue MSI-X vector" in boot and 0x60 <= vector < 0x80 and count > 0,
                        f"MSI-X did not deliver a GPU interrupt: vector={vector}, count={count}")
            else:
                require("VirtIO-GPU: MSI-X unavailable" in boot and vector < 0 and count == 0,
                        "GPU did not fall back to polling with vectors=0")
            print(f"  GPU IRQ vector={vector}, delivered={count}, committed waits={sleeps}")
            print(f"PASS {name}")
            return
        boot = until(r"Type 'help'[\s\S]*?[#$] ")
        print(f"{name} shell ready in {time.monotonic() - start:.2f}s", flush=True)
        mounts = command("mount")
        df = command("df -h")
        require("tmpfs on /tmp type tmpfs" in mounts and "sys on /sys type sysfs" in mounts, mounts)
        if fallback or not image:
            require("using volatile /home" in boot and "ext2" not in mounts and "/mnt" not in df, boot[-900:] + mounts + df)
            command("echo ram-profile > /home/szpont/live.txt")
            require("ram-profile" in command("cat /home/szpont/live.txt"), "live profile")
        if image and not fallback:
            dev = "sda" if machine == "q35" else "hda"
            if verify_only: dev = dev[:2] + "b"
            size = image.stat().st_size // (1024 * 1024)
            require(f"/dev/{dev} on /home type ext2 (rw)" in mounts, mounts)
            require(re.search(rf"/dev/{dev}\s+{size}M\s+.* /home", df), df)
            require("volatile" not in command("mount -a"), "mount -a was not idempotent")
            if fault:
                require("WRITEBACK_RETRY_PASS" in command("ext2writecheck retry"), "writeback retry")
                fault.verify_raw(image)
            else:
                require("HOMECHECK_PASS" in command(f"homecheck {phase}"), "home profile")
            if verify_only:
                require("persistence-check" in command("cat /home/persistence.txt"), "persistent Ext2 data")
                command(f"mount -t ext2 -o rw /dev/{dev[:2]}a /mnt")
                markers = command("ext2writecheck inodes", timeout=30).splitlines()
                require(markers.count("EXT2_INODE_ENOSPC_PASS") == 1, "Ext2 inode exhaustion recovery")
                command("umount /mnt")
            elif not fault:
                command("umount /home")
                command(f"mount -t ext2 -o ro /dev/{dev} /mnt")
                mounts = command("mount")
                df = command("df -h")
                require(f"/dev/{dev} on /mnt type ext2 (ro)" in mounts, mounts)
                require(re.search(rf"/dev/{dev}\s+{size}M\s+.* /mnt", df), df)
                require(str(size * 2048) in command(f"cat /sys/class/block/{dev}/size").splitlines(), "bad capacity")
                require("Witaj w SzpontOS" in command("cat /mnt/test.txt"), "bad Ext2 data")
                require("BLOCKCHECK_PASS" in command(f"blockcheck /dev/{dev} {size} {block_size}"), "blockcheck")
                if spare:
                    other = dev[0] + "db"
                    require("BLOCKCHECK_PASS" in command(f"blockcheck /dev/{other} 8 0"), "scratch I/O")
                command("umount /mnt")
                command(f"mount -t ext2 -o rw /dev/{dev} /mnt")
                require("EXT2WRITECHECK_PASS" in command("ext2writecheck"), "Ext2 write paths")
                markers = command("ext2writecheck fill", timeout=150).splitlines()
                require("EXT2_FULL_PASS" in markers, "Ext2 ENOSPC")
                require("EXT2_ATOMIC_ENOSPC_PASS" in markers, "Ext2 atomic save recovery")
                command("umount /mnt")
                command("mount -a")
                command("echo persistence-check > /home/persistence.txt")
                command("mkdir /home/persistence-dir")
            command("cd /home/szpont")
            proc.stdin.write(b"poweroff\n" if verify_only or fault else b"reboot\n")
            proc.stdin.flush()
            until(r"VFS: Unmounted '/home'", timeout=20)
            tail, _ = proc.communicate(timeout=10)
            output.extend(tail)
            require(proc.returncode == 0, f"{name} shutdown failed")
        elif not image:
            require("PROCESSCHECK_PASS" in command("processcheck", timeout=90), "process exit/wait SMP regression")
            require("EVENTPOLLCHECK_PASS" in command("eventpollcheck", timeout=30), "event descriptor wakeup regression")
            require("35 Passed, 0 Failed" in command("unixtest"), "unixtest")
            require("TmpFS In-Memory filesystem PASSED" in command("tmpfstest"), "tmpfstest")
            require("[EPOLLTEST] ALL TESTS PASSED!" in command("epolltest"), "epoll ET regression")
            command("sharedcheck", "File=1 private=0 shared=1")
        if not image:
            print(f"PASS {name}")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        log.write_bytes(output)


def verify_recovery(image):
    with image.open("rb") as file:
        file.seek(1024 + 58)
        require(file.read(2) == b"\x01\0", "Ext2 volume was not cleanly unmounted")
    host_run(tool("e2fsck"), "-fn", image, timeout=EXT2_CHECK_TIMEOUT)
    expected = b"".join(bytes([letter]) * 1024 for letter in b"ABCDEFGH") + b"\n"
    recovered = debugfs_read(image, "cat", "/recovered.txt", len(expected))
    require(recovered == expected, "debugfs: incorrect /recovered.txt after ENOSPC")


def verify_disk(image):
    verify_recovery(image)
    for path, content in [("Documents/desktop-check.txt", "Zażółć gęślą jaźń\nSzpontOS\n"),
                          (".config/szpontos/appearance.conf", "theme=light\nscale=125\nwallpaper=\ntaskbar_align=center\n")]:
        expected = content.encode()
        data = debugfs_read(image, "cat", f"/szpont/{path}", len(expected))
        require(data == expected, f"debugfs: incorrect {path}")


def run_gpu(iso):
    with tempfile.TemporaryDirectory(prefix="szgpu-") as tmp:
        for cpus, vectors in ((1, 3), (4, 3), (4, 0)):
            for packed in ("off", "on"):
                for indirect in ("off", "on"):
                    run(iso, "q35", cpus, packed=packed, indirect=indirect, vectors=vectors,
                        monitor=Path(tmp).resolve() / f"{cpus}-{vectors}-{packed}-{indirect}.sock")


def verify_scratch(spare):
    with spare.open("rb") as f:
        n = 132 * 1024
        f.seek(-n - 2, os.SEEK_END)
        expected = bytes((i * 37 + 11) & 255 for i in range(n))
        require(f.read() == b"\0" + expected + b"\0", "scratch disk content mismatch")


def image_fingerprint(image):
    digest = hashlib.sha256()
    with image.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            digest.update(chunk)
        return f.tell(), digest.hexdigest()


def run_ext2(iso, machine, cpus, size, block):
    @contextmanager
    def stage(phase):
        name = f"{machine}-{cpus}cpu-{phase}"
        label = f"Ext2 {name} ({block} B)"
        log = iso.parent / (name + ".log")
        print(f"START {label}", flush=True)
        start = time.monotonic()
        # Preparation may fail before QEMU writes its serial transcript.
        log.write_bytes(b"")
        try:
            yield
        except (Exception, SystemExit) as exc:
            message = f"FAIL {label} in {time.monotonic() - start:.2f}s, see {log}: {exc}"
            with log.open("a") as stream:
                print(f"\n{message}", file=stream)
            raise RuntimeError(message) from exc
        print(f"PASS {label} in {time.monotonic() - start:.2f}s", flush=True)

    with tempfile.TemporaryDirectory(dir=iso.parent) as temp:
        folder = Path(temp)
        with stage("save"):
            image = folder / f"ext2-{size}.img"
            make_ext2_image(image, size, block)
            spare = folder / "scratch.img"
            with spare.open("wb") as f:
                f.write(b"SZPONT-TEST-DISK\0")
                f.truncate(8 * 1024 * 1024)
            run(iso, machine, cpus, image, spare, block)
            verify_disk(image)
        with stage("verify"):
            limited = folder / f"inodes-{block}.img"
            with limited.open("xb") as f:
                f.truncate(8 * 1024 * 1024)
            # Two groups of 16 inodes: filling the second must skip the full first group.
            host_run(tool("mke2fs"), "-q", "-t", "ext2", "-b", str(block), "-I", "256", "-N", "32",
                     "-g", str(4 * 1024 * 1024 // block),
                     "-O", "none,filetype,sparse_super,large_file", "-E", "root_owner=0:0", limited,
                     timeout=EXT2_CHECK_TIMEOUT)
            run(iso, machine, cpus, image, limited, block, verify_only=True)
            verify_recovery(limited)
            verify_disk(image)
        with stage("retry"):
            fault = prepare_retry(image, block)
            run(iso, machine, cpus, image, block_size=block, fault=fault)
            actual = debugfs_read(image, "cat", "/szpont.txt", len(fault.expected))
            require(actual == fault.expected, "debugfs: incorrect /szpont.txt after retry")
            verify_disk(image)
            verify_scratch(spare)
        with stage("fallback"):
            with image.open("r+b") as f:
                f.seek(1024 + 58)
                f.write(b"\0\0")
            expected_size, expected_hash = image_fingerprint(image)
            run(iso, machine, cpus, image, block_size=block, fallback=True)
            actual_size, actual_hash = image_fingerprint(image)
            with image.open("rb") as f:
                f.seek(1024 + 58)
                state = f.read(2)
            require(state == b"\0\0" and actual_size == expected_size and actual_hash == expected_hash,
                    f"dirty volume was modified (state={state!r}): "
                    f"expected {expected_size} B SHA-256={expected_hash}, "
                    f"actual {actual_size} B SHA-256={actual_hash}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path)
    profiles = parser.add_mutually_exclusive_group()
    profiles.add_argument("--gpu-only", action="store_true", help="Run only the VirtIO-GPU negotiation tests")
    profiles.add_argument("--ext2-only", action="store_true", help="Run only the Ext2 disk tests")
    args = parser.parse_args(argv)
    iso = args.iso.resolve(strict=True)
    if not args.ext2_only:
        run_gpu(iso)
    if args.gpu_only:
        return
    for machine, cpus, size, block in [("pc", 1, 32, 1024), ("q35", 4, 48, 4096)]:
        if not args.ext2_only:
            run(iso, machine, cpus)
        run_ext2(iso, machine, cpus, size, block)


if __name__ == "__main__":
    main()
