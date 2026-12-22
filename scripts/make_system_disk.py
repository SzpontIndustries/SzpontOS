#!/usr/bin/env python3
"""Build and verify a new GPT/UEFI system image without mounts or root privileges."""
import argparse
import errno
import io
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import struct
import subprocess
import tarfile
import tempfile
import uuid
import zlib

from make_initramfs import fix_ownership
from uefi_tools import check_tools
from verify_rootfs import target_path, verify_rootfs

MIB = 1024 * 1024
BLOCK = 4096
MAX_VOLUME = 1024 * 32768 * BLOCK
MAX_FILE = min((12 + 1024 + 1024 * 1024) * BLOCK, 2**32 - 1)
ROOT = Path(__file__).resolve().parents[1]


def run(name, *args, **kwargs):
    return subprocess.run([name, *map(str, args)], check=True, **kwargs)


def validate_tree(root):
    """Reject files outside Ext2 limits and check every ELF's DT_NEEDED list."""
    seen = set()
    entries = sorted(root.rglob("*"))
    for path in entries:
        rel = path.relative_to(root)
        st = path.lstat()
        if any(len(part.encode()) > 255 for part in rel.parts):
            raise RuntimeError(f"Ext2 filename exceeds 255 bytes: {rel}")
        if path.is_symlink():
            target_path(root, str(rel))  # detect cycles; dangling links are valid
            continue
        if not (stat.S_ISREG(st.st_mode) or stat.S_ISDIR(st.st_mode)):
            raise RuntimeError(f"Unsupported rootfs entry: {rel}")
        if not stat.S_ISREG(st.st_mode):
            continue
        if st.st_size > MAX_FILE:
            raise RuntimeError(f"File exceeds the kernel Ext2 limit ({MAX_FILE} bytes): {rel}")
        inode = (st.st_dev, st.st_ino)
        if inode in seen:
            continue
        seen.add(inode)
        with path.open("rb") as file:
            header = file.read(20)
        if header[:4] != b"\x7fELF":
            continue
        if len(header) != 20 or header[4:6] != b"\x02\x01" or header[18:20] != b"\x3e\0":
            raise RuntimeError(f"Expected a little-endian x86_64 ELF: {rel}")
        dynamic = run("readelf", "-dW", path, stdout=subprocess.PIPE, text=True).stdout
        for needed in re.findall(r"\(NEEDED\).*?\[([^\]]+)\]", dynamic):
            if "/" in needed or not any(target_path(root, f"{lib}/{needed}").is_file() for lib in ("lib", "usr/lib")):
                raise RuntimeError(f"/{rel}: missing DT_NEEDED library {needed} in /lib or /usr/lib")
    return entries


def add_text(archive, name, text, mode=0o644):
    data = text.encode()
    info = tarfile.TarInfo(name)
    info.size, info.mode = len(data), mode
    info.uname = info.gname = "root"
    archive.addfile(info, io.BytesIO(data))


def system_archive(root, output, fstab, home=False):
    """Use the initramfs metadata policy and preserve symbolic and hard links."""
    with tarfile.open(output, "w", format=tarfile.PAX_FORMAT) as archive:
        for path in sorted((root / "home" if home else root).rglob("*")):
            name = path.relative_to(root).as_posix()
            if name == "etc/fstab":
                continue
            info = fix_ownership(archive.gettarinfo(path, arcname=name))
            if home:
                info.name = info.name.removeprefix("home/")
                if info.islnk():
                    info.linkname = info.linkname.removeprefix("home/")
            if info.isreg():
                with path.open("rb") as file:
                    archive.addfile(info, file)
            else:
                archive.addfile(info)
        if not home:
            existing = {p.name for p in root.iterdir()}
            for name in ("rescue", "newroot", "run"):
                if name not in existing:
                    info = tarfile.TarInfo(name)
                    info.type, info.mode = tarfile.DIRTYPE, 0o755
                    archive.addfile(fix_ownership(info))
            add_text(archive, "etc/fstab", fstab)


