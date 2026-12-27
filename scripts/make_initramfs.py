#!/usr/bin/env python3
"""
Generator archiwum Initramfs w standardowym formacie USTAR dla SzpontOS.
Pakuje zawartość katalogu źródłowego (np. userland/rootfs/) do pojedynczego pliku tar,
z automatyczną optymalizacją rozmiaru:
- usunięcie niepotrzebnych archiwów statycznych (*.a) z /lib
- deduplikacja bibliotek .so i pomocników Git za pomocą dowiązań symbolicznych (symlinks)
- strippowanie symboli debugowania ze wszystkich binariów ELF i bibliotek współdzielonych
"""

import argparse
import hashlib
from pathlib import Path
import sys
import tempfile
import os
import glob
import shutil
import subprocess
import tarfile
import io
import struct
import zlib

from rescue_archive import add_boot_dirs, fix_ownership, rescue_archive
from verify_rootfs import INTERPRETER, verify_elf_tree, verify_rootfs

INSTALLER_DIR = 'szpontinstall'
# install_gpt.c: 512 MiB ESP. Reserve 4 MiB for both FATs, reserved
# sectors (including 4Kn), directories and Limine configuration.
ESP_BUDGET = (512 - 4) * 1024 * 1024


def installer_payload(root, kernel, efi):
    """Return the exact bytes to append, never staging files in the rootfs."""
    assets = {}
    remaining = ESP_BUDGET
    with tempfile.TemporaryDirectory() as tmp:
        rescue = Path(tmp) / 'initramfs.tar'
        for name, path in (('szpontos-kernel', kernel), ('BOOTX64.EFI', efi), ('initramfs.tar', rescue)):
            if path == rescue:
                rescue_archive(root, rescue)
            if not path.is_file() or not path.stat().st_size:
                raise RuntimeError(f'Missing or empty installer asset: {path}')
            size = path.stat().st_size
            remaining -= (size + 4095) & ~4095
            if remaining < 0:
                raise RuntimeError(f'Installer payload exceeds ESP budget ({ESP_BUDGET} bytes) at {name}')
            assets[name] = path.read_bytes()
            if len(assets[name]) != size:
                raise RuntimeError(f'Installer asset changed during packaging: {path}')

    elf = assets['szpontos-kernel']
    if len(elf) < 64 or elf[:6] != b'\x7fELF\x02\x01' or elf[18:20] != b'\x3e\0':
        raise RuntimeError(f'Invalid x86_64 installer kernel ELF: {kernel}')
    loader = assets['BOOTX64.EFI']
    pe = int.from_bytes(loader[60:64], 'little')
    if (loader[:2] != b'MZ' or loader[pe:pe+6] != b'PE\0\0\x64\x86' or
            loader[pe+24:pe+26] != b'\x0b\x02' or loader[pe+92:pe+94] != b'\x0a\0'):
        raise RuntimeError(f'Invalid x86_64 EFI application: {efi}')

    # SZBOOT01: LE count and CRC32 of fixed records (NUL-padded basename,
    # byte length, CRC32). Only the three assets are copied onto the ESP.
    records = b''.join(struct.pack('<32sII', name.encode(), len(data), zlib.crc32(data))
                       for name, data in assets.items())
    identity = b''.join(hashlib.blake2b(data, digest_size=32).digest() for data in assets.values())
    assets['inventory'] = struct.pack('<8sII', b'SZBOOT01', len(assets), zlib.crc32(records)) + records
    assets['boot.id'] = identity
    return assets


RUNTIME_DIRS = (b'dev', b'proc', b'sys', b'tmp', b'run', b'rescue', b'mnt', b'var/run')
# Xorg overwrites and unlinks its compiled keymap during live startup. Logs
# likewise belong to the running system; only the directories are installable.
VOLATILE_PREFIXES = (b'var/lib/xkb/', b'var/log/')
RUNTIME_PREFIXES = tuple(d + b'/' for d in RUNTIME_DIRS) + VOLATILE_PREFIXES
GENERATED_FILES = (b'etc/fstab', b'etc/szpontinstall.commit', b'etc/szpontinstall.boot', b'etc/passwd', b'etc/shadow',
                   b'etc/group', b'etc/sudoers', b'etc/hostname', b'etc/environment',
                   b'etc/timezone', b'etc/localtime', b'etc/X11/xorg.conf', b'etc/X11/xorg-sw.conf')
