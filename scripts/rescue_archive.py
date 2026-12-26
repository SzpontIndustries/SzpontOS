"""Shared SzpontOS archive metadata and minimal UEFI rescue filesystem."""
import io
from pathlib import PurePosixPath
import tarfile

from verify_rootfs import read_dynamic, target_path


def add_boot_dirs(archive):
    """Provide mount points for init's root switch in both installed images."""
    existing = set(archive.getnames())
    for name in ('rescue', 'newroot', 'run'):
        if name not in existing:
            info = tarfile.TarInfo(name)
            info.type, info.mode = tarfile.DIRTYPE, 0o755
            archive.addfile(fix_ownership(info))


def fix_ownership(tarinfo):
    """Apply the target rootfs metadata, independent of the host build user."""
    arcname = tarinfo.name
    if arcname in ("home/user", "home/szpont") or arcname.startswith("home/user/") or arcname.startswith("home/szpont/"):
        tarinfo.uname = tarinfo.gname = arcname.split("/")[1]
        tarinfo.uid = tarinfo.gid = 1000 if tarinfo.uname == "szpont" else 1001
        if tarinfo.isdir():
            tarinfo.mode = 0o755
    elif arcname in ("tmp", "var/tmp", "tmp/.X11-unix"):
        tarinfo.uid = tarinfo.gid = 0
        tarinfo.uname = tarinfo.gname = "root"
        tarinfo.mode = 0o1777
    else:
        tarinfo.uid = tarinfo.gid = 0
        tarinfo.uname = tarinfo.gname = "root"
        if tarinfo.isdir():
            tarinfo.mode = 0o755
        elif arcname in ("bin/sudo", "usr/bin/sudo", "bin/su", "usr/bin/su", "usr/bin/passwd"):
            tarinfo.mode = 0o4755
        elif (arcname.startswith("bin/") or arcname.startswith("usr/sbin/") or
              arcname.startswith("usr/bin/") or arcname.startswith("usr/libexec/") or
              arcname.startswith("etc/rc") or arcname.startswith("etc/rc.d/")):
            tarinfo.mode = 0o755
        elif arcname == "root/.ssh" or arcname.startswith("root/.ssh/"):
            tarinfo.mode = 0o700 if tarinfo.isdir() else 0o600
        elif arcname == "etc/sudoers":
            tarinfo.mode = 0o440
        elif arcname == "etc/szpontlogin.conf":
            tarinfo.mode = 0o644
        elif (arcname.startswith("etc/ssh/") and arcname.endswith("_key")) or arcname in ("etc/shadow", "etc/master.passwd"):
            tarinfo.mode = 0o600
    return tarinfo


def add_text(archive, name, text, mode=0o644):
    data = text.encode()
    info = tarfile.TarInfo(name)
    info.size, info.mode = len(data), mode
    info.uname = info.gname = "root"
    archive.addfile(info, io.BytesIO(data))


def elf_dependencies(root, name, path):
    needed, _ = read_dynamic(name, path)
    dependencies = []
    for lib in needed:
        if not lib or '/' in lib:
            raise RuntimeError(f'/{name}: invalid DT_NEEDED library {lib!r}')
        for base in ('lib', 'usr/lib'):
            dependency = f'{base}/{lib}'
            if target_path(root, dependency).is_file():
                dependencies.append(dependency)
                break
        else:
            raise RuntimeError(f'/{name}: missing DT_NEEDED library {lib} in /lib or /usr/lib')
    return dependencies


def rescue_archive(root, output):
    bins = ("init", "sh", "cat", "chmod", "df", "hostname", "ls", "mkdir", "mount", "umount", "poweroff", "reboot", "sync", "uname")
    # Dependencies are selected recursively, including library symlink targets.
    files = {f"bin/{name}" for name in bins}
    configs = {f"etc/{name}" for name in ("profile", "shrc", "passwd", "group", "rc.shutdown")}
    files.update(configs)
    files.update(('lib/libc.so', 'lib/libm.so', 'bin/rm', 'usr/bin/passwd'))
    files.update(('lib/ld-szpontos-x86-64.so.1', 'usr/bin/env', 'usr/bin/head', 'usr/bin/grep'))
    links = {}
    pending = list(files)
    while pending:
        name = pending.pop()
        path = target_path(root, name)
        if not path.is_file() or not path.stat().st_size:
            raise RuntimeError(f"Missing rescue file: /{name}")
        dependencies = [] if name in configs else elf_dependencies(root, name, path)
        if path != root / name:
            # Collapse multi-hop guest links so no intermediate link is needed.
            links[name] = path.relative_to(root).as_posix()
            files.add(links[name])
        for dependency in dependencies:
            if dependency not in files:
                files.add(dependency)
                pending.append(dependency)
    directories = {"bin", "dev", "etc", "etc/rc.d", "home", "home/szpont", "lib", "mnt", "newroot", "proc", "run", "sys", "tmp", "usr", "usr/bin", "usr/tbin", "var", "var/run", "var/log", "root"}
    for name in files:
        directories.update(str(p) for p in PurePosixPath(name).parents if str(p) != ".")
    with tarfile.open(output, "w", format=tarfile.USTAR_FORMAT, dereference=True) as archive:
        for name in sorted(directories):
            info = tarfile.TarInfo(name)
            info.type, info.mode = tarfile.DIRTYPE, 0o755
            archive.addfile(fix_ownership(info))
        for name in sorted(files):
            if name in links:
                info = tarfile.TarInfo(name)
                info.type, info.linkname = tarfile.SYMTYPE, '/' + links[name]
                archive.addfile(fix_ownership(info))
            else:
                archive.add(root / name, arcname=name, recursive=False, filter=fix_ownership)
        add_text(archive, "etc/rc", '''#!/bin/sh
echo "SzpontOS UEFI rescue: the rescue environment is active."
echo "For the cause, see the earlier [BOOT] message from PID 1."
echo "In rescue, check boot options, devices and current mounts:"
echo "  cat /proc/cmdline"
echo "  ls /dev"
echo "  mount"
echo "For disk inspection, boot the original ISO and run:"
echo "  szpontinstall --list"
echo "Replace /dev/sdX with the correct disk from that list:"
echo "  szpontinstall --inspect --disk /dev/sdX"
''', 0o755)
        add_text(archive, "etc/rc.conf", 'x11_enable="NO"\n')
        # The current console also receives COM1. Use one session until the
        # independent-terminal work lands, avoiding competing serial readers.
        add_text(archive, "etc/ttys", 'console "/bin/sh" xterm-256color on secure\n')
        add_text(archive, "etc/fstab", "# Rescue starts with all disk filesystems unmounted.\n")