def ext2_image(path, archive, size_mib, label, fsuuid):
    with path.open("xb") as file:
        file.truncate(size_mib * MIB)
    run("mke2fs", "-q", "-t", "ext2", "-b", BLOCK, "-g", 32768, "-I", 256,
        "-O", "none,filetype,sparse_super,large_file", "-E", "root_owner=0:0",
        "-U", fsuuid, "-L", label, "-d", archive, path)
    # In particular, never accept a formatter's host-dependent default features.
    with path.open("rb") as file:
        file.seek(1024)
        sb = file.read(136)
    blocks = struct.unpack_from("<I", sb, 4)[0]
    per_group = struct.unpack_from("<I", sb, 32)[0]
    if (sb[56:60] != b"\x53\xef\x01\0" or struct.unpack_from("<I", sb, 24)[0] != 2 or
            not per_group or (blocks + per_group - 1) // per_group > 1024 or
            struct.unpack_from("<III", sb, 92) != (0, 2, 3) or blocks * BLOCK != size_mib * MIB):
        raise RuntimeError(f"Unsupported Ext2 geometry/features: {path.name}")
    run("e2fsck", "-fn", path)


def rescue_archive(root, output):
    bins = ("init", "sh", "cat", "chmod", "df", "hostname", "ls", "mkdir", "mount", "umount", "poweroff", "reboot", "sync", "uname")
    # Dependencies are selected recursively, including library symlink targets.
    files = {f"bin/{name}" for name in bins}
    files.update(f"etc/{name}" for name in ("profile", "shrc", "passwd", "group", "rc.shutdown"))
    for path in ("lib/libc.so", "lib/libm.so"):
        files.add(path)
    pending = list(files)
    while pending:
        name = pending.pop()
        path = root / name
        if path.is_symlink():
            resolved = target_path(root, name).relative_to(root).as_posix()
            if resolved not in files:
                files.add(resolved)
                pending.append(resolved)
        elif path.is_file():
            with path.open("rb") as file:
                if file.read(4) != b"\x7fELF":
                    continue
            dynamic = run("readelf", "-dW", path, stdout=subprocess.PIPE, text=True).stdout
            for lib in re.findall(r"\(NEEDED\).*?\[([^\]]+)\]", dynamic):
                dependency = next((f"{base}/{lib}" for base in ("lib", "usr/lib") if target_path(root, f"{base}/{lib}").is_file()), None)
                if dependency is None:
                    raise RuntimeError(f"Rescue /{name}: missing {lib}")
                if dependency not in files:
                    files.add(dependency)
                    pending.append(dependency)
        else:
            raise RuntimeError(f"Missing rescue file: /{name}")
    directories = {"bin", "dev", "etc", "etc/rc.d", "home", "home/szpont", "lib", "mnt", "newroot", "proc", "run", "sys", "tmp", "usr", "usr/bin", "usr/tbin", "var", "var/run", "var/log", "root"}
    for name in files:
        directories.update(str(p) for p in PurePosixPath(name).parents if str(p) != ".")
    with tarfile.open(output, "w", format=tarfile.USTAR_FORMAT) as archive:
        for name in sorted(directories):
            info = tarfile.TarInfo(name)
            info.type, info.mode = tarfile.DIRTYPE, 0o755
            archive.addfile(fix_ownership(info))
        for name in sorted(files):
            archive.add(root / name, arcname=name, recursive=False, filter=fix_ownership)
        add_text(archive, "etc/rc", '#!/bin/sh\necho "SzpontOS UEFI rescue: system partition is available under /dev; mount it at /mnt."\n', 0o755)
        add_text(archive, "etc/rc.conf", 'x11_enable="NO"\n')
        # The current console also receives COM1. Use one session until the
        # independent-terminal work lands, avoiding competing serial readers.
        add_text(archive, "etc/ttys", 'console "/bin/sh" xterm-256color on secure\n')
        add_text(archive, "etc/fstab", "# Rescue starts with all disk filesystems unmounted.\n")