MANIFEST = 'etc/szpontinstall.manifest'
CLI_MANIFEST = 'cli.manifest'
DEPLOYMENT_RECORD = struct.Struct('<IIHHHc256s104sx')


def validate_library(entries, library):
    """Mirror install_deploy.c using only the selected guest records."""
    path = target = library
    seen = set()

    def reject(reason):
        raise ValueError(f'invalid required manifest entry {os.fsdecode(library)}: '
                         f'target {os.fsdecode(target)} (/{os.fsdecode(path)}): {reason}')

    while True:
        parts = path.split(b'/')
        for i in range(len(parts)):
            item = entries.get(b'/'.join(parts[:i + 1]))
            if not item:
                reject('missing target' if path else 'directory target')
            if not item.isdir():
                break
            if item.uid != 0 or item.gid != 0 or item.mode & 0o022:
                reject('unsafe directory metadata')
        else:
            reject('directory target')
        if item.isfile():
            if i + 1 < len(parts):
                reject('not a directory')
            if not item.size:
                reject('empty file')
            if library == INTERPRETER.encode() and not item.mode & 0o001:
                reject('interpreter is not executable')
            if item.uid != 0 or item.gid != 0 or item.mode & 0o022:
                reject('unsafe library metadata')
            return
        target = os.fsencode(item.linkname)
        if path in seen:
            reject('symlink cycle')
        if len(seen) == 16:
            reject('too many symlinks')
        seen.add(path)
        parent = [] if target.startswith(b'/') else parts[:i]
        expanded = b'/'.join(parent + [target] + parts[i + 1:])
        if len(expanded) >= 256:
            reject('path too long')
        normalized = []
        for part in expanded.split(b'/'):
            if part == b'..':
                if not normalized:
                    reject('escapes root')
                normalized.pop()
            elif part not in (b'', b'.'):
                normalized.append(part)
        path = b'/'.join(normalized)


def validate_deployment(members):
    """Check sorted SZDEP001 entries before opening any source file."""
    entries = {}
    previous = b''
    for item in members:
        path = os.fsencode(item.name)
        parts = path.split(b'/')
        # /install occupies one of the VFS's 64 path components.
        if (path <= previous or b'\0' in path or len(b'/install/' + path) >= 256 or
                len(parts) > 63 or any(part in (b'', b'.', b'..') or len(part) >= 128 for part in parts)):
            raise ValueError(f'invalid or duplicate install path: {item.name!r}')
        parent = path.rpartition(b'/')[0]
        if parent and (parent not in entries or not entries[parent].isdir()):
            raise ValueError(f'missing or invalid install parent: {item.name}')
        if path in GENERATED_FILES or path == MANIFEST.encode() or path.startswith(RUNTIME_PREFIXES):
            raise ValueError(f'reserved install path: {item.name}')
        if item.issym() or item.islnk():
            link = os.fsencode(item.linkname)
            if not link or b'\0' in link or len(link) >= 104:
                raise ValueError(f'invalid install link: {item.name}')
        elif not (item.isdir() or item.isfile()):
            raise ValueError(f'unsupported install entry: {item.name}')
        if not 0 <= item.size <= (0xffffffff if item.isfile() else 0):
            raise ValueError(f'invalid install size: {item.name}')
        entries[path] = item
        previous = path
    if len(entries) > 32768:
        raise ValueError('too many install entries')
    for path in RUNTIME_DIRS:
        if path not in entries or not entries[path].isdir():
            raise ValueError(f'missing or invalid install directory: {os.fsdecode(path)}')
    for path in (b'etc', b'bin', b'bin/init', b'bin/login'):
        item = entries.get(path)
        if not item or (path in (b'etc', b'bin') and not item.isdir()):
            raise ValueError(f'missing or invalid install entry: {os.fsdecode(path)}')
        if item.uid != 0 or item.gid != 0:
            raise ValueError(f'{item.name}: expected root:root, got UID {item.uid}, GID {item.gid}')
        if item.mode & 0o022:
            raise ValueError(f'{item.name}: group or other write access in mode {item.mode:04o}')
    for path in (b'lib/libc.so', b'lib/libm.so', b'lib/libszpontaccounts.so', b'lib/libszpontinstall.so'):
        validate_library(entries, path)
    validate_library(entries, INTERPRETER.encode())
    for path in (b'bin/init', b'bin/login', b'bin/sh', b'etc/rc', b'etc/ttys'):
        item = entries.get(path)
        if (not item or item.isdir() or
                (path.startswith(b'bin/') and not (item.isfile() and item.size and item.mode & 0o111))):
            raise ValueError(f'missing or invalid required install entry: {os.fsdecode(path)}')


