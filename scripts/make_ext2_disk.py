#!/usr/bin/env python3
"""Build a verified Ext2 image without mounting it or requiring root."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

import uefi_tools
from disk_test import EXT2_CHECK_TIMEOUT, METADATA_TIMEOUT, check_debugfs_errors, run

SKELETON = Path(__file__).resolve().parents[1] / "userland/skeleton"


def tool(name):
    # Non-root shells often omit the system sbin directories.
    path = shutil.which(name) or shutil.which(name, path=uefi_tools.STANDARD_PATH)
    if not path and shutil.which("brew"):
        prefix = run("brew", "--prefix", "e2fsprogs", text=True, stdout=subprocess.PIPE,
                     timeout=METADATA_TIMEOUT).stdout.strip()
        path = shutil.which(name, path=str(Path(prefix) / "sbin"))
    if not path:
        raise SystemExit(f"Missing {name}. Install e2fsprogs and add its sbin directory to PATH.")
    return path


def make_ext2_image(output_path, size_mib=32, block_size=1024, *, replace=False, label="SzpontHome"):
    output = Path(output_path).absolute()
    if not replace and (output.exists() or output.is_symlink()):
        raise FileExistsError(f"Refusing to replace {output}")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        image = Path(tmp) / "disk.img"
        tree = Path(tmp) / "root"
        shutil.copytree(SKELETON / "home", tree)
        owners = {}
        for row in (SKELETON / "etc/passwd").read_text().splitlines():
            name, _, uid, gid, _, home, _ = row.split(":")
            if home == f"/home/{name}":
                owners[name] = (int(uid), int(gid))
                for folder in ("Desktop", "Documents", "Downloads", "Music", "Pictures", "Videos"):
                    (tree / name / folder).mkdir(parents=True, exist_ok=True)

        (tree / "docs").mkdir()
        (tree / "docs/manual.txt").write_text("SzpontOS Documentation\nExt2 filesystem on a block device.\n")
        (tree / "test.txt").write_text("Witaj w SzpontOS na partycji ext2!\n(C) Copyright by Szpont Industries.\n")
        (tree / "szpont.txt").write_text("SzpontOS: Independent 64-bit Unix-like OS with ext2 storage!\n")
        # mke2fs -d inherits host ownership. Normalize it in the image only.
        commands = []
        for entry in sorted(tree.rglob("*")):
            rel = entry.relative_to(tree)
            uid, gid = owners.get(rel.parts[0], (0, 0))
            if rel.as_posix() == "docs/manual.txt":
                uid, gid = owners["szpont"]
            entry.chmod(0o755 if entry.is_dir() else 0o644)
            for field, value in (("uid", uid), ("gid", gid)):
                commands.append(f'set_inode_field "/{rel.as_posix()}" {field} {value}\n')

        with image.open("xb") as f:
            f.truncate(size_mib * 1024 * 1024)
        run(tool("mke2fs"), "-q", "-t", "ext2", "-b", str(block_size), "-I", "256",
            "-O", "none,filetype,sparse_super,large_file", "-E", "root_owner=0:0",
            "-L", label, "-d", tree, image, timeout=EXT2_CHECK_TIMEOUT)
        result = run(tool("debugfs"), "-w", "-f", "-", image, input="".join(commands),
                     text=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=EXT2_CHECK_TIMEOUT)
        try:
            check_debugfs_errors(result.stderr, "-w")
        except RuntimeError as exc:
            raise SystemExit(str(exc)) from exc
        run(tool("e2fsck"), "-fn", image, timeout=EXT2_CHECK_TIMEOUT)
        if replace:
            image.replace(output)
        else:
            # Publish only a complete image, without clobbering a concurrent creator.
            os.link(image, output)
    print(f"[EXT2] {output} ({size_mib} MiB, {block_size} B)")


def prepare_home_disk(path, size_mib=32, block_size=1024):
    disk = Path(path).expanduser().resolve()
    build = (SKELETON.parents[1] / "build").resolve()
    if build == disk or build in disk.parents:
        raise SystemExit("Keep the persistent home disk outside build/ (make clean removes it).")
    if not disk.exists():
        try:
            make_ext2_image(disk, size_mib, block_size)
        except FileExistsError:
            if not disk.is_file():
                raise
    if not disk.is_file():
        raise SystemExit(f"Not a regular disk image: {disk}")
    with disk.open("rb") as file:
        file.seek(1024)
        sb = file.read(136)
    if sb[56:58] != b"\x53\xef" or sb[120:136].split(b"\0", 1)[0] != b"SzpontHome":
        raise SystemExit(f"Expected an Ext2 image labelled SzpontHome: {disk}")
    return disk


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", nargs="?", default="build/disk.img")
    parser.add_argument("--size-mib", type=int, default=32)
    parser.add_argument("--block-size", type=int, choices=(1024, 2048, 4096), default=1024)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--home", action="store_true", help="Create once or reuse a persistent SzpontHome image")
    mode.add_argument("--replace-template", action="store_true", help="Regenerate the disposable build template")
    args = parser.parse_args()
    if args.size_mib < 8:
        parser.error("--size-mib must be at least 8")
    if args.home:
        prepare_home_disk(args.output, args.size_mib, args.block_size)
    else:
        make_ext2_image(args.output, args.size_mib, args.block_size, replace=args.replace_template)
