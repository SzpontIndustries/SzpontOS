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
import stat
from pathlib import Path, PurePosixPath


def target_path(root, name):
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
    "bin/sh",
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
    "usr/bin/szpontinstall",
    "usr/bin/szpontinstall-gui",
    "usr/bin/szpontinstall-preview",
    "usr/bin/sudo",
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
    "usr/lib/libdrm.so",
    "usr/lib/libgbm.so",
    "usr/lib/libEGL.so",
    "usr/lib/libGLESv2.so",
    "usr/lib/libGL.so",
    "usr/lib/libgallium-25.0.5.so",
    "usr/lib/libepoxy.so",
    "usr/lib/dri/kms_swrast_dri.so",
    "usr/lib/dri/virtio_gpu_dri.so",
    "usr/lib/libpixman-1.so",
    "usr/lib/libX11.so",
    "usr/lib/libszpontui.so.1",
    "usr/lib/libxcb.so",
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
    for name in ("szpontsettings", "szpontedit", "szpontcalc", "szpontinstall-preview")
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
        binaries = ["bin/" + name for name in ("init", "sh", "cat", "chmod", "df", "hostname", "ls",
                                               "mkdir", "mount", "umount", "poweroff", "reboot", "sync", "uname")]
        binaries.append("usr/bin/szpontinstall")
        libraries = ["lib/libc.so", "lib/libm.so"]
        configs = ["etc/ttys", "etc/rc", "etc/rc.conf", "etc/profile", "etc/shrc"]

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
