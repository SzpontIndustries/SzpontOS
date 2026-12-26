#!/usr/bin/env python3
"""
Rootfs Integrity Validator for SzpontOS
(C) Copyright by Szpont Industries. All rights reserved.

Checks that build/rootfs contains 100% of required directories, binaries,
shared libraries, configurations, dotfiles, and X11 resources.
Fails fast with exit code 1 if any critical component is missing.
"""

import sys
import os
import re
import shutil
import stat
import subprocess
from pathlib import Path, PurePosixPath


def target_path(root, name, members=None):
    """Resolve guest symlinks inside root, including absolute guest paths."""
    pending = list(PurePosixPath(name).parts)
    resolved = []
    links = 0
    while pending:
        part = pending.pop(0)
        if part in ("/", ".", ""):
            continue
        if part == "..":
            if resolved:
                resolved.pop()
            continue
        path = root.joinpath(*resolved, part)
        if members is not None and path.relative_to(root).as_posix() not in members:
            raise RuntimeError(f'Missing archive component: /{path.relative_to(root)}')
        if path.is_symlink():
            links += 1
            if links > 40:
                raise RuntimeError(f"Symlink loop: /{name}")
            link = os.readlink(path)
            if link.startswith("/"):
                resolved = []
            pending = list(PurePosixPath(link).parts) + pending
        else:
            resolved.append(part)
    return root.joinpath(*resolved)

INSTALL_LIBRARY = 'libszpontinstall.so'


def find_readelf():
    for candidate in ('readelf', 'x86_64-elf-readelf', 'x86_64-linux-gnu-readelf', 'llvm-readelf'):
        path = shutil.which(candidate)
        if path:
            return path
    raise RuntimeError('readelf not found (install binutils or x86_64-elf-binutils)')


def read_dynamic(name, path, *, symbols=False):
    with path.open('rb') as file:
        header = file.read(20)
    if header[:6] != b'\x7fELF\x02\x01' or header[18:20] != b'\x3e\0':
        raise RuntimeError(f'Expected a little-endian x86_64 ELF: /{name}')
    args = [find_readelf(), '-ldW']
    if symbols:
        args.append('--dyn-syms')
    result = subprocess.run([*args, path], capture_output=True, text=True, env=dict(os.environ, LC_ALL='C'))
    if result.returncode or result.stderr:
        raise RuntimeError(f'Cannot inspect ELF /{name}: {result.stderr.strip()}')
    needed = re.findall(r'\(NEEDED\).*?\[([^\]]*)\]', result.stdout)
    return needed, result.stdout


INTERPRETER = 'lib/ld-szpontos-x86-64.so.1'


def elf_dependencies(root, name, path, members=None):
    name = str(name)
    needed, info = read_dynamic(name, path)
    with path.open('rb') as file:
        header = file.read(32)
    kind = int.from_bytes(header[16:18], 'little')
    if kind == 1 and name.endswith('.sko'):
        return []
    library = name.startswith(('lib/', 'usr/lib/'))
    dynamic = re.search(r'^\s*DYNAMIC\s', info, re.M)
    if kind not in (2, 3) or (library and (kind != 3 or not dynamic)):
        raise RuntimeError(f'/{name}: invalid ELF image type')
    program = not library and bool(dynamic or needed)
    expected = ['/' + INTERPRETER] if program else []
    if (len(re.findall(r'^\s*INTERP\s', info, re.M)) != len(expected) or
            re.findall(r'Requesting program interpreter: ([^\]]*)\]', info) != expected):
        raise RuntimeError(f'/{name}: expected PT_INTERP {expected}')
    if name == INTERPRETER and (needed or not any(header[24:32]) or not path.stat().st_mode & 0o001):
        raise RuntimeError(f'/{name}: interpreter must be executable and self-contained')
    dependencies = [INTERPRETER] if program else []
    for lib in needed:
        if not lib or '/' in lib:
            raise RuntimeError(f'/{name}: invalid DT_NEEDED library {lib!r}')
        for base in ('lib', 'usr/lib'):
            dependency = f'{base}/{lib}'
            if members is not None and dependency not in members:
                continue
            if target_path(root, dependency, members).is_file():
                dependencies.append(dependency)
                break
        else:
            raise RuntimeError(f'/{name}: missing DT_NEEDED library {lib} in /lib or /usr/lib')
    return dependencies


