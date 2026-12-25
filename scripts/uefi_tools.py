#!/usr/bin/env python3
"""Shared QEMU firmware, drive options and dependency checks."""
import argparse
from fnmatch import fnmatchcase
from functools import lru_cache
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import stat
import subprocess
import sys


IMAGE = {
    "readelf": "binutils", "sgdisk": "gdisk / gptfdisk / sgdisk", "mcopy": "mtools",
    "mkfs.fat": "dosfstools", "fsck.fat": "dosfstools",
    "mke2fs": "e2fsprogs", "e2fsck": "e2fsprogs",
}
EXT2 = {"mke2fs": "e2fsprogs", "e2fsck": "e2fsprogs", "debugfs": "e2fsprogs"}
M3_HOST = {**EXT2, "cp": "GNU coreutils", "dd": "GNU coreutils"}
GUEST = {
    "git": "git", "qemu-system-x86_64": "qemu-system-x86 / qemu-system-x86_64",
    **M3_HOST, "dumpe2fs": "e2fsprogs",
}
PARTITIONS_HOST = {**M3_HOST, "sfdisk": "util-linux (Debian/Ubuntu: fdisk)",
                   "fsck.fat": "dosfstools", "mdir": "mtools", "mcopy": "mtools"}
PARTITIONS = {**GUEST, **PARTITIONS_HOST}
UEFI = {**IMAGE, **GUEST, "mtype": "mtools"}
PROFILES = {"image": IMAGE, "ext2": EXT2, "m3-host": M3_HOST,
            "partitions-host": PARTITIONS_HOST, "partitions": PARTITIONS,
            "uefi": UEFI, "all": {**UEFI, **PARTITIONS}}

# Only allow fallback for disk utilities invoked through executable().
DISK_TOOLS = {name: PROFILES['all'][name] for name in
              (*EXT2, 'dumpe2fs', 'sgdisk', 'sfdisk', 'mkfs.fat', 'fsck.fat')}
STANDARD_PATH = os.pathsep.join(str(Path(directory).with_name(name))
                                for directory in os.defpath.split(os.pathsep)
                                for name in ("sbin", "bin"))


class DependencyError(RuntimeError):
    def __init__(self, message, *, firmware_paths=()):
        super().__init__(message)
        self.firmware_paths = firmware_paths


def input_file_stat(path, kind) -> os.stat_result:
    try:
        info = path.stat()
    except OSError as exc:
        raise DependencyError(f"not a readable {kind} file: {path}: {exc.strerror}") from exc
    if not stat.S_ISREG(info.st_mode) or not os.access(path, os.R_OK):
        raise DependencyError(f"not a readable {kind} file: {path}")
    if info.st_size == 0:
        raise DependencyError(f"empty {kind} file: {path}")
    return info


def firmware_stats(code, variables):
    by_role = {}
    errors = []
    for key, path in (("OVMF_CODE", code), ("OVMF_VARS", variables)):
        try:
            by_role[key] = input_file_stat(path, "firmware")
        except DependencyError as exc:
            errors.append(f"{key}: {exc}")
    if errors:
        raise DependencyError("; ".join(errors))
    if os.path.samestat(by_role["OVMF_CODE"], by_role["OVMF_VARS"]):
        raise DependencyError(f"OVMF_CODE ({code}) and OVMF_VARS ({variables}) refer to the same file")
    return {code: by_role["OVMF_CODE"], variables: by_role["OVMF_VARS"]}


def firmware_pair(code, variables):
    pair = Path(code), Path(variables)
    firmware_stats(*pair)
    return tuple(path.resolve(strict=True) for path in pair)


def validate_descriptor(data):
    def require(value, kind, path):
        if not isinstance(value, kind):
            expected = {dict: 'object', list: 'array', str: 'string'}[kind]
            raise DependencyError(f'{path}: expected {expected}')

    def strings(values, path):
        require(values, list, path)
        for index, value in enumerate(values):
            require(value, str, f'{path}[{index}]')

    require(data, dict, '$')
    strings(data.get('interface-types'), 'interface-types')
    strings(data.get('features', []), 'features')
    require(data.get('targets'), list, 'targets')
    for index, target in enumerate(data['targets']):
        path = f'targets[{index}]'
        require(target, dict, path)
        require(target.get('architecture'), str, f'{path}.architecture')
        strings(target.get('machines', []), f'{path}.machines')

    mapping = data.get('mapping')
    require(mapping, dict, 'mapping')
    if 'device' in mapping:
        require(mapping['device'], str, 'mapping.device')
    for key in ('executable', 'nvram-template'):
        part = mapping.get(key)
        require(part, dict, f'mapping.{key}')
        if 'format' in part:
            require(part['format'], str, f'mapping.{key}.format')


def descriptor_pair(executable, template):
    errors = []
    for role, part in (("OVMF_CODE", executable), ("OVMF_VARS", template)):
        name = part.get("filename")
        if not isinstance(name, str) or not name or not Path(name).is_absolute():
            errors.append(f"{role}: expected a non-empty absolute filename, got {name!r}")
    if errors:
        raise DependencyError("; ".join(errors))
    return firmware_pair(executable["filename"], template["filename"])