def deployment_members(members):
    # Leave live state and stale disk identities out of the target tree.
    selected = []
    for item in members:
        path = os.fsencode(item.name)
        if path.startswith(RUNTIME_PREFIXES) or path.startswith(b'home/') or (path in GENERATED_FILES and item.isfile()):
            continue
        selected.append(item)
    selected.sort(key=lambda item: os.fsencode(item.name))
    validate_deployment(selected)
    return selected


def deployment_record(source_dir, item):
    link = b''
    crc = 0
    if item.isdir():
        kind = b'd'
    elif item.issym() or item.islnk():  # initramfs exposes both as links
        kind = b'l'
        link = os.fsencode(item.linkname)
    else:
        kind = b'f'
        with open(os.path.join(source_dir, item.name), 'rb') as src:
            while chunk := src.read(65536):
                crc = zlib.crc32(chunk, crc)
    return DEPLOYMENT_RECORD.pack(item.size, crc, item.mode & 0o7777,
                                  item.uid, item.gid, kind, os.fsencode(item.name), link)


def assemble_manifest(records):
    """SZDEP001: little-endian count, CRC32, then sorted install_deploy records."""
    count = len(records) // DEPLOYMENT_RECORD.size
    return struct.pack('<8sII', b'SZDEP001', count, zlib.crc32(records)) + records


def install_zone_catalog(root):
    import re
    from importlib import resources
    from zoneinfo import TZPATH, ZoneInfo, available_timezones

    names = available_timezones() - {'localtime', 'posixrules'}
    required = {'UTC', 'Europe/Warsaw', 'Europe/London', 'America/New_York',
                'Asia/Kolkata', 'Australia/Sydney'}
    if not required <= names or len(names) > 4096:
        raise RuntimeError('Incomplete IANA database; install tzdata or set PYTHONTZPATH')
    records = bytearray()
    target = root / 'usr/share/zoneinfo'
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
        tree = Path(tmp) / 'zoneinfo'
        for name in sorted(names):
            if not re.fullmatch(r'[A-Za-z0-9_+-]+(?:/[A-Za-z0-9_+-]+)*', name) or len(name) >= 48:
                raise RuntimeError(f'Invalid zone name: {name}')
            for base in map(Path, TZPATH):
                source = base / name
                if not source.is_file():
                    continue
                if not source.resolve().is_relative_to(base.resolve()):
                    raise RuntimeError(f'Zone alias escapes tzdata: {name}')
                break
            else:
                source = resources.files('tzdata.zoneinfo').joinpath(*name.split('/'))
            data = source.read_bytes()
            if not 44 <= len(data) <= 16384:
                raise RuntimeError(f'Unsupported TZif size: {name}')
            ZoneInfo.from_file(io.BytesIO(data), key=name)
            dest = tree / name
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(data)
            records.extend(struct.pack('<48sI', name.encode('ascii'), zlib.crc32(data)))
        (tree / 'zones.idx').write_bytes(struct.pack('<4sI', b'TZ01', zlib.crc32(records)) + records)
        for path in [tree, *tree.rglob('*')]:
            path.chmod(0o755 if path.is_dir() else 0o644)
            os.utime(path, (0, 0))
        if target.exists():
            shutil.rmtree(target)
        tree.rename(target)