def verify_elf_tree(root, members=None):
    """Check each shipped ELF and resolve every edge within this image."""
    loader = target_path(root, INTERPRETER, members)
    elf_dependencies(root, INTERPRETER, loader, members)
    paths = root.rglob('*') if members is None else (root / name for name in sorted(members))
    for path in paths:
        if path == loader or path.is_symlink() or not path.is_file():
            continue
        name = path.relative_to(root).as_posix()
        with path.open('rb') as file:
            magic = file.read(4)
        if magic == b'\x7fELF':
            elf_dependencies(root, name, path, members)
        elif name.startswith(('lib/', 'usr/lib/')) and '.so' in path.name:
            raise RuntimeError(f'/{name}: expected ELF shared library')
        elif (name.startswith(('bin/', 'sbin/', 'usr/bin/', 'usr/sbin/', 'usr/tbin/', 'usr/libexec/'))
              and path.stat().st_mode & 0o111 and not magic.startswith(b'#!')):
            raise RuntimeError(f'/{name}: expected ELF executable or interpreter script')


def verify_installer(root, cli):
    library = f'lib/{INSTALL_LIBRARY}'
    clients = {'usr/bin/szpontinstall': 'install_run', 'bin/init': 'install_gpt_validate'}
    if not cli:
        clients.update({'usr/bin/szpontinstall-gui': 'install_run_checked'})
    for name in (library, *clients):
        needed, info = read_dynamic(name, target_path(root, name), symbols=True)
        if name in (library, 'usr/bin/szpontinstall', 'bin/init'):
            allowed = {'libc.so', 'libm.so', 'libszpontaccounts.so'}
            if name != library:
                allowed.add(INSTALL_LIBRARY)
            unexpected = set(needed) - allowed
            if unexpected:
                raise RuntimeError(f'/{name}: unexpected DT_NEEDED: {sorted(unexpected)}')
        if name == library:
            if re.findall(r'\(SONAME\).*?\[([^\]]*)\]', info) != [INSTALL_LIBRARY]:
                raise RuntimeError(f'/{name}: expected SONAME {INSTALL_LIBRARY}')
            exports = set(re.findall(r'FUNC\s+GLOBAL\s+DEFAULT\s+\d+\s+(\w+)', info))
            required = {'install_run', 'install_run_checked', 'install_preview', 'install_enumerate',
                        'install_progress_due', 'install_stage_name', 'install_gpt_validate'}
            invalid = (required - exports) | (exports & {'main', 'install_interactive'})
            if invalid:
                raise RuntimeError(f'/{name}: invalid installer exports: {sorted(invalid)}')
        elif INSTALL_LIBRARY not in needed or not re.search(rf'\bUND\s+{clients[name]}\b', info):
            raise RuntimeError(f'/{name}: expected DT_NEEDED {INSTALL_LIBRARY} and import {clients[name]}')


REQUIRED_DIRS = [
    "bin",
    "sbin",
    "lib",
    "usr/bin",
    "usr/sbin",
    "usr/lib",
    "usr/tbin",
    "usr/share",
    "usr/share/X11",
    "usr/share/X11/xkb",
    "usr/share/artwork",
    "dev",
    "etc",
    "etc/rc.d",
    "etc/X11",
    "etc/X11/app-defaults",
    "proc",
    "sys",
    "mnt",
    "tmp",
    "tmp/.X11-unix",
    "var",
    "var/log",
    "var/run",
    "var/empty",
    "var/lib/xkb",
    "root",
    "home",
    "home/szpont",
]