def q35_alias(qemu):
    try:
        result = subprocess.run([qemu, '-machine', 'help'], check=True, timeout=5,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                encoding='utf-8')
    except (OSError, subprocess.SubprocessError, UnicodeError):
        return None
    # Other listed versions are supported machines, not necessarily the alias.
    for line in result.stdout.splitlines():
        match = re.fullmatch(r'\s*q35\s+.*\(alias of (pc-q35-[\w.-]+)\)\s*', line)
        if match:
            return match.group(1)
    return None


def supports_q35(targets, resolve_alias):
    patterns = [pattern for target in targets if target['architecture'] == 'x86_64'
                for pattern in target.get('machines', ['*'])]
    if any(pattern in ('pc-*', 'pc-q35-*') or fnmatchcase('q35', pattern)
           for pattern in patterns):
        return True

    # Skip patterns whose literal prefix already rules out the q35 family.
    for pattern in patterns:
        prefix = re.split(r'[*?\[]', pattern, maxsplit=1)[0]
        if prefix.startswith('pc-q35-') or 'pc-q35-'.startswith(prefix):
            name = resolve_alias()
            if name is None:
                return False
            if fnmatchcase(name, pattern):
                return True
    return False


def compatible_descriptor(data, resolve_alias):
    mapping = data['mapping']
    return ('uefi' in data['interface-types'] and
            not {'secure-boot', 'requires-smm'}.intersection(data.get('features', [])) and
            mapping.get('device', 'flash') == 'flash' and
            all(mapping[key].get('format', 'raw') == 'raw' for key in ('executable', 'nvram-template')) and
            supports_q35(data['targets'], resolve_alias))


def firmware(qemu):
    code, variables = os.getenv("OVMF_CODE"), os.getenv("OVMF_VARS")
    if code is not None or variables is not None:
        if not code or not variables:
            raise DependencyError("Set both OVMF_CODE and OVMF_VARS or unset both for automatic detection")
        return firmware_pair(code, variables)

    errors = []
    if qemu:
        @lru_cache(maxsize=1)
        def resolve_alias():
            return q35_alias(qemu)

        share = Path(qemu).resolve().parent.parent / "share"
        for descriptor in sorted(share.glob("*/firmware/*.json")):
            try:
                data = json.loads(descriptor.read_text(encoding="utf-8"))
                validate_descriptor(data)
                if compatible_descriptor(data, resolve_alias):
                    mapping = data['mapping']
                    return descriptor_pair(mapping['executable'], mapping['nvram-template'])
            except (OSError, ValueError, RuntimeError) as exc:
                errors.append(f"{descriptor}: {exc}")
    errors.append("No suitable x86_64 q35 UEFI descriptor for QEMU; install ovmf / edk2-ovmf "
                  "or set OVMF_CODE and OVMF_VARS to a matching pair")
    raise DependencyError("\n".join(errors))


def qemu_path(path):
    # A leading slash rules out QEMU protocols such as file:. Keep '..' for
    # the kernel to interpret after following any intermediate symlinks.
    return str(Path(path).absolute()).replace(',', ',,')


def pflash_args(code, variables):
    return ["-drive", f"if=pflash,format=raw,readonly=on,file={qemu_path(code)}",
            "-drive", f"if=pflash,format=raw,file={qemu_path(variables)}"]


def system_drive_args(image):
    return ["-drive", f"if=none,id=system,format=raw,file={qemu_path(image)},file.locking=on"]


def system_device_args(port=0, bootindex=0):
    return ["-device", f"ide-hd,id=uefi-system,drive=system,bus=ide.{port},bootindex={bootindex},werror=report"]


def lookup(name):
    path = shutil.which(name)
    if path:
        return path, False
    return shutil.which(name, path=STANDARD_PATH), True


def executable(name):
    if name not in DISK_TOOLS:
        return name
    path, _ = lookup(name)
    if not path:
        raise DependencyError(f"{name}: not found; install {DISK_TOOLS[name]}")
    # Some debugfs commands run with cwd set to the image directory.
    return os.path.abspath(path)


def host_cc():
    return shlex.split(os.getenv("CC", "cc"))


def check_tools(profile):
    required = PROFILES[profile].copy()
    errors = []
    if profile == "m3-host" or "sfdisk" in required:
        try:
            compiler = host_cc()
            if not compiler or not compiler[0]:
                raise ValueError("empty compiler command")
            required[compiler[0]] = "host C compiler (gcc / clang; check CC)"
        except ValueError as exc:
            errors.append(f"Invalid CC: {exc}")

    paths = {}
    fallback = {}
    for name, package in required.items():
        paths[name], outside = lookup(name)
        if not paths[name]:
            errors.append(f"{name}: not found; install {package}")
        elif outside:
            directory = Path(paths[name]).parent
            if DISK_TOOLS.get(name) == package:
                fallback.setdefault(directory, []).append(name)
            else:
                errors.append(f'{name} ({package}): outside PATH; export PATH="$PATH":{shlex.quote(str(directory))}')

    for directory, names in fallback.items():
        print(f'disk tools: using {", ".join(names)} from {directory} outside PATH; '
              f'export PATH="$PATH":{shlex.quote(str(directory))}', file=sys.stderr)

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


def require_tools(profile):
    try:
        check_tools(profile)
    except DependencyError as exc:
        raise SystemExit(str(exc)) from None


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