def install_regional_assets(root):
    install_zone_catalog(root)
    # The live session also supports the system profile. Disk deployment
    # regenerates this file from the selected zone, never from the live clock.
    with tempfile.TemporaryDirectory(dir=root / 'etc') as tmp:
        local = Path(tmp) / 'localtime'
        shutil.copy2(root / 'usr/share/zoneinfo/UTC', local)
        local.replace(root / 'etc/localtime')
    for name, accel, shadow in (('xorg.conf', b'glamor', b'false'), ('xorg-sw.conf', b'none', b'true')):
        data = (root / 'etc/X11' / name).read_bytes()
        if len(data) >= 4096 or data.count(b'Option "XkbLayout" "us"') != 1:
            raise RuntimeError(f'Invalid XKB template: {name}')
        lines = [line.split() for line in data.splitlines()]
        for key, value in ((b'AccelMethod', accel), (b'ShadowFB', shadow), (b'kmsdev', b'/dev/dri/card0')):
            options = [line[2:] for line in lines if line[:2] == [b'Option', b'"' + key + b'"']]
            if options != [[b'"' + value + b'"']]:
                raise RuntimeError(f'{name}: expected a single {key.decode()}={value.decode()} option')
        dest = root / 'usr/share/szpontinstall' / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(data)
        dest.chmod(0o644)
    for name in ('rules/base', 'symbols/us', 'symbols/pl', 'symbols/pc', 'keycodes/evdev', 'types/complete', 'compat/complete'):
        if not (root / 'usr/share/X11/xkb' / name).is_file():
            raise RuntimeError(f'Missing XKB resource: {name}')


def cli_members(members):
    """Reuse live files, but omit startx (PID 1's desktop trigger) and GUI packages."""
    commands = 'init login sh cat chmod chown date df dmesg hostname ifconfig kill ls mkdir mount poweroff ps reboot rm sleep sync touch umount uname'
    programs = {'bin/' + command for command in commands.split()}
    # Keep zsh and its wide-character terminal runtime together on disk.
    programs.update(('bin/zsh', 'usr/bin/zsh', 'usr/lib/libncursesw.so.6', 'usr/lib/libncursesw.so'))
    # Desktop tests depend on additional graphical libraries.
    programs.update('usr/tbin/' + name for name in (
        'blockcheck', 'compattest', 'corecheck', 'epolltest', 'eventfdtest', 'eventpollcheck',
        'ext2writecheck', 'homecheck', 'inotifytest', 'kqueuetest', 'processcheck', 'ptytest',
        'sharedcheck', 'shmtest', 'signalfdtest', 'sysfstest', 'threadtest', 'timerfdtest',
        'tmpfstest', 'unixtest'))
    programs.update(('usr/bin/env', 'usr/bin/head', 'usr/bin/grep', 'sbin/ldconfig'))
    programs.update(('usr/bin/free', 'usr/bin/killall', 'usr/bin/rename', 'usr/bin/szpontinstall', 'usr/bin/sudo'))
    programs.update('usr/bin/' + name for name in ('passwd', 'useradd', 'userdel', 'groupadd', 'id'))
    for item in members:
        if (item.name in programs or item.name in ('usr/share/X11', 'usr/share/X11/xkb') or
                item.name.startswith(('lib/', 'etc/', 'home/', 'usr/share/zoneinfo', 'usr/share/terminfo',
                                      'usr/share/xkeyboard-config-2', 'usr/share/szpontinstall'))):
            yield item
        elif item.isdir() and (not item.name.startswith('usr/') or item.name in ('usr/bin', 'usr/lib', 'usr/sbin', 'usr/tbin', 'usr/share')):
            yield item