REQUIRED_BINARIES = [
    "bin/init",
    "bin/login",
    "bin/sh",
    "usr/bin/git",
    "usr/bin/openssl",
    "usr/bin/szpontdesktop",
    "usr/bin/szpontlogin",
    "usr/bin/szponter",
    "usr/bin/szpontview",
    "usr/bin/szpontmon",
    "usr/bin/szpontsettings",
    "usr/bin/szpontedit",
    "usr/bin/szpontcalc",
    "usr/bin/xterm",
    "usr/bin/startx",
    "usr/bin/szponterm",
    "bin/cat",
    "bin/ls",
    "bin/ps",
    "usr/bin/top",
    "bin/uname",
    "bin/hostname",
    "bin/mkdir",
    "bin/rm",
    "bin/chmod",
    "bin/kill",
    "usr/bin/killall",
    "usr/bin/rename",
    "usr/bin/szpontinstall",
    "usr/bin/szpontinstall-gui",
    "usr/bin/sudo",
    "usr/bin/passwd",
    "usr/bin/useradd",
    "usr/bin/userdel",
    "usr/bin/groupadd",
    "usr/bin/id",
    "usr/bin/whoami",
    "bin/dmesg",
    "bin/sync",
    "bin/mount",
    "bin/umount",
    "usr/bin/xkbcomp",
    "usr/bin/Xorg",
    "usr/tbin/mathtest",
    "usr/tbin/epolltest",
    "usr/tbin/corecheck",
    "usr/tbin/compattest",
]

REQUIRED_LIBRARIES = [
    "lib/libc.so",
    "lib/libm.so",
    "lib/libszpontaccounts.so",
    f"lib/{INSTALL_LIBRARY}",
    "usr/lib/libdrm.so",
    "usr/lib/libgbm.so",
    "usr/lib/libEGL.so",
    "usr/lib/libGLESv2.so",
    "usr/lib/libGL.so",
    "usr/lib/libgallium-25.0.5.so",
    "usr/lib/libepoxy.so",
    "usr/lib/dri/libdril_dri.so",
    "usr/lib/dri/swrast_dri.so",
    "usr/lib/dri/kms_swrast_dri.so",
    "usr/lib/dri/crocus_dri.so",
    "usr/lib/dri/virtio_gpu_dri.so",
    "usr/lib/libpixman-1.so",
    "usr/lib/libX11.so",
    "usr/lib/libszpontui.so.1",
    "usr/lib/libxcb.so",
    "usr/lib/libxcb.so.1",
    "usr/lib/libXau.so.6",
    "usr/lib/libXdmcp.so.6",
    "usr/lib/libXext.so",
    "usr/lib/libz.so",
    "usr/lib/libstdc++.so",
]

REQUIRED_CONFIGS = [
    "etc/passwd",
    "etc/szpontlogin.conf",
    "etc/szpontdesktop.conf",
    "etc/group",
    "etc/shells",
    "etc/profile",
    "etc/shrc",
    "etc/rc",
    "etc/rc.conf",
    "etc/sudoers",
    "etc/X11/xorg.conf",
    "etc/X11/xorg-sw.conf",
    "etc/X11/app-defaults/XTerm",
    "usr/share/X11/app-defaults/XTerm",
]

DESKTOP_ASSETS = [
    "usr/lib/xorg/modules/xlibre-25/drivers/modesetting_drv.so",
    "usr/lib/xorg/modules/xlibre-25/input/kbd_drv.so",
    "usr/lib/xorg/modules/xlibre-25/input/mouse_drv.so",
    "usr/lib/xorg/modules/xlibre-25/libglx.so",
    "usr/lib/xorg/modules/xlibre-25/libglamoregl.so",
    "usr/lib/xorg/modules/xlibre-25/libshadow.so",
    "usr/share/X11/xkb/rules/base",
    "home/szpont/.profile",
    "home/szpont/.shrc",
    "home/szpont/.config/user-dirs.dirs",
    "usr/share/artwork/szpont-dark.png",
    "usr/share/artwork/szpont-light.png",
    "usr/share/szpontui/themes/dark.ini",
    "usr/share/szpontui/themes/light.ini",
    "usr/share/icons/Szpont/index.theme",
] + [
    f"usr/share/applications/{name}.desktop"
    for name in ("szpontsettings", "szpontedit", "szpontcalc", "szpontinstall-gui")
] + [
    f"usr/share/icons/Szpont/{size}x{size}/apps/{name}.png"
    for size in (24, 32, 48, 64, 128)
    for name in ("szpont", "system-file-manager", "utilities-terminal", "image-viewer",
                 "utilities-system-monitor", "preferences-system", "text-editor", "accessories-calculator")
]