def sparse_copy(source, destination, offset):
    """Copy data extents, retaining holes in multi-GiB installation images."""
    with source.open("rb") as file:
        size = source.stat().st_size
        position = 0
        while position < size:
            try:
                start = os.lseek(file.fileno(), position, os.SEEK_DATA)
                end = min(os.lseek(file.fileno(), start, os.SEEK_HOLE), size)
            except OSError as exc:
                if exc.errno == errno.ENXIO:
                    break
                if exc.errno not in (errno.EINVAL, errno.ENOTSUP):
                    raise
                start, end = position, size
            except AttributeError:
                start, end = position, size
            file.seek(start)
            while start < end:
                data = file.read(min(MIB, end - start))
                if not data:
                    raise RuntimeError(f"Short read: {source}")
                if data.strip(b"\0"):
                    destination.seek(offset + start)
                    destination.write(data)
                start += len(data)
            position = end


def verify_gpt(image):
    """Check both GPT headers and tables before using any advertised offsets."""
    size = image.stat().st_size // 512
    headers, tables = [], []
    with image.open("rb") as file:
        mbr = file.read(512)
        if mbr[510:] != b"\x55\xaa" or mbr[450] != 0xee:
            raise RuntimeError("Missing protective MBR")
        for lba, alternate in ((1, size - 1), (size - 1, 1)):
            file.seek(lba * 512)
            header = bytearray(file.read(512))
            length, expected = struct.unpack_from("<II", header, 12)
            struct.pack_into("<I", header, 16, 0)
            if (header[:8] != b"EFI PART" or length != 92 or zlib.crc32(header[:length]) != expected or
                    struct.unpack_from("<QQ", header, 24) != (lba, alternate)):
                raise RuntimeError("Invalid GPT header")
            table_lba, count, stride, crc = struct.unpack_from("<QIII", header, 72)
            if count != 128 or stride != 128 or table_lba not in (2, size - 33):
                raise RuntimeError("Unexpected GPT table geometry")
            file.seek(table_lba * 512)
            table = file.read(count * stride)
            if zlib.crc32(table) != crc:
                raise RuntimeError("Invalid GPT table CRC")
            headers.append(header)
            tables.append(table)
    if tables[0] != tables[1] or headers[0][40:72] != headers[1][40:72]:
        raise RuntimeError("GPT copies disagree")
    first, last = struct.unpack_from("<QQ", headers[0], 40)
    parts = []
    for index in range(128):
        entry = tables[0][index * 128:(index + 1) * 128]
        if entry[:16] == bytes(16):
            continue
        start, end = struct.unpack_from("<QQ", entry, 32)
        if start < first or end > last or start > end or any(start <= p["end"] and p["start"] <= end for p in parts):
            raise RuntimeError("Invalid GPT partition range")
        parts.append({"number": index + 1, "start": start, "end": end,
                      "partuuid": str(uuid.UUID(bytes_le=entry[16:32])), "type": str(uuid.UUID(bytes_le=entry[:16]))})
    return parts