def deployment_manifests(source_dir, members, *, full_iso):
    selected = deployment_members(members)
    verify_elf_tree(Path(source_dir), {item.name for item in selected})
    cli_names = set()
    if full_iso:
        subset = list(cli_members(selected))
        validate_deployment(subset)
        cli_names = {item.name for item in subset}
        verify_elf_tree(Path(source_dir), cli_names)

    records = bytearray()
    cli_records = bytearray()
    for item in selected:
        record = deployment_record(source_dir, item)
        records.extend(record)
        if item.name in cli_names:
            cli_records.extend(record)
    return assemble_manifest(records), assemble_manifest(cli_records) if full_iso else None


def deployment_manifest(source_dir, members):
    return deployment_manifests(source_dir, members, full_iso=False)[0]


def optimize_rootfs(source_dir):
    """Optymalizuje rozmiar rootfs przed pakowaniem do initramfs."""
    print(f"[*] Optymalizacja rozmiaru rootfs: {source_dir}")

    # 1. Usuń archiwa statyczne (*.a) z lib/ oraz usr/lib/
    for lib_subdir in ["lib", os.path.join("usr", "lib")]:
        for a in glob.glob(os.path.join(source_dir, lib_subdir, "*.a")):
            print(f"  [-] Usunięto zbędne archiwum statyczne: {os.path.basename(a)}")
            try:
                os.remove(a)
            except OSError:
                pass

    # 2. Deduplikacja bibliotek dzielonych (.so) w lib/ oraz usr/lib/
    for lib_subdir in ["lib", os.path.join("usr", "lib")]:
        lib_dir = os.path.join(source_dir, lib_subdir)
        if os.path.isdir(lib_dir):
            for f in os.listdir(lib_dir):
                full = os.path.join(lib_dir, f)
                if os.path.islink(full) or not os.path.isfile(full):
                    continue
                if f.endswith(".so"):
                    matches = [m for m in os.listdir(lib_dir) if m.startswith(f + ".") and os.path.isfile(os.path.join(lib_dir, m)) and not os.path.islink(os.path.join(lib_dir, m)) and not m.endswith(".p")]
                    if matches:
                        target = matches[0]
                        os.remove(full)
                        os.symlink(target, full)
                        print(f"  [SYM] {lib_subdir}/{f} -> {target}")

    # 3. Deduplikacja pomocników Git w usr/libexec/git-core i /bin
    git_core = os.path.join(source_dir, "usr", "libexec", "git-core")
    if os.path.isdir(git_core):
        base_http = os.path.join(git_core, "git-remote-http")
        if os.path.isfile(base_http):
            for name in ["git-remote-https", "git-remote-ftp", "git-remote-ftps", "git-http-fetch"]:
                p = os.path.join(git_core, name)
                if os.path.isfile(p) and not os.path.islink(p):
                    os.remove(p)
                    os.symlink("git-remote-http", p)
                    print(f"  [SYM] git-core/{name} -> git-remote-http")

    bin_dir = os.path.join(source_dir, "bin")
    if os.path.isdir(bin_dir) and os.path.isdir(git_core):
        for name in ["git-remote-http", "git-remote-https", "git-remote-ftp", "git-remote-ftps", "git-http-fetch"]:
            p = os.path.join(bin_dir, name)
            if os.path.isfile(p) and not os.path.islink(p):
                os.remove(p)
                os.symlink("../usr/libexec/git-core/git-remote-http", p)
                print(f"  [SYM] bin/{name} -> ../usr/libexec/git-core/git-remote-http")

    # 4. Deduplikacja grafik w usr/share
    usr_share = os.path.join(source_dir, "usr", "share")
    for f in ["screenshot.png", "szpont-scale.png", "makaljer.png", "szpont-detected.png", "szpont-detected.jpg"]:
        p = os.path.join(usr_share, f)
        art_p = os.path.join(usr_share, "artwork", f)
        if os.path.isfile(p) and not os.path.islink(p) and os.path.exists(art_p):
            os.remove(p)
            os.symlink(os.path.join("artwork", f), p)

    # 5. Strippowanie symboli debugowania ze wszystkich binariów ELF
    strip_bin = shutil.which("x86_64-elf-strip") or shutil.which("strip")
    if strip_bin:
        stripped_count = 0
        for root, dirs, files in os.walk(source_dir):
            for f in files:
                full = os.path.join(root, f)
                if os.path.islink(full) or not os.path.isfile(full) or f.endswith((".sko", ".o")):
                    continue
                try:
                    with open(full, "rb") as fp:
                        magic = fp.read(4)
                    if magic == b"\x7fELF":
                        st = os.stat(full)
                        is_so = ".so" in f
                        cmd = [strip_bin, "-p", "--strip-unneeded", full] if is_so else [strip_bin, "-p", full]
                        subprocess.run(cmd, check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                        try:
                            os.utime(full, (st.st_atime, st.st_mtime))
                        except Exception:
                            pass
                        stripped_count += 1
                except Exception:
                    pass
        print(f"  [*] Pomyślnie ostriptowano {stripped_count} plików ELF ({os.path.basename(strip_bin)}).")

def create_initramfs(source_dir, output_file, *, kernel, efi, cli=False, test_names=()):
    print(f"[*] Generowanie archiwum Initramfs: {output_file} z katalogu: {source_dir}")
    for path in (INSTALLER_DIR, MANIFEST):
        if os.path.lexists(Path(source_dir) / path):
            raise RuntimeError(f'Reserved installer path in rootfs: /{path}')

    # Check the exact tree we will archive, including optimized library links.
    optimize_rootfs(source_dir)
    if verify_rootfs(source_dir, test_names, cli=cli) != 0:
        print("[!] BŁĄD: Walidacja integralności rootfs nie powiodła się! Przerywanie.")
        sys.exit(1)

    payload = installer_payload(Path(source_dir), kernel, efi)

    def live_entry(item):
        if os.fsencode(item.name).startswith(VOLATILE_PREFIXES):
            return None
        return fix_ownership(item)

    with tarfile.open(output_file, "w", format=tarfile.USTAR_FORMAT) as tar:
        for root, dirs, files in os.walk(source_dir):
            dirs.sort()
            files.sort()
            for d in dirs:
                full_path = os.path.join(root, d)
                arcname = os.path.relpath(full_path, source_dir)
                tar.add(full_path, arcname=arcname, recursive=False, filter=live_entry)
            for f in files:
                full_path = os.path.join(root, f)
                arcname = os.path.relpath(full_path, source_dir)
                tar.add(full_path, arcname=arcname, recursive=False, filter=live_entry)
                if arcname.startswith("bin/") or arcname.startswith("lib/") or arcname.endswith(".so"):
                    print(f"  + {arcname}")

        add_boot_dirs(tar)
        data, cli_data = deployment_manifests(source_dir, tar.getmembers(), full_iso=not cli)
        if cli_data is not None:
            payload[CLI_MANIFEST] = cli_data
        manifest = tarfile.TarInfo(MANIFEST)
        manifest.size = len(data)
        manifest.mode = 0o444
        tar.addfile(manifest, io.BytesIO(data))

        # Live-only entries must never enter SZDEP001.
        directory = tarfile.TarInfo(INSTALLER_DIR)
        directory.type, directory.mode = tarfile.DIRTYPE, 0o555
        tar.addfile(directory)
        for name, data in payload.items():
            item = tarfile.TarInfo(f'{INSTALLER_DIR}/{name}')
            item.mode, item.size = 0o444, len(data)
            tar.addfile(item, io.BytesIO(data))

    tar_size = os.path.getsize(output_file)
    print(f"[OK] Utworzono poprawnie {output_file} ({tar_size} bajtów / {tar_size / (1024*1024):.2f} MB).")

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source')
    parser.add_argument('output')
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--efi', type=Path, required=True)
    profile = parser.add_mutually_exclusive_group()
    profile.add_argument('--cli', nargs='*', metavar='TEST')
    profile.add_argument('--tests', nargs='*', metavar='TEST')
    args = parser.parse_args()
    try:
        install_regional_assets(Path(args.source))
        create_initramfs(args.source, args.output, kernel=args.kernel, efi=args.efi,
                          cli=args.cli is not None, test_names=args.cli or args.tests or ())
    except (OSError, RuntimeError, ValueError) as error:
        parser.exit(1, f'initramfs: {error}\n')