def verify_rootfs(rootfs_dir, test_names=(), cli=False):
    print(f"[*] Weryfikacja integralności rootfs: {rootfs_dir}...")
    errors = []
    def guest_path(name):
        try:
            return target_path(Path(rootfs_dir), name)
        except RuntimeError as exc:
            errors.append(str(exc))
            return Path(rootfs_dir) / ".invalid-symlink"

    if not os.path.isdir(rootfs_dir):
        print(f"[!] BŁĄD: Katalog rootfs '{rootfs_dir}' nie istnieje!")
        return 1

    directories, binaries = REQUIRED_DIRS, REQUIRED_BINARIES
    libraries, configs = REQUIRED_LIBRARIES, REQUIRED_CONFIGS
    if cli:
        directories = ["bin", "dev", "etc/rc.d", "home", "home/szpont", "lib", "mnt", "proc", "sys", "tmp", "usr/tbin"]
        binaries = ["bin/" + name for name in ("init", "login", "sh", "cat", "chmod", "df", "hostname", "ls",
                                               "mkdir", "mount", "umount", "poweroff", "reboot", "sync", "uname")]
        binaries.extend(("usr/bin/rename", "usr/bin/szpontinstall"))
        binaries.extend('usr/bin/' + name for name in ('sudo', 'passwd', 'useradd', 'userdel', 'groupadd', 'id'))
        libraries = ["lib/libc.so", "lib/libm.so", "lib/libszpontaccounts.so", f"lib/{INSTALL_LIBRARY}"]
        configs = ["etc/ttys", "etc/rc", "etc/rc.conf", "etc/profile", "etc/shrc"]

    binaries = [*binaries, INTERPRETER, 'usr/bin/env', 'usr/bin/head', 'usr/bin/grep', 'sbin/ldconfig']
    configs = [*configs, 'etc/ld.so.cache']
    for asset in ([] if cli else DESKTOP_ASSETS):
        path = guest_path(asset)
        if not os.path.isfile(path) or os.path.getsize(path) == 0:
            errors.append(f"Brak zasobu środowiska graficznego: /{asset}")

    # 1. Sprawdź katalogi
    for d in directories:
        path = guest_path(d)
        if not os.path.isdir(path):
            errors.append(f"Brak katalogu: /{d}")

    # 2. Sprawdź binaria
    for b in binaries + [f"usr/tbin/{name}" for name in test_names]:
        path = guest_path(b)
        if not os.path.exists(path):
            # Sprawdź alternatywną ścieżkę (np. bin/sshd zamiast usr/sbin/sshd lub na odwrót)
            alt = guest_path(os.path.basename(b))
            if not os.path.exists(alt):
                errors.append(f"Brak pliku wykonywalnego: /{b}")
        else:
            # Sprawdź uprawnienia wykonywania
            st = os.stat(path)
            if not (st.st_mode & (stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)):
                errors.append(f"Brak uprawnień wykonywania: /{b}")

    # 3. Sprawdź biblioteki dzielone
    for l in libraries:
        path = guest_path(l)
        if not path.is_file() or not path.stat().st_size:
            errors.append(f"Brak biblioteki współdzielonej: /{l}")

    try:
        verify_elf_tree(Path(rootfs_dir))
        verify_installer(Path(rootfs_dir), cli)
    except (OSError, RuntimeError) as exc:
        errors.append(str(exc))

    # 4. Sprawdź pliki konfiguracyjne i zasoby
    for c in configs + ["etc/fstab", "etc/rc.d/01_mountcritlocal"]:
        path = guest_path(c)
        if not os.path.exists(path):
            errors.append(f"Brak pliku konfiguracyjnego/zasobu: /{c}")

    if errors:
        print("\n" + "=" * 70)
        print("  [!] KRYTYCZNE BŁĘDY INTEGRALNOŚCI ROOTFS:")
        print("=" * 70)
        for err in errors:
            print(f"  [-] {err}")
        print("=" * 70)
        print("  Przerwano generowanie obrazu z powodu niekompletnego rootfs.\n")
        return 1

    print("  [OK] Integralność rootfs w 100% poprawna (wszystkie pliki, foldery i zasoby obecne).")
    return 0

if __name__ == "__main__":
    target = sys.argv[1] if len(sys.argv) > 1 else "build/rootfs"
    sys.exit(verify_rootfs(target, sys.argv[2:]))
