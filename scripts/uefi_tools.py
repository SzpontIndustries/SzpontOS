#!/usr/bin/env python3
"""Check disk image and guest test prerequisites without running host tools."""
import argparse
import json
import os
from pathlib import Path
import shlex
import shutil


IMAGE = {
    "readelf": "binutils", "sgdisk": "gdisk / gptfdisk / sgdisk", "mcopy": "mtools",
    "mkfs.fat": "dosfstools", "fsck.fat": "dosfstools",
    "mke2fs": "e2fsprogs", "e2fsck": "e2fsprogs",
}
EXT2 = {"mke2fs": "e2fsprogs", "e2fsck": "e2fsprogs", "debugfs": "e2fsprogs"}
GUEST = {
    "git": "git", "qemu-system-x86_64": "qemu-system-x86 / qemu-system-x86_64",
    **EXT2, "dumpe2fs": "e2fsprogs",
}
PARTITIONS_HOST = {**EXT2, "sfdisk": "util-linux (Debian/Ubuntu: fdisk)",
                   "fsck.fat": "dosfstools", "mdir": "mtools", "mcopy": "mtools"}
PARTITIONS = {**GUEST, **PARTITIONS_HOST}
UEFI = {**IMAGE, **GUEST, "mtype": "mtools"}
PROFILES = {"image": IMAGE, "partitions-host": PARTITIONS_HOST, "partitions": PARTITIONS,
            "uefi": UEFI, "all": {**UEFI, **PARTITIONS}}

# Search standard locations only for hints. Never silently change the caller's PATH.
STANDARD_PATH = os.pathsep.join(str(Path(directory).with_name(name))
                                for directory in os.defpath.split(os.pathsep)
                                for name in ("sbin", "bin"))


class DependencyError(RuntimeError):
    def __init__(self, message, *, firmware_paths=()):
        super().__init__(message)
        self.firmware_paths = firmware_paths


def firmware_pair(code, variables):
    pair = Path(code), Path(variables)
    errors = []
    for key, path in zip(("OVMF_CODE", "OVMF_VARS"), pair):
        if not path.is_file() or not os.access(path, os.R_OK):
            errors.append(f"{key}: not a readable firmware file: {path}")
    if errors:
        raise DependencyError("; ".join(errors))
    return tuple(path.resolve(strict=True) for path in pair)


def supports_q35(target):
    return target["architecture"] == "x86_64" and any(
        "q35" in machine or machine in ("*", "pc-*") for machine in target.get("machines", ["*"])
    )


def firmware(qemu):
    code, variables = os.getenv("OVMF_CODE"), os.getenv("OVMF_VARS")
    if code is not None or variables is not None:
        if not code or not variables:
            raise DependencyError("Set both OVMF_CODE and OVMF_VARS or unset both for automatic detection")
        return firmware_pair(code, variables)

    errors = []
    if qemu:
        share = Path(qemu).resolve().parent.parent / "share"
        for descriptor in sorted(share.glob("*/firmware/*.json")):
            try:
                data = json.loads(descriptor.read_text(encoding="utf-8"))
                if ("uefi" not in data["interface-types"] or
                        {"secure-boot", "requires-smm"}.intersection(data.get("features", [])) or
                        not any(supports_q35(t) for t in data["targets"])):
                    continue
                mapping = data["mapping"]
                parts = mapping["executable"], mapping["nvram-template"]
                if (mapping.get("device", "flash") != "flash" or
                        any(p.get("format", "raw") != "raw" for p in parts)):
                    continue
                return firmware_pair(*(p["filename"] for p in parts))
            except (OSError, ValueError, TypeError, KeyError, AttributeError, RuntimeError) as exc:
                errors.append(f"{descriptor}: {exc}")
    errors.append("No suitable x86_64 q35 UEFI descriptor for QEMU; install ovmf / edk2-ovmf "
                  "or set OVMF_CODE and OVMF_VARS to a matching pair")
    raise DependencyError("\n".join(errors))


def check_tools(profile):
    required = PROFILES[profile].copy()
    errors = []
    if "sfdisk" in required:
        try:
            compiler = shlex.split(os.getenv("CC", "cc"))
            if not compiler or not compiler[0]:
                raise ValueError("empty compiler command")
            required[compiler[0]] = "host C compiler (gcc / clang; check CC)"
        except ValueError as exc:
            errors.append(f"Invalid CC: {exc}")

    paths = {}
    for name, package in required.items():
        paths[name] = shutil.which(name)
        if not paths[name]:
            paths[name] = shutil.which(name, path=STANDARD_PATH)
            if paths[name]:
                errors.append(f"{name} ({package}): outside PATH; add {Path(paths[name]).parent} to PATH")
            else:
                errors.append(f"{name}: not found; install {package}")

    pair = None
    if profile in ("uefi", "all"):
        try:
            pair = firmware(paths["qemu-system-x86_64"])
        except (RuntimeError, OSError, ValueError) as exc:
            errors.append(f"OVMF: {exc}")
    if errors:
        # A missing host tool must not hide a firmware input from report path checks.
        candidates = pair or tuple(Path(os.environ[key]) for key in ("OVMF_CODE", "OVMF_VARS")
                                   if os.getenv(key))
        raise DependencyError(f"{profile} dependencies:\n" + "\n".join(errors), firmware_paths=candidates)
    return pair


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--profile", choices=PROFILES, default="all")
    args = parser.parse_args()
    try:
        pair = check_tools(args.profile)
    except DependencyError as exc:
        parser.exit(1, f"{exc}\n")
    print(f"OK: {args.profile}")
    if pair:
        print(f"OVMF_CODE={pair[0]}\nOVMF_VARS={pair[1]}")


if __name__ == "__main__":
    main()