def build_image(rootfs, kernel, limine, output, *, profile="desktop", root_mib=8192, esp_mib=512, home_mib=0):
    rootfs, kernel, limine, output = map(lambda p: Path(p).absolute(), (rootfs, kernel, limine, output))
    if output.exists() or output.is_symlink():
        raise FileExistsError(f"Refusing to replace {output}; choose a new image path")
    for name, size in (("root", root_mib), ("home", home_mib)):
        if (name == "home" and size == 0):
            continue
        if size < 32 or size * MIB > MAX_VOLUME:
            raise ValueError(f"{name} must be 32..{MAX_VOLUME // MIB} MiB (kernel Ext2 limit)")
    if esp_mib < 64 or esp_mib > 4096:
        raise ValueError("ESP must be 64..4096 MiB for FAT32")
    if profile not in ("desktop", "cli"):
        raise ValueError("profile must be desktop or cli")
    check_tools("image")
    if verify_rootfs(str(rootfs), cli=profile == "cli"):
        raise RuntimeError("Incomplete rootfs")
    validate_tree(rootfs)
    if not kernel.is_file() or not (limine / "BOOTX64.EFI").is_file():
        raise RuntimeError("Missing kernel or Limine BOOTX64.EFI")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="system-image-", dir=output.parent) as tmp:
        folder = Path(tmp)
        image = folder / "system.img"
        sizes = [esp_mib, root_mib] + ([home_mib] if home_mib else [])
        with image.open("xb") as file:
            file.truncate((sum(sizes) + 2) * MIB)
        ids = [str(uuid.uuid4()) for _ in sizes]
        arguments = ["--clear", f"--disk-guid={uuid.uuid4()}"]
        start = 2048
        for index, size in enumerate(sizes, 1):
            end = start + size * 2048 - 1
            arguments += [f"--new={index}:{start}:{end}", f"--typecode={index}:{'ef00' if index == 1 else '8300'}",
                          f"--partition-guid={index}:{ids[index - 1]}", f"--change-name={index}:{('SzpontESP', 'SzpontRoot', 'SzpontHome')[index - 1]}"]
            start = end + 1
        run("sgdisk", *arguments, image, stdout=subprocess.DEVNULL)
        partitions = verify_gpt(image)
        fstab = f"# SzpontOS installed filesystems\nPARTUUID={ids[1]} / ext2 rw 0 1\n"
        if home_mib:
            fstab += f"PARTUUID={ids[2]} /home ext2 rw 0 2\n"
        system_archive(rootfs, folder / "root.tar", fstab)
        ext2_image(folder / "root.img", folder / "root.tar", root_mib, "SzpontRoot", str(uuid.uuid4()))
        if home_mib:
            system_archive(rootfs, folder / "home.tar", "", home=True)
            ext2_image(folder / "home.img", folder / "home.tar", home_mib, "SzpontHome", str(uuid.uuid4()))
        tree = folder / "esp-tree"
        (tree / "EFI/BOOT").mkdir(parents=True)
        (tree / "boot/limine").mkdir(parents=True)
        shutil.copyfile(limine / "BOOTX64.EFI", tree / "EFI/BOOT/BOOTX64.EFI")
        shutil.copyfile(kernel, tree / "boot/szpontos-kernel")
        rescue_archive(rootfs, tree / "boot/initramfs.tar")
        config = ("timeout: 0\nserial: yes\n\n/SzpontOS\n    protocol: limine\n"
                  "    resolution: 1280x800x32\n    kernel_path: boot():/boot/szpontos-kernel\n"
                  "    module_path: boot():/boot/initramfs.tar\n"
                  f"    cmdline: root=PARTUUID={ids[1]} rootfstype=ext2 rw\n")
        config += ("\n/SzpontOS rescue\n    protocol: limine\n    resolution: 1280x800x32\n"
                   "    kernel_path: boot():/boot/szpontos-kernel\n    module_path: boot():/boot/initramfs.tar\n"
                   "    cmdline: rescue\n")
        (tree / "boot/limine/limine.conf").write_text(config)
        esp = folder / "esp.img"
        with esp.open("xb") as file:
            file.truncate(esp_mib * MIB)
        run("mkfs.fat", "-F", 32, "-n", "SZPONTESP", esp, stdout=subprocess.DEVNULL)
        run("mcopy", "-i", esp, "-s", tree / "EFI", tree / "boot", "::/")
        run("fsck.fat", "-n", esp)
        with image.open("r+b") as file:
            for part, source in zip(partitions, [esp, folder / "root.img"] + ([folder / "home.img"] if home_mib else [])):
                sparse_copy(source, file, part["start"] * 512)
            file.flush()
            os.fsync(file.fileno())
        verify_gpt(image)
        run("sgdisk", "--verify", image)
        # Publish atomically and without replacing a concurrent creator or disk.
        os.link(image, output)
    print(f"[UEFI] {output} ({sum(sizes) + 2} MiB); root PARTUUID={ids[1]}")
    return partitions


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--rootfs", type=Path, default=ROOT / "build/rootfs")
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/szpontos-kernel")
    parser.add_argument("--limine", type=Path, default=ROOT / "limine-bin")
    parser.add_argument("--profile", choices=("desktop", "cli"), default="desktop")
    parser.add_argument("--root-mib", type=int, default=8192)
    parser.add_argument("--esp-mib", type=int, default=512)
    parser.add_argument("--home-mib", type=int, default=0)
    args = parser.parse_args()
    try:
        build_image(args.rootfs, args.kernel, args.limine, args.output, profile=args.profile,
                    root_mib=args.root_mib, esp_mib=args.esp_mib, home_mib=args.home_mib)
    except (RuntimeError, ValueError, OSError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"system image: {exc}\n")


if __name__ == "__main__":
    main()
