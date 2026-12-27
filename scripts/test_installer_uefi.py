#!/usr/bin/env python3
"""Qualify live ISO installation, cold boots and destructive failure boundaries."""
import argparse
from contextlib import ExitStack, contextmanager
from dataclasses import dataclass, replace
from functools import partial
import hashlib
import mmap
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import uuid
import zlib

import image_integrity
from disk_test import (INSTALL_RANGES, MIB, RESCUE_HELP, Guest, UefiGuest, assemble_image, boot_check, check_esp,
                       check_cli_marker, check_ext2, check_ext2_structure, extract, inode, inode_size, prepared_gpt,
                       run, sparse_copy, sparse_range, stream_debugfs)
from byte_diagnostics import ByteDifference, compare_bytes, diagnostic_name, stream_compare
from image_integrity import fingerprint, outside_root_ranges, range_fingerprint
from installer_m3_report import M3Report, lock_m3_directories
from installer_manifest import CLI_MANIFEST, MAIN_MANIFEST, read_manifest
from library_mutations import LIBRARY_METADATA_CASES, check_library_variant, library_entry, mutate_library
from test_desktop import DesktopControls, LOGIN_READY
from test_kernel import require
from uefi_tools import DependencyError, check_tools


def installer_command(operation, disk=None, *, confirm_erase=None, profile=None):
    args = ["/usr/bin/szpontinstall", operation]
    if operation != "--verify-source":
        if not disk:
            raise ValueError(f"{operation} requires a target disk")
        args.extend(("--disk", disk))
        if confirm_erase is not None:
            args.extend(("--confirm-erase", confirm_erase))
    if profile is not None:
        args.extend(("--profile", profile))
    return " ".join(args)


INSTALL = installer_command("--install", "/dev/sda", confirm_erase="/dev/sda")
DEPLOY = installer_command("--deploy", "/dev/sda", confirm_erase="/dev/sda")
PREFLIGHT = installer_command("--preflight", "/dev/sda")
VERIFY_SOURCE = installer_command("--verify-source")
INSPECT = installer_command("--inspect", "/dev/sda")
VERIFY = installer_command("--verify", "/dev/sda")
VERIFY_ESP = installer_command("--verify-esp", "/dev/sda")
VERIFY_ALL = installer_command("--verify-all", "/dev/sda")
WIZARD_INPUT = ("echo {number} > /tmp/wizard-input; echo {profile} >> /tmp/wizard-input; "
                "echo {disk} >> /tmp/wizard-input; /usr/bin/szpontinstall --interactive < /tmp/wizard-input")
LIMINE_CONFIG = "boot/limine/limine.conf"
INIT = "/bin/init"
DESKTOP = "/usr/bin/szpontdesktop"
FULL_ISO_MANIFESTS = {"cli": CLI_MANIFEST, "desktop": MAIN_MANIFEST}
MARKER = "/etc/szpontinstall.commit"
FSTAB = "/etc/fstab"
COPY_STOP = "COPY_HALF_DONE"
COMMIT_STOP = "VERIFIED_UNMOUNTED_BEFORE_COMMIT"
PREFIX = b"SZPONTINSTALL 2\nPARTUUID="
SIZE = 8706 * MIB
MBR_CASES = (("primary", 0x83, "mbr"), ("extended", 0x0f, "incomplete"))
CLUSTER = 4096
SYSTEM_STAGES = ("Verifying live system files", "GPT: writing", "FAT32: formatting", "Ext2: formatting",
                 "ESP: installing", "Root: /dev/", "Deploying ", "Copied:", "Verified:")
COMMIT_STAGES = ("Writing installation commit", "Verifying installation commit", "Installation complete.")
STAGES = SYSTEM_STAGES + COMMIT_STAGES
EXISTING_NODES = "existing partition nodes; installation requires a fresh disk"
ABORTED = "installation aborted; disk was not modified"


def blank(image, size=SIZE):
    with image.open("xb") as disk:
        disk.truncate(size)


def check_stages(output, expected):
    require(all(stage in output for stage in expected) and sorted(expected, key=output.index) == list(expected), output)


def manifest_count(live, profile, *, full_iso=False):
    name = FULL_ISO_MANIFESTS[profile] if full_iso else MAIN_MANIFEST
    return len(read_manifest(live, name))


def wizard_input(profile, *, number=1, disk="/dev/sda"):
    return WIZARD_INPUT.format(number=number, profile=profile, disk=disk)


def check_wizard_progress(iso, output, profile="cli", *, full_iso=False, disk="/dev/sda"):
    targets = re.findall(r"(?:Preflight for|Type the full path|Installing on) (\S+)", output)
    require(targets == [disk] * 3, output)
    installing = f"Installing on {disk}"
    check_stages(output, ("Available profiles:", "1) CLI", "Profile number", f"Profile: {profile}",
                          f"Preflight for {disk}", f"Type the full path {disk} to confirm", installing))
    output = output[output.index(installing):]
    check_stages(output, (installing, "GPT: writing partition table",
                          "ESP: writing and verifying UEFI boot files", "Ext2: copying system",
                          "Ext2: synchronizing system files", "Ext2: verifying system",
                          "Writing installation commit", "Ext2: synchronizing installation commit",
                          "Verifying installation commit", "Cleaning up mountpoint", "Installation complete."))
    with tarfile.open(iso.parent / "initramfs.tar") as live:
        count = manifest_count(live, profile, full_iso=full_iso)
    for phase in ("copying", "verifying"):
        rows = re.findall(rf"^Ext2: {phase} system: (\d+)/(\d+) manifest entries \((\d+)%\)"
                          r" \[elapsed (\d+)\.(\d) s\]$", output, re.M)
        done = [int(row[0]) for row in rows]
        require(done and done[0] == 0 and done[-1] == count and done == sorted(set(done)), output)
        require(all(int(total) == count and int(percent) == int(n) * 100 // count
                    for n, total, percent, _, _ in rows), output)
        elapsed = [int(seconds) * 10 + int(tenths) for _, _, _, seconds, tenths in rows]
        require(all(b - a >= 10 for a, b in zip(elapsed, elapsed[1:-1])), output)
    require(all(re.match(r"^Ext2: (copying|verifying) system: ", line)
                for line in output.splitlines() if "%" in line), output)
    require(re.search(r"^Installation complete\..*\[elapsed \d+\.\d s\]", output, re.M), output)


def install(iso, image):
    blank(image)
    with Guest(iso, "installer-uefi", [image], 512) as guest:
        output = guest.command(INSTALL, timeout=300)
        check_stages(output, STAGES)
        require("Installation complete. UEFI boot files and Ext2 system verified." in output, output)
        guest.poweroff()
    print("PASS CLI ISO installation and poweroff", flush=True)


def partitions(image):
    # Validate both GPT copies against the installer geometry before using any offsets.
    return [dict(number=i, start=start, end=end - 1, partuuid=guid)
            for i, (start, end, guid) in enumerate(prepared_gpt(image), 1)]


def contents(root, path):
    return run("debugfs", "-R", f"cat {path}", root, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30).stdout


def check_commit(root, guid, mode=0o644, uid=0, gid=0, *, path=MARKER):
    with open(root, "rb") as volume:
        volume.seek(1024 + 104)
        volumes = volume.read(16) + bytes(16)
    expected = PREFIX + guid.encode() + b"\nEXT2=" + volumes.hex().encode() + b"\n"
    require(contents(root, path) == expected, "incorrect installation commit")
    require(inode(root, path)[1:5] == ("regular", mode, uid, gid), "commit metadata")


def check_fstab(root, guid, path=FSTAB):
    require(contents(root, path) == f"PARTUUID={guid} / ext2 rw 0 1\n".encode(), "incorrect installed fstab")
    require(inode(root, path)[1:5] == ("regular", 0o644, 0, 0), "fstab metadata")


def check_missing(root, missing, present):
    listing = run("debugfs", "-R", "ls -p /etc", root, stdout=subprocess.PIPE, text=True, timeout=30).stdout
    require(f"/{Path(missing).name}/" not in listing, f"{missing}: expected absent, got present")
    require(f"/{Path(present).name}/" in listing, f"{present}: expected present in /etc: {listing}")


def check_rescue_archive(rescue, live):
    member = live.getmember("szpontinstall/initramfs.tar")
    require(member.isfile(), f"{member.name} is not a regular file")
    size = rescue.stat().st_size
    error = "ESP rescue archive differs from live payload"
    require(size == member.size, f"{error}: size {size} bytes, expected {member.size}")

    def read_archive(limit, consume):
        with rescue.open("rb") as disk:
            while limit and (chunk := disk.read(min(MIB, limit))):
                consume(chunk)
                limit -= len(chunk)

    with live.extractfile(member) as payload:
        stream_compare("ESP rescue", rescue, payload, read_archive, size=size, expected_size=member.size)


def check_payload_file(root, phase, live, item, stat):
    path = '/' + item.name
    with live.extractfile(item) as source:
        stream_compare(phase, path, source, partial(stream_debugfs, root, 'cat', path),
                       size=inode_size(stat), expected_size=item.size)


def inspect(build, image, folder, *, committed=True):
    parts = partitions(image)
    guid = parts[1]["partuuid"]
    esp, root = folder / "esp.img", folder / "root.img"
    extract(image, parts[0], esp)
    extract(image, parts[1], root)
    with esp.open("rb") as disk:
        disk.seek(82)
        require(disk.read(8) == b"FAT32   ", "unexpected ESP format")
    check_esp(esp, folder, build / "szpontos-kernel", Path(__file__).resolve().parents[1] / "limine-bin", guid)
    config = run("mtype", "-i", esp, f"::/{LIMINE_CONFIG}", stdout=subprocess.PIPE, text=True).stdout
    require(re.findall(r"^ +cmdline: (.*)$", config, re.M) == [
        f"root=PARTUUID={guid} rootfstype=ext2 rw szpontinstall.require_commit",
        f"rescue root=PARTUUID={guid} rootfstype=ext2 rw szpontinstall.require_commit",
        f"root=PARTUUID={guid} rootfstype=ext2 rw szpontinstall.require_commit szpontinstall.text"], "Limine commit policy")
    check_ext2(root)
    with root.open("rb") as disk:
        disk.seek(1024 + 104)
        require(uuid.UUID(bytes=disk.read(16)).version == 4, "missing Ext2 UUID")

    check_fstab(root, guid)
    if committed:
        check_commit(root, guid)
    else:
        check_missing(root, MARKER, FSTAB)
    with tarfile.open(build / "initramfs.tar") as live:
        check_rescue_archive(folder / "rescue.tar", live)
        for name in ("bin/init", "bin/sh", "bin/uname", "usr/bin/szpontinstall", "etc/rc", "etc/shadow",
                     "lib/libszpontaccounts.so", "lib/libszpontinstall.so", "tmp", "home/szpont", "run", "rescue", "newroot"):
            info = live.getmember(name)
            actual = inode(root, "/" + name)
            require(actual[2:5] == (info.mode, info.uid, info.gid), f"metadata: {name}")
            if info.isfile():
                check_payload_file(root, "installed payload", live, info, actual[-1])
                if name == "bin/uname":
                    with live.extractfile(info) as source:
                        require(b"libc.so\0" in source.read(), "expected dynamic uname")
    for directory, forbidden in (("/", "szpontinstall"), ("/etc", "szpontinstall.manifest")):
        listing = run("debugfs", "-R", f"ls -p {directory}", root, stdout=subprocess.PIPE,
                      stderr=subprocess.PIPE, text=True).stdout
        require("/./" in listing and f"/{forbidden}/" not in listing, f"live-only entry: {forbidden}")
    print("PASS installer GPT, FAT32, Limine, rescue, Ext2, fstab and system metadata", flush=True)
    return parts


class InstallerGuiGuest(Guest, DesktopControls):
    fatal_serial = re.compile(r"GUI (?:Worker lost|Failed at |Request failed:|Preflight failed:)|Cannot start installation\.")


def gui_session(guest, profile, phase, count, device, mismatch):
    guest.until(LOGIN_READY, 180, offset=0)
    guest.proc.stdin.write(b"/usr/bin/szpontinstall-gui; echo __GUI_STATUS_$?\n")
    guest.proc.stdin.flush()
    guest.until(r"GUI ready /dev/sda\n", 40)
    # Focus order: whole disks, partition information, installation profiles.
    guest.key("home")
    if device == "/dev/sdb":
        guest.key("down")
    for code in ("tab", "tab", {"cli": "home", "desktop": "end"}[profile]):
        guest.key(code)

    def preflight():
        offset = len(guest.output)
        guest.key("ret")
        preview = guest.until(r"GUI confirm /dev/\w+\n", 300, offset=offset)
        check_stages(preview, (f"GUI checking {device} profile={profile}\n", "GUI Preflight passed:",
                               "Disk unchanged.", f"GUI confirm {device}\n"))

    def back_to_selection():
        guest.key("esc")
        guest.until(rf"GUI select {device}: Confirmation cancelled\. Run the check again\.\n", 40)

    preflight()
    if phase in ("cancel", "install"):
        guest.type("/dev/s")
        back_to_selection()
        # Enter alone must recheck the retained selection, with an empty confirmation.
        preflight()

    if phase == "cancel":
        back_to_selection()
    else:
        guest.type(mismatch if phase == "mismatch" else device)
        guest.key("ret")
        if phase == "mismatch":
            guest.until(rf"GUI select {device}: Request failed: confirmation did not match\n", 40)
        else:
            guest.until(rf"GUI Ext2: copying system 0/{count} manifest entries\n", 600)

    # The shell status may arrive in the same serial read as the close event.
    installing = phase == "install"
    offset = len(guest.output)
    guest.key("esc")
    closed = "GUI closed; installation continues" if installing else "GUI closed"
    guest.until(re.escape(closed) + r"\n", 40, offset=offset)
    output = guest.until(r"(?m)^__GUI_STATUS_\d+\n", 900 if installing else 40, offset=offset)
    check_stages(output, (closed + "\n", f"__GUI_STATUS_{0 if installing else 1}\n"))
    if installing:
        log = guest.command("cat /var/log/szpontinstall-gui.log", timeout=40)
        # Each read-only check logs its own cleanup, including the cancelled
        # review. Check the write sequence after the last successful check.
        _, passed, installation = log.rpartition(f"{device} Preflight passed:")
        require(passed, log)
        check_stages(installation, (
            "GPT: writing partition table", "ESP: writing and verifying UEFI boot files",
            f"Ext2: copying system {count}/{count} manifest entries",
            f"Ext2: verifying system {count}/{count} manifest entries",
            "Writing installation commit", "Verifying installation commit",
            "Cleaning up mountpoint", "Installation verified Disk installed. Cleanup: OK."))
    guest.poweroff()


def gui_install(iso, image, folder, profile, device, mismatch):
    with tarfile.open(iso.parent / "initramfs.tar") as live:
        count = manifest_count(live, profile, full_iso=True)
    blank(image)
    neighbor = adjacent_disk(folder)
    # Guest assigns AHCI ports in list order, regardless of the installation target.
    disks = {device: image, mismatch: neighbor}
    ahci = [disks["/dev/sda"], disks["/dev/sdb"]]
    protected = [whole_disk(neighbor, mismatch), whole_disk(image, device)]
    before = image_baseline(protected)
    for phase in ("cancel", "mismatch", "install"):
        name = f"installer-gui-{profile}-{phase}"
        print(f"RUN {name} target={device}", flush=True)
        guest = InstallerGuiGuest(iso, name, ahci, 512, desktop=True, qmp=folder / (phase + ".sock"))
        try:
            checked = protected[:1] if phase == "install" else protected
            with checked_image_session(lambda: guest, checked, before, name, guest.log):
                gui_session(guest, profile, phase, count, device, mismatch)
            if phase != "install":
                continue
            guid = inspect(iso.parent, image, folder)[1]["partuuid"]
            if profile == "cli":
                check_cli_payload(folder / "root.img")
            else:
                check_desktop_payload(iso, folder / "root.img")
        except Exception as exc:
            text = guest.output.decode(errors="replace").replace("\r", "")
            states = re.findall(r"(?:GUI |Request failed: |__GUI_STATUS_\d|/dev/sd[ab] |Display Manager ready\.).*", text)
            last = states[-1] if states else "boot"
            exc.add_note(f"{name} target={device}: last state: {last}; see {guest.log}")
            raise
    print(f"PASS GUI {profile} target={device}: cancellation, mismatch, detached install, ESP, Ext2 and neighbor", flush=True)
    return guid, neighbor


@contextmanager
def saved_live_file(guest, path, saved):
    restore = f"cat {saved} > {path}"
    guest.command(f"cat {path} > {saved}")
    try:
        yield
    except BaseException as failure:
        try:
            guest.command(restore)
        except BaseException as error:
            failure.add_note(f"Failed to restore {path}: {error}")
        raise
    else:
        guest.command(restore)


def check_manifest_refusal(guest, disks, profile):
    manifest = "/" + FULL_ISO_MANIFESTS[profile]
    other = "desktop" if profile == "cli" else "cli"
    before = {disk: fingerprint(disk) for disk in disks}
    # Only the live RAM copy is changed; the wizard reuses this guest.
    with saved_live_file(guest, manifest, f"/tmp/{profile}.saved"):
        guest.command(f"echo invalid > {manifest}")
        guest.command(installer_command("--verify-source", profile=other), timeout=300)
        for command in (installer_command("--preflight", "/dev/sda", profile=profile),
                        installer_command("--install", "/dev/sda", confirm_erase="/dev/sda", profile=profile)):
            output = guest.command(command, status=1)
            require(f"{manifest}: cannot load manifest: invalid header, length or checksum" in output and
                    "source verification failed; target /dev/sda was not modified" in output, output)
            require("Installation ready" not in output and not any(stage in output for stage in STAGES[1:]), output)
            check_iso_cleanup(guest, command)
            for disk, digest in before.items():
                require(fingerprint(disk) == digest, f"{command}: modified {disk.name}")


def desktop_iso_wizard(iso, image, folder, profile):
    if profile == "desktop":
        with m3_workspace(folder, "wizard-gpt-") as tmp:
            wizard_gpt_failure(iso, tmp, profile)
    blank(image)
    choice = {"cli": 1, "desktop": 2}[profile]
    name = "installer-cli-from-desktop" if profile == "cli" else "installer-desktop"
    neighbor = adjacent_disk(folder)
    disks = [image, neighbor]
    with installer_session(iso, name, disks, f"{profile} installation from desktop ISO", desktop=True) as guest:
        check_manifest_refusal(guest, disks, profile)
        output = guest.command(wizard_input(choice), timeout=900)
        require("2) Desktop" in output, output)
        check_wizard_progress(iso, output, profile, full_iso=True)
        guest.poweroff()
    return inspect(iso.parent, image, folder)[1]["partuuid"]


def check_cli_payload(root):
    forbidden = ("startx", "Xorg", "szpontlogin", "szpontdesktop", "szpontinstall-gui")
    for directory, expected in (("/bin", "sh"), ("/usr/bin", "szpontinstall")):
        listing = run("debugfs", "-R", f"ls -p {directory}", root, stdout=subprocess.PIPE,
                      stderr=subprocess.PIPE, text=True, timeout=30).stdout
        require(f"/{expected}/" in listing and not any(f"/{name}/" in listing for name in forbidden),
                f"unexpected CLI contents in {directory}: {listing}")


def cli_from_desktop(iso, image, folder, code, template):
    guid = desktop_iso_wizard(iso, image, folder, "cli")
    check_cli_payload(folder / "root.img")
    verify_all_from_iso(iso, image, "cli-from-desktop", full_iso=True, profile="cli")
    boot_installed_cli(iso.parent, image, guid, code, template, "installer-cli-from-desktop")


@contextmanager
def installed_session(guest, profile, phase, *, device=None):
    fatal = r"SzpontOS UEFI rescue:|Graphical (?:desktop )?session terminated|X11 session ended"
    if profile == "cli":
        fatal += r"|graphical desktop|\[startx\]"
    guest.fatal_serial = re.compile(fatal)
    try:
        with guest:
            yield guest
        if profile == "cli":
            # Include the serial tail collected at QEMU shutdown.
            if failure := guest.fatal_serial.search(guest.output.decode(errors="replace")):
                raise RuntimeError(f"unexpected CLI boot output: {failure[0]}")
            require(b"[INIT] Started terminal session '/bin/sh' on console" in guest.output,
                    "missing console shell")
    except Exception as exc:
        location = f"; root {device}" if device else ""
        raise RuntimeError(f"UEFI {profile} {phase}: {exc}{location}; see {guest.log}") from exc


def installed_disk_regions(image, device, profile, log):
    root = partitions(image)[1]
    size = image.stat().st_size
    regions = outside_root_ranges(root, size, f"UEFI {profile} first: {image.name} ({device})", log)
    return size, regions


def cli_markers():
    return {f"{directory}/cli-check.txt": f"cli-{uuid.uuid4().hex}"
            for directory in ("/home/szpont", "/etc")}


def check_cli_boot(guest, guid, markers, phase):
    check_running_root(guest, guid, "/dev/sda2")
    require("SzpontOS" in guest.command("uname -s").splitlines(), "CLI shell failed")
    if phase == "first":
        for path, token in markers.items():
            guest.command(f"echo {token} > {path}")
        guest.command("/bin/sync")
    else:
        for path, token in markers.items():
            check_cli_marker(guest, path, token)
    guest.poweroff()


def boot_installed_cli(build, image, guid, code, template, name):
    variables = image.parent / "vars.fd"
    shutil.copyfile(template, variables)
    markers = cli_markers()
    size, regions = installed_disk_regions(image, "/dev/sda", "cli", build / f"uefi-4cpu-{name}-first.log")
    disks = [(image, "/dev/sda", size, regions)]
    baseline = image_baseline(disks)
    for phase in ("first", "reboot"):
        def session():
            machine = UefiGuest(build, image, variables, code, 4, f"{name}-{phase}")
            return installed_session(machine, "cli", phase)

        log = build / f"uefi-4cpu-{name}-{phase}.log"
        with checked_image_session(session, disks, baseline, f"UEFI cli {phase}", log) as guest:
            check_cli_boot(guest, guid, markers, phase)
        action = "synced" if phase == "first" else "verified"
        print(f"PASS UEFI CLI without ISO: {phase}, Ext2 console without X11, {action} {', '.join(markers)}", flush=True)


def check_desktop_payload(iso, root):
    with tarfile.open(iso.parent / "initramfs.tar") as live:
        for name in ("usr/bin/startx", "usr/bin/Xorg", "usr/bin/szpontlogin", "usr/bin/szpontdesktop",
                     "etc/rc.conf", "lib/libc.so", "lib/libm.so", "usr/lib/libX11.so.6", "usr/lib/libXfont2.so.2",
                     "usr/lib/libxcb.so.1", "usr/lib/libpixman-1.so.0", "usr/lib/libstdc++.so.6", "usr/lib/libszpontui.so.1"):
            item = live.getmember(name)
            if item.issym():
                link = inode(root, "/" + name)
                require(link[1] == "symlink" and f'"{item.linkname}"' in link[-1], f"desktop link: {name}")
                name = str(Path(name).parent / item.linkname)
                item = live.getmember(name)
            actual = inode(root, "/" + name)
            require(item.isfile() and item.size and actual[1:5] ==
                    ("regular", item.mode, item.uid, item.gid), f"desktop metadata: {name}")
            check_payload_file(root, "desktop payload", live, item, actual[-1])
            if name == "etc/rc.conf":
                with live.extractfile(item) as source:
                    require(b'x11_enable="YES"' in source.read().splitlines(), "X11 disabled")


def check_desktop_only(live, path):
    target = os.fsencode(path[1:])
    for name, expected in ((MAIN_MANIFEST, [b"f"]), (CLI_MANIFEST, [])):
        kinds = [entry.kind for entry in read_manifest(live, name) if entry.path == target]
        require(kinds == expected, f"{name}: expected {expected} for {path}, got {kinds}")


def desktop_install(iso, image, folder):
    guid = desktop_iso_wizard(iso, image, folder, "desktop")
    check_desktop_payload(iso, folder / "root.img")
    verify_all_from_iso(iso, image, "desktop", full_iso=True, profile="desktop")
    with tarfile.open(iso.parent / "initramfs.tar") as live:
        check_desktop_only(live, DESKTOP)
    before = fingerprint(image)
    with m3_workspace(folder, "verify-all-desktop-") as tmp:
        candidate = tmp / "desktop-content.img"
        boot_variant(image, candidate, partitions(image), "desktop-content", partial(mutate_content, path=DESKTOP))
        damaged = fingerprint(candidate)
        verify_all_from_iso(iso, candidate, "desktop-content-cli", full_iso=True, profile="cli")
        require(fingerprint(candidate) == damaged, "CLI verification changed the desktop-content disk")
        verify_all_from_iso(iso, candidate, "desktop-content", full_iso=True, profile="desktop",
                            root_changed=True, path=DESKTOP)
        require(fingerprint(candidate) == damaged, "desktop verification changed the desktop-content disk")
    require(fingerprint(image) == before, "desktop corruption test changed the original disk")
    print("PASS desktop ISO wizard installation, Xorg, SzpontDesktop and runtime libraries", flush=True)
    return guid


class InstalledDesktop(UefiGuest, DesktopControls):
    def __init__(self, directory, image, variables, code, phase, *, spare=None):
        self.directory = directory
        super().__init__(directory, image, variables, code, 4, phase, spare=spare,
                         qmp=image.parent / f"{phase}.sock", desktop=True)

    def mark(self):
        return len(self.output)

    def wait(self, pattern, after=0, timeout=100):
        # The shell and X11 share COM1. Include bytes already read with the prompt.
        self.until(pattern, timeout, offset=after)

    def append_to_open_document(self, marker):
        self.key("ctrl", "end")
        self.type(marker)
        self.key("ret")
        self.key("ctrl", "s")

    def __exit__(self, kind, error, traceback):
        try:
            if error is not None and self.proc.poll() is None:
                try:
                    self.capture(self.log.stem + "-failure")
                except Exception as exc:
                    print(f"Cannot capture failure screen: {exc}", flush=True)
        finally:
            super().__exit__(kind, error, traceback)


@dataclass(frozen=True)
class DesktopMetadata:
    uid: int
    gid: int
    mode: int  # Permission bits; guest numeric-stat also includes S_IFREG.


@dataclass(frozen=True)
class DesktopFile:
    path: str
    text: str
    metadata: DesktopMetadata | None = None
    identity: tuple[int, int] | None = None  # Ext2 inode number and link count

    @property
    def size(self) -> int:
        return len(self.text.encode())


@dataclass(frozen=True)
class DesktopLink:
    path: str
    target: str


@dataclass(frozen=True)
class AbsentEntry:
    path: str


@dataclass(frozen=True)
class DesktopState:
    document: DesktopFile
    controls: tuple[DesktopFile, ...] = ()
    absent: tuple[AbsentEntry, ...] = ()
    check_editor_temps: bool = False
    links: tuple[DesktopLink, ...] = ()

    @property
    def files(self) -> tuple[DesktopFile, ...]:
        return (self.document, *self.controls)


def document_matches(read, document: DesktopFile):
    path, count = document.path, str(document.size)

    def size_matches():
        output = read(f"wc -c {path}")
        return any(line.split() == [count, path] for line in output.splitlines())

    # Avoid streaming partial saves. A rename can also change the size during cat.
    if not size_matches():
        return False
    output = read(f"cat {path}")
    payload = output.partition("__PART_STATUS_0\n")[0]
    return payload.endswith(f"\n{document.text}") and size_matches()


def wait_for_document(guest, document: DesktopFile, timeout=10):
    path, expected = document.path, document.text
    deadline = time.monotonic() + timeout
    preview = repr(expected) if len(expected) <= 128 else f"{expected[:64]!r}...{expected[-64:]!r}"
    failure = f"SzpontEdit save timeout after {timeout}s: {path}, expected {preview} ({document.size} bytes)"

    def remaining():
        budget = deadline - time.monotonic()
        if budget <= 0:
            raise TimeoutError(failure)
        return budget

    def read(command):
        # A read can race the first rename. Only tolerate a completed command's
        # file error; serial failures must abort the session immediately.
        text = guest.command(command, status=(0, 1), timeout=remaining())
        remaining()  # Reject late replies, including the final size check.
        return "" if "__PART_STATUS_1" in text.splitlines() else text

    while not document_matches(read, document):
        time.sleep(min(.2, remaining()))


def document_identity(guest, path, links):
    output = guest.command(f"/bin/ls --inode-stat {path}")
    rows = re.findall(rf"^([1-9][0-9]*) ([0-9]+) {re.escape(path)}$", output, re.M)
    require(len(rows) == 1, f"{path}: expected one inode row: {output!r}")
    number, count = map(int, rows[0])
    require(count == links, f"{path}: links expected {links}, got {count}")
    return number, count


def check_document_metadata(guest, document: DesktopFile):
    path, meta = document.path, document.metadata
    if document.identity is not None:
        number, links = document.identity
        actual, _ = document_identity(guest, path, links)
        require(actual == number, f"{path}: inode expected {number}, got {actual}")
    if meta is None:
        return
    expected = dict(uid=meta.uid, gid=meta.gid, mode=stat.S_IFREG | meta.mode, size=document.size)
    output = guest.command(f"/bin/ls --numeric-stat {path}")
    rows = re.findall(rf"^([0-9]+) ([0-9]+) ([0-7]+) ([0-9]+) {re.escape(path)}$", output, re.M)
    require(len(rows) == 1, f"{path}: expected one numeric metadata row, got {len(rows)}: {output!r}")
    uid, gid, mode, size = rows[0]
    actual = dict(uid=int(uid), gid=int(gid), mode=int(mode, 8), size=int(size))
    for field, value in expected.items():
        fmt = 'o' if field == 'mode' else 'd'
        require(actual[field] == value,
                f"{path}: {field} expected {value:{fmt}}, got {actual[field]:{fmt}}")


def check_desktop_marker(guest, document: DesktopFile):
    path = document.path
    require(document_matches(guest.command, document), f"incorrect desktop marker: {path}, see {guest.log}")


OFFLINE_LIST_LIMIT = 16 * 1024 * 1024
OFFLINE_ROW_LIMIT = 1024


def offline_contents(root, path, size, timeout=30):
    data = bytearray()
    stream_debugfs(root, "cat", path, size, data.extend, timeout)
    return bytes(data)


def check_offline_directory(root, directory, entries, timeout=30, *, check_editor_temps=False,
                            temp_pattern=None):
    missing = {b".", b".."}
    deleted = set()
    for entry in entries:
        names = deleted if isinstance(entry, AbsentEntry) else missing
        names.add(os.fsencode(Path(entry.path).name))
    expected = missing.copy()
    label = f"debugfs ls {directory}"
    row = bytearray()

    def consume(chunk):
        start = 0
        while start < len(chunk):
            end = chunk.find(b"\n", start)
            stop = len(chunk) if end < 0 else end
            require(len(row) + stop - start <= OFFLINE_ROW_LIMIT,
                    f"{label}: row exceeded {OFFLINE_ROW_LIMIT} bytes")
            row.extend(chunk[start:stop])
            if end < 0:
                return
            start = end + 1
            if not row:
                continue
            match = re.fullmatch(rb"/[0-9]+/[0-7]+/[0-9]+/[0-9]+/([^/]+)/[0-9]*/", row)
            require(match, f"{label}: invalid entry")
            name = match[1]
            if name in deleted:
                raise RuntimeError(f"deleted entry reappeared: {diagnostic_name(directory / os.fsdecode(name))}")
            if temp_pattern is not None and name not in expected and re.fullmatch(temp_pattern, name):
                raise RuntimeError(f"{label}: unexpected temporary entry: {directory / os.fsdecode(name)}")
            if check_editor_temps and name not in expected and re.fullmatch(rb"\.szpontedit-[a-zA-Z0-9_-]{6}", name):
                raise RuntimeError(f"{label}: unexpected SzpontEdit temporary entry: {os.fsdecode(name)}")
            missing.discard(name)
            row.clear()

    try:
        stream_debugfs(root, "ls -p", directory, OFFLINE_LIST_LIMIT, consume, timeout)
    except subprocess.TimeoutExpired as exc:
        raise RuntimeError(f"{label}: timed out after {timeout}s") from exc
    require(not row, f"{label}: incomplete listing: unterminated row")
    if missing:
        raise RuntimeError(f"{label}: incomplete listing: missing {diagnostic_name(min(missing))}")


def check_offline_file(root, document: DesktopFile, phase="UEFI desktop offline"):
    number, kind, mode, uid, gid, text = inode(root, document.path)
    require(kind == "regular", f"type expected regular, got {kind}")
    if document.identity is not None:
        expected_number, links = document.identity
        require(number == expected_number, f"inode expected {expected_number}, got {number}")
        counts = re.findall(r"^Links:[ \t]+([0-9]+)(?=\s|$)", text, re.M)
        require(counts == [str(links)], f"links expected {links}, got {counts}")
    meta = document.metadata
    if meta is not None:
        require(mode == meta.mode, f"mode expected {meta.mode:04o}, got {mode:04o}")
        require(uid == meta.uid, f"uid expected {meta.uid}, got {uid}")
        require(gid == meta.gid, f"gid expected {meta.gid}, got {gid}")
    size = inode_size(text)
    expected = document.text.encode()
    require(size == len(expected), f"size expected {len(expected)}, got {size}")
    actual = offline_contents(root, document.path, size)
    compare_bytes(phase, document.path, expected, actual)


def check_cli_document(root, phase):
    path = "/home/szpont/Documents/cli-check.txt"
    text = "Zażółć gęślą jaźń\n" + ("Wersja 1\n" if phase == "first" else "SzpontOS\n")
    expected = text.encode("utf-8")
    try:
        _, kind, mode, uid, gid, stat = inode(root, path)
        require((kind, mode, uid, gid) == ("regular", 0o600, 1000, 1000),
                f"expected regular 0600 1000:1000, got {kind} {mode:04o} {uid}:{gid}")
        size = inode_size(stat)
        stream_compare(f"{phase} boot", path, expected, partial(stream_debugfs, root, "cat", path), size=size)
        check_offline_directory(root, Path(path).parent, (DesktopFile(path, text), AbsentEntry(path + ".new")))
    except ByteDifference:
        raise
    except (RuntimeError, OSError, subprocess.SubprocessError) as exc:
        raise RuntimeError(f"{phase} boot: {path}: {exc}") from exc


def check_cli_settings_directory(root, phase):
    directory = Path("/home/szpont/.config/szpontos")
    profile = directory / "appearance.conf"
    try:
        check_offline_directory(root, directory, (DesktopFile(str(profile), ""),),
                                temp_pattern=rb"\.szpont-[A-Za-z0-9_-]{6}")
    except (RuntimeError, OSError, subprocess.SubprocessError) as exc:
        raise RuntimeError(f"{phase} boot: {directory}: {exc}") from exc


def check_offline_link(root, link: DesktopLink):
    # Short Ext2 links live in the inode. Use only the bounded stat output.
    _, kind, _, _, _, text = inode(root, link.path)
    require(kind == "symlink", f"type expected symlink, got {kind}")
    require(inode_size(text) == len(link.target.encode()), "incorrect symlink size")
    targets = [line for line in text.splitlines() if line.startswith("Fast link dest:")]
    require(targets == [f'Fast link dest: "{link.target}"'], f"expected symlink target {link.target}")


def check_offline_entries(root, state: DesktopState):
    directories = {}
    document_dirs = {Path(file.path).parent for file in state.files}
    for entry in (*state.files, *state.links, *state.absent):
        directories.setdefault(Path(entry.path).parent, []).append(entry)
    for directory, entries in directories.items():
        check_offline_directory(root, directory, entries,
                                check_editor_temps=state.check_editor_temps and directory in document_dirs)


def check_offline_desktop(image, state: DesktopState):
    # The install-time root.img predates all desktop sessions.
    path = state.document.path
    try:
        with m3_workspace(image.parent, "desktop-ext2-") as tmp:
            root = tmp / "root.img"
            extract(image, partitions(image)[1], root)
            check_ext2(root)
            for document in state.files:
                path = document.path
                check_offline_file(root, document)
            for link in state.links:
                path = link.path
                check_offline_link(root, link)
            path = state.document.path
            check_offline_entries(root, state)
    except ByteDifference:
        raise
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
        raise RuntimeError(f"UEFI desktop offline: {path}: {exc}") from exc


def initial_desktop_state(*, editor: bool) -> DesktopState:
    token = "desktop-" + uuid.uuid4().hex
    if not editor:
        return DesktopState(DesktopFile(f"/home/szpont/{token}.txt", f"{token}\n"))
    document = DesktopFile("/home/szpont/desktop-check.txt", f"{token}\n", DesktopMetadata(1000, 1000, 0o600))
    leftover = DesktopFile("/home/szpont/.szpontedit-Az_9-0", f"interrupted-{uuid.uuid4().hex}\n")
    return DesktopState(document, controls=(leftover,), absent=(AbsentEntry(f"/home/szpont/{token}-delete.txt"),),
                        check_editor_temps=True)


def append_desktop_marker(guest, state: DesktopState, prefix: str) -> DesktopState:
    marker = prefix + uuid.uuid4().hex
    guest.append_to_open_document(marker)
    document = replace(state.document, text=state.document.text + marker + "\n")
    wait_for_document(guest, document)
    return replace(state, document=document)


def begin_replacement(guest, path):
    # The confirmation dialog holds save_to's snapshot until we invoke store_file.
    start = guest.mark()
    guest.choose_document(path, "ctrl", "shift", "s", wait_after_submit=False)
    guest.wait(r"\[SzpontEdit\] Awaiting replacement confirmation\n", start, timeout=10)


def expect_replacement_rejection(guest, control, reason):
    check_desktop_marker(guest, control)
    check_document_metadata(guest, control)
    start = guest.mark()
    guest.key("tab")  # Cancel -> Replace file
    guest.key("ret")
    guest.wait(rf"\[SzpontEdit\] Save rejected: {reason}\n", start, timeout=10)
    check_desktop_marker(guest, control)
    check_document_metadata(guest, control)


def check_replacement_conflict(guest, path, token):
    guest.command(f"echo pending > {path}")
    begin_replacement(guest, path)
    guest.command(f"echo {token} > {path}")
    expect_replacement_rejection(guest, DesktopFile(path, f"{token}\n"), "destination changed")


def check_permission_conflict(guest, token) -> DesktopFile:
    path = "/home/szpont/protected.txt"
    control = DesktopFile(path, f"protected-{token}\n", DesktopMetadata(1000, 1000, 0o644))
    guest.command(f"echo protected-{token} > {path}")
    guest.command(f"/bin/chown 1000:1000 {path}")
    guest.command(f"/bin/chmod 0644 {path}")
    check_desktop_marker(guest, control)
    check_document_metadata(guest, control)
    begin_replacement(guest, path)
    guest.command(f"/bin/chmod 0600 {path}")
    protected = replace(control, metadata=replace(control.metadata, mode=0o600))
    expect_replacement_rejection(guest, protected, "destination permissions changed")
    return protected


def replace_identical(guest, document: DesktopFile):
    # Allocate while the original still exists so Ext2 cannot reuse its inode.
    temp = document.path + ".new"
    guest.command(f"echo {document.text.rstrip()} > {temp}")
    guest.command(f"/bin/chown 1000:1000 {temp}")
    guest.command(f"/bin/chmod 0600 {temp}")
    guest.command(f"/usr/bin/rename {temp} {document.path}")


def create_document(guest, original: DesktopFile):
    path = original.path
    guest.command(f"echo {original.text.rstrip()} > {path}")
    guest.command(f"/bin/chown 1000:1000 {path}")
    guest.command(f"/bin/chmod {original.metadata.mode:04o} {path}")
    check_desktop_marker(guest, original)
    check_document_metadata(guest, original)


def open_document(guest, path, timeout=10):
    start = guest.choose_document(path, "ctrl", "o", wait_after_submit=False)
    try:
        guest.wait(r"\[SzpontEdit\] Document opened\n", start, timeout=timeout)
    except TimeoutError as exc:
        raise TimeoutError(f"SzpontEdit document open timeout after {timeout}s: {path}") from exc


def open_and_edit(guest, original: DesktopFile, edit: str):
    create_document(guest, original)
    edit_document(guest, original.path, edit)


def edit_document(guest, path, edit: str):
    open_document(guest, path)
    guest.key("ctrl", "end")
    guest.type(edit)
    guest.key("ret")


def check_absent(guest, entry: AbsentEntry):
    output = guest.command(f"/bin/ls --numeric-stat {entry.path}", status=1)
    require(f"{entry.path}: No such file or directory" in output.splitlines(),
            f"cannot confirm deletion of {entry.path}: {output!r}")


def check_deleted_document(guest, state: DesktopState) -> DesktopState:
    token = uuid.uuid4().hex
    original = DesktopFile("/home/szpont/removed.txt", f"source-{token}\n", state.document.metadata)
    removed = AbsentEntry(original.path)
    edit = f"unsaved-{token}"
    copy = DesktopFile("/home/szpont/rescued.txt", original.text + edit + "\n", original.metadata)
    open_and_edit(guest, original, edit)
    guest.command(f"/bin/rm {original.path}")
    check_absent(guest, removed)
    start = guest.mark()
    guest.key("ctrl", "s")
    guest.wait(r"\[SzpontEdit\] Save rejected: file deleted on disk\n", start, timeout=10)
    check_absent(guest, removed)
    guest.choose_document(copy.path, "ctrl", "shift", "s", wait_after_submit=False)
    wait_for_document(guest, copy)
    check_document_metadata(guest, copy)
    check_absent(guest, removed)
    return replace(state, controls=(*state.controls, copy), absent=(*state.absent, removed))


def check_desktop_link(guest, link: DesktopLink):
    output = guest.command(f"/usr/bin/readlink {link.path}")
    require(output.splitlines().count(link.target) == 1, f"{link.path}: expected symlink target {link.target}")


def check_symlink_document(guest, state: DesktopState) -> DesktopState:
    token = uuid.uuid4().hex
    original = DesktopFile("/home/szpont/linked.txt", f"local-{token}\n", state.document.metadata)
    target = DesktopFile("/home/szpont/target.txt", f"control-{token}\n", original.metadata)
    link = DesktopLink(original.path, target.path)
    edit = f"pending-{token}"
    copy = DesktopFile("/home/szpont/salvaged.txt", original.text + edit + "\n", original.metadata)

    def check_replacement():
        check_desktop_link(guest, link)
        check_document_metadata(guest, target)
        check_desktop_marker(guest, target)

    create_document(guest, target)
    open_and_edit(guest, original, edit)
    guest.command(f"/bin/rm {link.path}")
    guest.command(f"/usr/bin/ln -s {link.target} {link.path}")
    check_replacement()
    start = guest.mark()
    guest.key("ctrl", "s")
    guest.wait(r"\[SzpontEdit\] Save rejected: file unavailable on disk\n", start, timeout=10)
    check_replacement()
    guest.choose_document(copy.path, "ctrl", "shift", "s", wait_after_submit=False)
    wait_for_document(guest, copy)
    check_document_metadata(guest, copy)
    check_replacement()
    return replace(state, controls=(*state.controls, target, copy), links=(*state.links, link))


def check_directory_denial(guest, state: DesktopState) -> DesktopState:
    token = uuid.uuid4().hex
    folder = "/home/szpont/locked"
    original = DesktopFile(f"{folder}/source.txt", f"original-{token}\n", state.document.metadata)
    edit = f"draft-{token}"
    copy = DesktopFile("/home/szpont/draft.txt", original.text + edit + "\n", original.metadata)
    guest.command(f"/bin/mkdir {folder}")
    guest.command(f"/bin/chmod 0755 {folder}")
    open_and_edit(guest, original, edit)
    guest.command(f"/bin/chmod 0555 {folder}")
    start = guest.mark()
    guest.key("ctrl", "s")
    guest.wait(r"\[SzpontEdit\] Save rejected: temporary file permission denied\n", start, timeout=10)
    check_desktop_marker(guest, original)
    check_document_metadata(guest, original)
    guest.choose_document(copy.path, "ctrl", "shift", "s", wait_after_submit=False)
    wait_for_document(guest, copy)
    check_document_metadata(guest, copy)
    check_desktop_marker(guest, original)
    check_document_metadata(guest, original)
    return replace(state, controls=(*state.controls, original, copy))


def check_ownership_conflict(guest, state: DesktopState) -> DesktopState:
    token = uuid.uuid4().hex
    original = DesktopFile("/home/szpont/group.txt", f"group-{token}\n", state.document.metadata)
    edit = f"private-{token}"
    copy = DesktopFile("/home/szpont/private.txt", original.text + edit + "\n", original.metadata)
    open_and_edit(guest, original, edit)
    # Change the group in place; owner read access survives even with mode 0600.
    guest.command(f"/bin/chown 1000:0 {original.path}")
    changed = replace(original, metadata=replace(original.metadata, gid=0))

    def check_original():
        check_desktop_marker(guest, changed)
        check_document_metadata(guest, changed)

    check_original()
    start = guest.mark()
    guest.key("ctrl", "s")
    guest.wait(r"\[SzpontEdit\] Save rejected: file ownership changed on disk\n", start, timeout=10)
    check_original()
    guest.choose_document(copy.path, "ctrl", "shift", "s", wait_after_submit=False)
    wait_for_document(guest, copy)
    check_document_metadata(guest, copy)
    check_original()
    return replace(state, controls=(*state.controls, changed, copy))


def check_hardlinked_document(guest, state: DesktopState) -> DesktopState:
    token = uuid.uuid4().hex
    original = DesktopFile("/home/szpont/shared.txt", f"shared-{token}\n", state.document.metadata)
    alias = "/home/szpont/alias.txt"
    edit = f"extra-{token}"
    copy = DesktopFile("/home/szpont/separate.txt", original.text + edit + "\n", original.metadata)
    open_and_edit(guest, original, edit)
    guest.command(f"/usr/bin/ln {original.path} {alias}")
    original = replace(original, identity=document_identity(guest, original.path, 2))
    sibling = replace(original, path=alias)

    def check_pair():
        for file in (original, sibling):
            check_document_metadata(guest, file)
            check_desktop_marker(guest, file)

    check_pair()
    start = guest.mark()
    guest.key("ctrl", "s")
    guest.wait(r"\[SzpontEdit\] Save rejected: file has multiple hard links\n", start, timeout=10)
    check_pair()
    guest.choose_document(copy.path, "ctrl", "shift", "s", wait_after_submit=False)
    wait_for_document(guest, copy)
    check_document_metadata(guest, copy)
    copy = replace(copy, identity=document_identity(guest, copy.path, 1))
    require(copy.identity[0] != original.identity[0], f"{copy.path}: recovery reused shared inode")
    check_pair()
    return replace(state, controls=(*state.controls, original, sibling, copy))


def check_special_document(guest, state: DesktopState) -> DesktopState:
    token = uuid.uuid4().hex
    metadata = replace(state.document.metadata, mode=0o1600)
    original = DesktopFile("/home/szpont/sticky.txt", f"sticky-{token}\n", metadata)
    edit = f"added-{token}"
    copy = DesktopFile("/home/szpont/plain.txt", original.text + edit + "\n", state.document.metadata)
    create_document(guest, original)
    original = replace(original, identity=document_identity(guest, original.path, 1))

    def check_original():
        check_document_metadata(guest, original)
        check_desktop_marker(guest, original)

    edit_document(guest, original.path, edit)
    start = guest.mark()
    guest.key("ctrl", "s")
    guest.wait(r"\[SzpontEdit\] Save rejected: file has special permission bits\n", start, timeout=10)
    check_original()
    guest.choose_document(copy.path, "ctrl", "shift", "s", wait_after_submit=False)
    wait_for_document(guest, copy)
    check_document_metadata(guest, copy)
    copy = replace(copy, identity=document_identity(guest, copy.path, 1))
    require(copy.identity[0] != original.identity[0], f"{copy.path}: recovery reused original inode")
    check_original()
    return replace(state, controls=(*state.controls, original, copy))


def check_editor_conflict(guest, state: DesktopState, control_token: str) -> DesktopState:
    token = uuid.uuid4().hex
    path = "/home/szpont/conflict.txt"
    external = DesktopFile(path, f"external-{token}\n")
    copy = DesktopFile("/home/szpont/recovered.txt", f"base-{token}\nedit-{token}\n", state.document.metadata)
    original = DesktopFile(path, f"base-{token}\n", state.document.metadata)
    open_and_edit(guest, original, f"edit-{token}")
    guest.command(f"echo external-{token} > {path}")
    check_desktop_marker(guest, external)

    start = guest.mark()
    guest.key("ctrl", "s")
    guest.wait(r"\[SzpontEdit\] Save rejected: file changed on disk\n", start, timeout=10)
    check_desktop_marker(guest, external)

    guest.command(f"echo base-{token} > {path}")
    check_desktop_marker(guest, original)
    check_document_metadata(guest, original)
    replace_identical(guest, original)
    check_desktop_marker(guest, original)
    check_document_metadata(guest, original)
    start = guest.mark()
    guest.key("ctrl", "s")
    guest.wait(r"\[SzpontEdit\] Save rejected: file replaced on disk\n", start, timeout=10)
    check_desktop_marker(guest, original)
    check_document_metadata(guest, original)

    for entry in state.absent:
        check_replacement_conflict(guest, entry.path, control_token)

    protected = check_permission_conflict(guest, token)
    begin_replacement(guest, protected.path)
    replace_identical(guest, protected)
    expect_replacement_rejection(guest, protected, "destination replaced")
    guest.choose_document(copy.path, "ctrl", "shift", "s", wait_after_submit=False)
    wait_for_document(guest, copy)
    check_document_metadata(guest, copy)
    check_desktop_marker(guest, original)
    check_document_metadata(guest, original)
    return replace(state, controls=(*state.controls, original, protected, copy))


def prepare_desktop_session(guest, state: DesktopState, *, editor: bool) -> DesktopState:
    document = state.document
    token = document.text.removesuffix("\n")
    if not editor:
        guest.command(f"echo {token} > {document.path}")
        guest.command("/bin/sync")
        return state

    leftover, = state.controls
    leftover_token = leftover.text.removesuffix("\n")
    guest.command(f"echo {leftover_token} > {leftover.path}")
    check_desktop_marker(guest, leftover)
    guest.command("/bin/sync")
    guest.save_document(document.path, token, wait_after_submit=False)
    wait_for_document(guest, document)
    check_document_metadata(guest, document)

    sibling = DesktopFile(str(Path(document.path).with_name("notes.txt")), f"notes-{uuid.uuid4().hex}\n",
                          DesktopMetadata(1000, 1000, 0o640))
    create_document(guest, sibling)
    sibling = replace(sibling, identity=document_identity(guest, sibling.path, 1))
    require(sibling.identity != document_identity(guest, document.path, 1),
            f"{sibling.path}: shares inode with {document.path}")
    state = replace(state, controls=(*state.controls, sibling))

    # Double only the seed line so each save marker occurs exactly once.
    while state.document.size <= 4096:
        for key in ("a", "c", "end", "v"):
            guest.key("ctrl", key)
        state = replace(state, document=replace(state.document, text=state.document.text * 2))
    # Ctrl+S replaces the existing file via SzpontEdit's rename.
    state = append_desktop_marker(guest, state, "replace-")
    check_document_metadata(guest, state.document)
    check_document_metadata(guest, sibling)
    check_desktop_marker(guest, sibling)
    guest.capture("first-szpontedit")
    state = check_editor_conflict(guest, state, token)
    pending_removals = state.absent  # Never clean up an accidentally recreated document.
    state = check_deleted_document(guest, state)
    state = check_symlink_document(guest, state)
    state = check_directory_denial(guest, state)
    state = check_ownership_conflict(guest, state)
    state = check_hardlinked_document(guest, state)
    state = check_special_document(guest, state)
    guest.key("alt", "f4")
    guest.command("/bin/sync")
    for entry in pending_removals:
        guest.command(f"/bin/rm {entry.path}")
    return state


def verify_reboot_session(guest, state: DesktopState, *, editor: bool) -> DesktopState:
    """Verify state after a cold reboot and return the final expected state."""
    for entry in state.absent:
        check_absent(guest, entry)
    for link in state.links:
        check_desktop_link(guest, link)
    for document in state.files:
        check_document_metadata(guest, document)
        check_desktop_marker(guest, document)
    if not editor:
        return state

    guest.launch("szpontedit")
    open_document(guest, state.document.path)
    state = append_desktop_marker(guest, state, "reboot-")
    check_document_metadata(guest, state.document)
    guest.capture("reboot-szpontedit")

    marker = "short-" + uuid.uuid4().hex
    shortened = replace(state.document, text=marker + "\n")
    require(shortened.size < 4096 < state.document.size,
            f"expected multiblock shrink, got {state.document.size} -> {shortened.size} bytes")
    guest.key("ctrl", "a")
    guest.type(marker)
    guest.key("ret")
    guest.key("ctrl", "s")
    wait_for_document(guest, shortened)
    check_document_metadata(guest, shortened)
    guest.key("alt", "f4")
    return replace(state, document=shortened)


def desktop_boot(iso, image, folder, code, template, *, editor=False):
    guid = desktop_install(iso, image, folder)
    boot_installed_desktop(iso.parent, image, guid, code, template, editor=editor)


def boot_installed_desktop(build, image, guid, code, template, *, editor=False, spare=None):
    variables = image.parent / "vars.fd"
    shutil.copyfile(template, variables)
    artifacts = Path(tempfile.mkdtemp(prefix="desktop-uefi-", dir=build))
    print(f"Installed desktop logs and screenshots: {artifacts}", flush=True)
    state = initial_desktop_state(editor=editor)
    target = "/dev/sdb" if spare else "/dev/sda"
    size, regions = installed_disk_regions(image, target, "desktop", artifacts / "uefi-4cpu-first.log")
    disks = [(image, target, size, regions)]
    if spare:
        spare_size = spare.stat().st_size
        disks.append((spare, "/dev/sda", spare_size, [("whole disk", 0, spare_size)]))
    baseline = image_baseline(disks)
    for phase, neighbor in (("first", spare), ("reboot", None), ("third", None)):
        if phase != "first":
            disks = [(image, "/dev/sda", size, regions)]
        device = disks[0][1] + "2"
        log = artifacts / f"uefi-4cpu-{phase}.log"

        def session():
            try:
                machine = InstalledDesktop(artifacts, image, variables, code, phase, spare=neighbor)
            except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
                raise RuntimeError(f"UEFI desktop {phase}: {exc}; root {device}; see {log}") from exc
            return installed_session(machine, "desktop", phase, device=device)

        with checked_image_session(session, disks, baseline, f"UEFI desktop {phase}", log) as guest:
            # Xorg startup output on COM1 can splice into shell status lines.
            guest.wait(r"\[startx\] Starting X11 Server: /usr/bin/Xorg :0", timeout=guest.boot_timeout)
            guest.wait(LOGIN_READY, timeout=guest.boot_timeout)
            check_running_root(guest, guid, device)
            time.sleep(.8)
            guest.capture(phase + "-login")
            guest.login()
            guest.capture(phase + "-desktop")
            if phase == "first":
                state = prepare_desktop_session(guest, state, editor=editor)
            else:
                # Only the second session edits the document. The third must
                # observe the shortened version without rewriting it.
                state = verify_reboot_session(guest, state, editor=editor and phase == "reboot")
            guest.logout()
            guest.fatal_serial = None  # Poweroff can now end X11 normally.
            guest.poweroff()
        if editor:
            try:
                check_offline_desktop(image, state)
            except RuntimeError as exc:
                raise RuntimeError(f"UEFI desktop {phase}: {exc}; root {device}; see {log}") from exc
        print(f"PASS UEFI desktop without ISO: {phase}, {device} PARTUUID={guid}, login and {state.document.path}", flush=True)


def changed_guid(guid):
    # Change just the first hex digit, preserving UUID version and variant.
    return ("1" if guid[0] == "0" else "0") + guid[1:]


DUAL_CASES = {"partuuid-fstab-missing": "missing", "partuuid-fstab-partuuid": "partuuid"}


def commit_snapshot(root, case):
    if case == "missing":
        check_missing(root, MARKER, FSTAB)
        return None
    path = "/real-etc/szpontinstall.commit" if case == "etc-symlink" else MARKER
    return path, inode(root, path)[1:5], contents(root, path)


def check_commit_snapshot(root, snapshot):
    if snapshot is None:
        check_missing(root, MARKER, FSTAB)
        return
    path, metadata, data = snapshot
    if path != MARKER:
        link = inode(root, "/etc")
        require(link[1] == "symlink" and 'Fast link dest: "real-etc"' in link[-1],
                "/etc: expected symlink to real-etc")
    actual = inode(root, path)[1:5]
    for field, before, after in zip(("type", "mode", "UID", "GID"), metadata, actual, strict=True):
        if field == "mode":
            before, after = f"{before:04o}", f"{after:04o}"
        require(before == after, f"{path}: changed {field}: expected {before}, got {after}")
    require(contents(root, path) == data, f"{path}: changed contents")


def mutate_commit(root, case, guid):
    if case == "partuuid-init":
        mutate_commit(root, "partuuid", guid)
        mutate_content(root, case, guid, marker_guid=changed_guid(guid))
        return

    if case in DUAL_CASES:
        # mutate_fstab expects the original marker. Recheck fstab after changing it.
        mutate_fstab(root, DUAL_CASES[case], guid)
        mutate_commit(root, "partuuid", guid)
        if DUAL_CASES[case] == "missing":
            check_missing(root, FSTAB, MARKER)
        else:
            check_fstab(root, changed_guid(guid))
        return

    if case == "etc-symlink":
        original = inode(root, "/etc")
        for command in ("ln /etc /real-etc", "unlink /etc", "symlink /etc real-etc"):
            run("debugfs", "-w", "-R", command, root, timeout=30)
        link = inode(root, "/etc")
        require(link[1] == "symlink" and 'Fast link dest: "real-etc"' in link[-1], link[-1])
        require(inode(root, "/real-etc")[:2] == (original[0], "directory"), "incorrect /etc target")
        check_commit(root, guid, path="/real-etc/szpontinstall.commit")
        check_fstab(root, guid, path="/real-etc/fstab")
        return

    mode, uid, gid = 0o644, 0, 0
    if case == "missing":
        command = f"rm {MARKER}"
    elif case == "partuuid":
        guid = changed_guid(guid)
        command = f"zap_block -f {MARKER} -o {len(PREFIX)} -l 1 -p {ord(guid[0])} 0"
    else:
        mode, uid, gid = {"uid": (0o644, 1000, 0), "gid": (0o644, 0, 1000),
                          "mode": (0o600, 0, 0)}[case]
        value = {"mode": f"0{0o100000 | mode:o}", "uid": uid, "gid": gid}[case]
        command = f"set_inode_field {MARKER} {case} {value}"
    run("debugfs", "-w", "-R", command, root, timeout=30)
    # debugfs may report command errors with exit status zero. Read back independently.
    if case == "missing":
        check_missing(root, MARKER, FSTAB)
    else:
        check_commit(root, guid, mode, uid, gid)


def fstab_variant_data(case, guid):
    entry = f"PARTUUID={guid} / ext2 rw 0 1\n"
    return {
        "valid": "# Installed system\n" + entry + "tmpfs /tmp tmpfs rw 0 0\n",
        "partuuid": entry.replace(guid, changed_guid(guid)),
        "ext4": entry.replace("ext2", "ext4"),
        "duplicate": entry * 2,
    }[case].encode()


def check_fstab_variant(root, case, guid):
    if case == "symlink":
        link = inode(root, FSTAB)
        require(link[1] == "symlink" and 'Fast link dest: "fstab.real"' in link[-1], link[-1])
        check_fstab(root, guid, path=FSTAB + ".real")
    elif case == "missing":
        check_missing(root, FSTAB, MARKER)
    else:
        require(inode(root, FSTAB)[1:5] == ("regular", 0o644, 0, 0), f"{case}: fstab metadata")
        require(contents(root, FSTAB) == fstab_variant_data(case, guid), f"{case}: fstab contents")
    check_commit(root, guid)


def mutate_fstab(root, case, guid):
    def edit(command):
        run("debugfs", "-w", "-R", command, root.name, cwd=root.parent, timeout=30)

    if case == "symlink":
        # Move the original inode without changing its link count.
        edit(f"ln {FSTAB} {FSTAB}.real")
        edit(f"unlink {FSTAB}")
        edit(f"symlink {FSTAB} fstab.real")
    elif case == "missing":
        edit(f"rm {FSTAB}")
    else:
        source = root.parent / "fstab"
        source.write_bytes(fstab_variant_data(case, guid))
        source.chmod(0o644)
        edit(f"rm {FSTAB}")
        edit(f"write {source.name} {FSTAB}")
        for field in ("uid", "gid"):
            edit(f"set_inode_field {FSTAB} {field} 0")
    check_fstab_variant(root, case, guid)


@dataclass(frozen=True)
class MetadataCase:
    path: str
    field: str
    value: int
    state: str
    boot: str
    comparison: str = "unchecked"


@dataclass(frozen=True)
class MetadataSnapshot:
    objects: dict
    fstab: bytes
    commit: bytes
    init: bytes


METADATA_CASES = {
    "etc-uid": MetadataCase("/etc", "uid", 1000, "invalid-etc", "rescue"),
    "etc-gid": MetadataCase("/etc", "gid", 1000, "invalid-etc", "rescue"),
    "etc-group-write": MetadataCase("/etc", "mode", 0o775, "invalid-etc", "rescue"),
    "etc-other-write": MetadataCase("/etc", "mode", 0o757, "invalid-etc", "rescue"),
    "fstab-uid": MetadataCase(FSTAB, "uid", 1000, "invalid-fstab", "rescue"),
    "fstab-gid": MetadataCase(FSTAB, "gid", 1000, "invalid-fstab", "rescue"),
    "fstab-group-write": MetadataCase(FSTAB, "mode", 0o664, "invalid-fstab", "rescue"),
    "fstab-other-write": MetadataCase(FSTAB, "mode", 0o646, "invalid-fstab", "rescue"),
    # The ISO manifest records /etc as 0755 but excludes the generated fstab.
    "etc-0750": MetadataCase("/etc", "mode", 0o750, "committed", "disk", "etc-mode"),
    "fstab-0600": MetadataCase(FSTAB, "mode", 0o600, "committed", "disk", "match"),
    # Boot trust is independent of both installation identity and exact ISO modes.
    "bin-uid": MetadataCase("/bin", "uid", 1000, "committed", "rescue", "bin-mode"),
    "bin-group-write": MetadataCase("/bin", "mode", 0o775, "committed", "rescue", "bin-mode"),
    "bin-0750": MetadataCase("/bin", "mode", 0o750, "committed", "disk", "bin-mode"),
    "init-gid": MetadataCase(INIT, "gid", 1000, "committed", "rescue", "init-mode"),
    "init-other-write": MetadataCase(INIT, "mode", 0o757, "committed", "rescue", "init-mode"),
    "init-0750": MetadataCase(INIT, "mode", 0o750, "committed", "disk", "init-mode"),
}


def mutate_metadata(root, case, guid):
    spec = METADATA_CASES[case]
    expected = {path: inode(root, path)[:5] for path in ("/etc", FSTAB, "/bin", INIT)}
    for path in ("/etc", "/bin", INIT):
        kind = "regular" if path == INIT else "directory"
        require(expected[path][1:] == (kind, 0o755, 0, 0), f"unexpected original {path} metadata")
    check_fstab(root, guid)
    number, kind, mode, uid, gid = expected[spec.path]
    fields = dict(mode=mode, uid=uid, gid=gid)
    fields[spec.field] = spec.value
    expected[spec.path] = (number, kind, fields["mode"], fields["uid"], fields["gid"])
    snapshot = MetadataSnapshot(expected,
                                f"PARTUUID={guid} / ext2 rw 0 1\n".encode(),
                                contents(root, MARKER), contents(root, INIT))
    value = spec.value
    if spec.field == "mode":
        file_type = stat.S_IFDIR if kind == "directory" else stat.S_IFREG
        value = f"0{file_type | value:o}"
    run("debugfs", "-w", "-R", f"set_inode_field {spec.path} {spec.field} {value}", root, timeout=30)
    return snapshot


def check_metadata_snapshot(root, case, snapshot):
    for path, expected in snapshot.objects.items():
        actual = inode(root, path)[:5]
        require(actual == expected, f"{case}: {path}: expected {expected}, got {actual}")
    require(contents(root, FSTAB) == snapshot.fstab, f"{case}: changed fstab contents")
    require(contents(root, MARKER) == snapshot.commit, f"{case}: changed commit contents")
    require(contents(root, INIT) == snapshot.init, f"{case}: changed init contents")


def mutate_installed_library(root, case, guid):
    mutate_library(root, case)
    check_commit(root, guid)
    check_fstab(root, guid)


def mutate_content(root, case, guid, *, marker_guid=None, path=INIT):
    metadata = inode(root, path)[:5]
    original = contents(root, path)
    require(metadata[1] == "regular" and original, f"expected non-empty regular file: {path}")
    # Edit the data block in place; compare the entire readback, including length.
    byte = original[0] ^ 1
    run("debugfs", "-w", "-R", f"zap_block -f {path} -o 0 -l 1 -p {byte} 0", root, timeout=30)
    require(contents(root, path) == bytes([byte]) + original[1:], f"{case}: expected one changed byte in {path}")
    require(inode(root, path)[:5] == metadata, f"{case}: changed inode or metadata for {path}")
    check_commit(root, marker_guid if marker_guid is not None else guid)
    check_fstab(root, guid)


def boot_variant(image, candidate, parts, case, mutate):
    if case == "valid" and mutate is mutate_commit:
        sparse_copy(image, candidate)
        return
    part = parts[1]
    root = candidate.parent / "root.img"
    sparse_copy(image.parent / "root.img", root)
    mutate(root, case, part["partuuid"])
    check_ext2(root)
    assemble_image(image, candidate, part, root)
    require(partitions(candidate) == parts, f"{case}: changed GPT")


def check_running_root(guest, guid, device):
    require("SzpontOS UEFI rescue:" not in guest.boot, str(guest.log))
    require(f"[BOOT] Starting /bin/init from {device} as PID 1" in guest.boot, str(guest.log))
    mounts = guest.command("mount")
    require(f"{device} on / type ext2 (rw)" in mounts, mounts)
    cmdline = guest.command("cat /proc/cmdline")
    require(f"root=PARTUUID={guid} rootfstype=ext2 rw szpontinstall.require_commit" in cmdline,
            f"expected committed Ext2 root PARTUUID={guid}, got: {cmdline}")


def check_disk_boot(guest, guid, device):
    check_running_root(guest, guid, device)
    guest.poweroff()


def check_rescue(guest, reason):
    before, help_text, _ = guest.boot.partition(RESCUE_HELP)
    require(help_text and reason in before.splitlines() and guest.boot.splitlines().count(reason) == 1,
            f"expected {reason}: {guest.log}")
    require("[BOOT] Starting /bin/init from" not in guest.boot and
            "Cannot unmount rejected root" not in guest.boot, str(guest.log))
    mounts = guest.command("mount")
    require("rootfs on / type ramfs" in mounts and "ext2" not in mounts, mounts)
    require("SzpontOS" in guest.command("uname -s").splitlines(), f"rescue shell: {guest.log}")


def power_loss(build, image, folder, parts, code, template, *, fsync=False):
    root = parts[1]
    guid = root["partuuid"]
    path = "/etc/power-loss.txt"
    token = f"synced-{uuid.uuid4().hex}"
    document = "/etc/power-loss-document.txt"
    temp = document + ".new"
    old = f"old-{uuid.uuid4().hex}"
    new = f"new-{uuid.uuid4().hex}"
    scenario = "power-loss-fsync" if fsync else "power-loss"
    candidate = folder / f"{scenario}.img"
    variables = folder / f"{scenario}-vars.fd"
    sparse_copy(image, candidate)
    shutil.copyfile(template, variables)
    size = candidate.stat().st_size
    regions = outside_root_ranges(root, size, scenario, build / f"uefi-4cpu-installer-{scenario}-write.log")
    disks = [(candidate, "/dev/sda", size, regions)]
    baseline = image_baseline(disks)

    def session(stage, phase):
        name = f"installer-{scenario}-{stage}"
        start_guest = partial(UefiGuest, build, candidate, variables, code, 4, name)
        return checked_image_session(start_guest, disks, baseline, f"{phase} reboot: {scenario}: {stage}",
                                     build / f"uefi-4cpu-{name}.log")

    def save_user_document(guest, action):
        output = guest.command(f"/usr/tbin/homecheck loss-{action}")
        require("HOMECHECK_PASS uid=1000 gid=1000" in output.splitlines(),
                f"{scenario}: homecheck loss-{action}: {output}")

    with session("write", "before") as guest:
        check_running_root(guest, guid, "/dev/sda2")
        save_user_document(guest, "draft")
        guest.command(f"echo {old} > {document}")
        if fsync:
            guest.command(f"echo {token} > {path}")
        guest.command("/bin/sync")
        require(old in guest.command(f"cat {document}").splitlines(),
                f"before rename: missing original contents in {document}")
        save_user_document(guest, "save")
        user_path = "/home/szpont/Documents/power-loss.txt"
        user_doc = DesktopFile(user_path, "Zażółć gęślą jaźń\nSzpontOS\n", DesktopMetadata(1000, 1000, 0o640),
                               document_identity(guest, user_path, 1))
        if not fsync:
            guest.command(f"echo {token} > {path}")
        guest.command(f"echo {new} > {temp}")
        if fsync:
            guest.interrupt_after_success(f"/usr/bin/rename --fsync {temp} {document}", "RENAME_FSYNC")
        else:
            guest.command(f"/usr/bin/rename {temp} {document}")
            guest.interrupt_after_sync()

    start = root["start"] * 512
    length = (root["end"] + 1) * 512 - start
    files = (DesktopFile(path, token + "\n"), DesktopFile(document, new + "\n"))
    snapshot = folder / f"{scenario}-root.img"

    def check_synced_files(phase):
        sparse_range(candidate, snapshot, start, 0, length)
        for entry in files:
            try:
                actual = offline_contents(snapshot, entry.path, entry.size)
            except (RuntimeError, OSError, subprocess.SubprocessError) as exc:
                raise RuntimeError(f"{phase} reboot: cannot read {entry.path}: {exc}") from exc
            if entry.path == document and actual == (old + "\n").encode():
                raise RuntimeError(f"{phase} reboot: old version retained in {document}")
            compare_bytes(f"{phase} reboot", entry.path, entry.text.encode(), actual)
        try:
            check_offline_directory(snapshot, Path(document).parent, (*files, AbsentEntry(temp)))
        except (RuntimeError, OSError, subprocess.SubprocessError) as exc:
            raise RuntimeError(f"{phase} reboot: directory check for {temp}: {exc}") from exc
        try:
            check_offline_file(snapshot, user_doc, f"{phase} reboot: {scenario}")
            check_offline_directory(snapshot, Path(user_path).parent, (user_doc, AbsentEntry(user_path + ".new")))
        except ByteDifference:
            raise
        except (RuntimeError, OSError, subprocess.SubprocessError) as exc:
            raise RuntimeError(f"{phase} reboot: {scenario}: {user_path}: {exc}") from exc

    # Verify the interrupted disk before a second boot can change it.
    check_synced_files("before")
    try:
        check_ext2_structure(snapshot)
    except (OSError, subprocess.SubprocessError) as exc:
        raise RuntimeError(f"before reboot: {scenario}: Ext2 structure check failed: {exc}") from exc
    with snapshot.open("rb") as disk:
        disk.seek(1024 + 56)
        header = disk.read(4)
    require(header in (b"\x53\xef\0\0", b"\x53\xef\1\0"), f"unexpected Ext2 header: {header!r}")
    dirty = header[2] == 0
    before = fingerprint(snapshot) if dirty else None
    snapshot.unlink()  # Keep the next copy sparse too.
    with session("reboot", "after") as guest:
        if dirty:
            check_rescue(guest, f"[BOOT] Cannot mount /dev/sda2 on /newroot for PARTUUID={guid} "
                                "(Read-only file system); using rescue")
            outcome = "dirty Ext2, controlled rescue"
        else:
            check_running_root(guest, guid, "/dev/sda2")
            require(token in guest.command(f"cat {path}").splitlines(), f"after reboot: missing synced file {path}")
            outcome = "clean Ext2, disk boot"
        guest.poweroff()

    # Only rescue leaves the entire partition unchanged.
    check_synced_files("after")
    if dirty:
        require(fingerprint(snapshot) == before, f"after reboot: {scenario}: rescue modified dirty Ext2 root")
    else:
        try:
            check_ext2(snapshot)
        except (RuntimeError, OSError, subprocess.SubprocessError) as exc:
            raise RuntimeError(f"after reboot: {scenario}: Ext2 check failed: {exc}") from exc
    print(f"PASS installer {scenario}: {outcome}, synced file and rename preserved", flush=True)


def checked_iso_command(guest, command, disks, **kwargs):
    output = guest.command(command, **kwargs)
    check_preflight_disks(command, disks)
    return output


def check_iso_cleanup(guest, command, *, occupied=False, expected_mount=None, disks=()):
    mounts = checked_iso_command(guest, "mount", disks)
    ext2 = [line for line in mounts.splitlines() if 'ext2' in line]
    if expected_mount:
        require(expected_mount in ext2, f'{command}: missing {expected_mount}\n{mounts}')
        ext2.remove(expected_mount)
    require(not ext2 and "/install" not in mounts, f"{command}: leftover mount\n{mounts}")
    if occupied:
        sizes = guest.command('wc -c /install').splitlines()
        require(any(line.split() == ['9', '/install'] for line in sizes) and
                'occupied' in guest.command('cat /install').splitlines(), f'{command}: /install obstacle changed')
    else:
        require("install" not in checked_iso_command(guest, "ls /", disks).split(), f"{command}: left /install behind")


def check_existing_nodes_hint(output, disk):
    hints = [line for line in output.splitlines() if '--inspect' in line or '--verify-all' in line]
    require(hints == [f'Next step: szpontinstall --inspect --disk {disk}',
                      'Only if inspection recommends it, run --verify-all from the original installation ISO.']
            and 'Back up your data first. Choose another empty disk for installation.' in output
            and 'Use the installed profile. Desktop requires the full ISO.' in output, output)


def check_reinstall_refusals(guest, disks, *, state):
    for command in (PREFLIGHT, INSTALL, DEPLOY):
        output = checked_iso_command(guest, command, disks, status=1, timeout=40)
        expected = ([f"szpontinstall: Preflight refused for /dev/sda: {EXISTING_NODES}; no disk changes made"]
                    if command == PREFLIGHT else
                    [f"szpontinstall: /dev/sda: {EXISTING_NODES}", f"szpontinstall: {ABORTED}"])
        diagnostics = [line for line in output.splitlines() if line.startswith("szpontinstall:")]
        require(diagnostics == expected, f"{command}: unexpected refusal\n{output}")
        require(not any(stage in output for stage in STAGES), f"{command}: started installation work\n{output}")
        check_existing_nodes_hint(output, '/dev/sda')
        check_iso_cleanup(guest, command, disks=disks if state == 'committed' else ())
        print(f"PASS {state} disk refusal: {command}", flush=True)


INSPECTION_MESSAGES = {
    "committed": "Root fstab and installation commit match PARTUUID. Bootability not verified.",
    "interrupted": "Root fstab matches; no commit marker. An interrupted installation is possible but not proven.",
    "invalid-commit": "Inconsistent metadata: invalid installation commit marker.",
    "invalid-fstab": "Inconsistent metadata: missing or invalid fstab root entry.",
    "invalid-etc": "Inconsistent metadata: /etc must be a real directory owned by root:root with no group or other write access.",
}

RESCUE_INSPECTIONS = {
    ("commit", "partuuid"): "invalid-commit",
    ("commit", "etc-symlink"): "invalid-etc",
    ("fstab", "partuuid"): "invalid-fstab",
}


UNCOMMITTED = "Root fstab matches; no commit marker. Installation is uncommitted."
FILE_RESULTS = {
    "match": "Required files match the current ISO manifest.",
    "failed": "File verification against the current ISO failed. This alone does not prove disk damage.",
    "unchecked": "Files not checked against the current ISO.",
}


def check_diagnosis(output, message, *, additional=None):
    expected = [f"/dev/sda: {message}"]
    if additional is not None:
        expected.append(additional)
    diagnoses = [line for line in output.splitlines()
                 if line.startswith("/dev/sda:") or "Inconsistent metadata:" in line]
    require(diagnoses == expected, f"expected {expected}\n{output}")


def verification_hints(disk):
    command = f"szpontinstall --verify-all --disk {disk}"
    return [f"Next step: For a CLI installation: {command}",
            f"For a desktop installation, use the full ISO: {command} --profile desktop"]


def check_verification_summary(output, *, success, include_esp, profile="cli", disk="/dev/sda"):
    scope = "ESP and Ext2 match" if include_esp else "Ext2 only"
    summary = f"Verification passed: {disk}, profile {profile}, {scope}."
    if profile == "cli":
        summary += " Desktop-only files were not checked."
    expected = [summary] if success else []
    require([line for line in output.splitlines() if "Verification passed:" in line] == expected,
            f"expected verification summaries: {expected}\n{output}")


def check_verification(guest, *, status, diagnosis, comparison, additional=None):
    output = guest.command(VERIFY, status=status, timeout=300)
    check_verification_summary(output, success=status == 0, include_esp=False)
    check_root_output(output, diagnosis, comparison, additional)
    check_iso_cleanup(guest, VERIFY)


def check_root_output(output, diagnosis, comparison, additional=None, *, profile="cli", expected_count=None, path=INIT):
    check_diagnosis(output, diagnosis, additional=additional)
    expected_errors = {
        "failed": [f"szpontinstall: /install{path}: content verification failed"],
        "etc-mode": ["szpontinstall: /install/etc: mode or owner verification failed"],
        "bin-mode": ["szpontinstall: /install/bin: mode or owner verification failed"],
        "init-mode": ["szpontinstall: /install/bin/init: mode or owner verification failed"],
    }
    lines = output.splitlines()
    require([line for line in lines if "File comparison profile:" in line] == [f"File comparison profile: {profile}"], output)
    bad_fstab = INSPECTION_MESSAGES["invalid-fstab"] in (diagnosis, additional)
    explanation = "File comparison requires a matching root entry in /etc/fstab."
    require(lines.count(explanation) == int(bad_fstab), output)
    errors = [line for line in lines if line.startswith("szpontinstall:")]
    results = [line for line in lines if line.startswith(("Required files", "File verification", "Files not checked"))]
    require(errors == expected_errors.get(comparison, []), output)
    require(results == [FILE_RESULTS["failed" if comparison in expected_errors else comparison]], output)
    require(lines.count("Checking the current ISO manifest and live files...") == 1, output)
    starts = [line for line in lines if re.match(r"Verifying \d+ bytes", line)]
    progress = [line for line in lines if line.startswith("Verified:")]
    if comparison == "unchecked":
        require(not starts and not progress, output)
    else:
        require(len(starts) == 1 and re.fullmatch(r"Verifying \d+ bytes on /dev/sda2\.\.\.", starts[0]), output)
        complete = r"Verified: ([1-9]\d*)/\1 entries"
        if comparison == "match":
            require(progress and re.fullmatch(complete, progress[-1]), output)
            if expected_count is not None:
                expected = f"Verified: {expected_count}/{expected_count} entries"
                require(progress[-1] == expected, f"expected {expected}\n{output}")
        else:
            require(not any(re.fullmatch(complete, line) for line in progress), output)
    require(not any(stage in output for stage in COMMIT_STAGES), output)


def inspect_from_iso(iso, image, *, state, variant=None, comparison=None, additional=None, neighbor=None):
    before = fingerprint(image)
    images = [image]
    disks = [("/dev/sda", image, image.stat().st_size, before)]
    if neighbor is not None:
        images.append(neighbor)
        disks.append(("/dev/sdb", neighbor, neighbor.stat().st_size, fingerprint(neighbor)))
    if comparison is None and state in RESCUE_INSPECTIONS.values():
        comparison = "match" if state == "invalid-commit" else "unchecked"
    with Guest(iso, f"installer-inspect-{variant or state}", images, 512) as guest:
        for attempt in range(2):
            check_diagnosis(guest.command(INSPECT), INSPECTION_MESSAGES[state], additional=additional)
            check_iso_cleanup(guest, INSPECT)
            if state == "interrupted":
                check_verification(guest, status=1, diagnosis=UNCOMMITTED, comparison="match")
                if attempt == 0:
                    check_preflight_disks("initial ISO diagnostics (--inspect, --verify)", disks)
                    check_reinstall_refusals(guest, disks, state=state)
            elif comparison is not None:
                status = 0 if state == "committed" and comparison == "match" else 1
                check_verification(guest, status=status, diagnosis=INSPECTION_MESSAGES[state],
                                   comparison=comparison, additional=additional)
                if attempt == 0:
                    require(fingerprint(image) == before, f"first ISO attempt changed the {state} disk: {guest.log}")
        guest.poweroff()
    require(fingerprint(image) == before, f"ISO session changed the {state} disk: {guest.log}")
    if neighbor is not None:
        check_preflight_disks('ISO after shutdown', disks[1:])
    print(f"PASS repeated read-only ISO inspection of {state} installation", flush=True)


def verify_from_iso(iso, image, *, changed):
    variant = "changed" if changed else "valid"
    before = fingerprint(image)
    with Guest(iso, f"installer-verify-content-{variant}", [image], 512) as guest:
        check_diagnosis(guest.command(INSPECT), INSPECTION_MESSAGES["committed"])
        check_iso_cleanup(guest, INSPECT)
        for _ in range(2):
            check_verification(guest, status=1 if changed else 0,
                               diagnosis=INSPECTION_MESSAGES["committed"],
                               comparison="failed" if changed else "match")
        guest.poweroff()
    require(fingerprint(image) == before, f"ISO verification changed the {variant} disk: {guest.log}")
    print(f"PASS repeated read-only ISO content verification: {variant}", flush=True)


def verify_content(iso, image, parts):
    verify_from_iso(iso, image, changed=False)
    with m3_workspace(image.parent, "verify-content-") as tmp:
        candidate = tmp / "changed.img"
        boot_variant(image, candidate, parts, "verify-content", mutate_content)
        verify_from_iso(iso, candidate, changed=True)


def esp_fault_offsets(image, esp, config):
    start, stop = esp["start"] * 512, (esp["end"] + 1) * 512
    require(0 <= start < stop <= image.stat().st_size and config, "invalid ESP bounds or empty Limine config")
    with image.open("rb") as disk, mmap.mmap(disk.fileno(), 0, access=mmap.ACCESS_READ) as data:
        offset = data.find(config, start, stop)
        require(offset >= 0 and data.find(config, offset + 1, stop) == -1,
                f"expected exactly one copy of {LIMINE_CONFIG} inside ESP")
    return {"metadata": start + 36, "config": offset}  # FAT32 BPB_FATSz32 and first file byte


def check_esp_verification(guest, variant, guid):
    expected = {
        "valid": f"/dev/sda: ESP: all four boot files match the current ISO and root PARTUUID={guid}. "
                 "Bootability not verified.",
        "metadata": "szpontinstall: /dev/sda: ESP: FAT32 metadata mismatch",
        "config": f"szpontinstall: /dev/sda: ESP: file content mismatch: {LIMINE_CONFIG}",
    }[variant]
    output = guest.command(VERIFY_ESP, status=0 if variant == "valid" else 1, timeout=300)
    diagnoses = [line for line in output.splitlines()
                 if line.startswith(("szpontinstall:", "/dev/sda:")) or "ESP:" in line]
    require(diagnoses == [expected] and not any(stage in output for stage in COMMIT_STAGES),
            f"expected {expected}\n{output}")
    check_iso_cleanup(guest, VERIFY_ESP)


def verify_esp_from_iso(iso, image, variant, guid):
    before = fingerprint(image)
    with Guest(iso, f"installer-verify-esp-{variant}", [image], 512) as guest:
        for _ in range(2):
            check_esp_verification(guest, variant, guid)
        guest.poweroff()
    require(fingerprint(image) == before, f"ISO ESP verification changed the {variant} disk: {guest.log}")
    print(f"PASS repeated read-only ISO ESP verification: {variant}", flush=True)


def installed_esp_offsets(image, parts):
    config = run("mtype", "-i", image.parent / "esp.img", f"::/{LIMINE_CONFIG}", stdout=subprocess.PIPE).stdout
    return esp_fault_offsets(image, parts[0], config)


def flip_byte(candidate, offset):
    with candidate.open("r+b") as disk:
        disk.seek(offset)
        original = disk.read(1)
        disk.seek(offset)
        disk.write(bytes([original[0] ^ 1]))


def verify_esp(iso, image, parts):
    guid = parts[1]["partuuid"]
    offsets = installed_esp_offsets(image, parts)
    verify_esp_from_iso(iso, image, "valid", guid)
    for variant, offset in offsets.items():
        with m3_workspace(image.parent, "verify-esp-") as tmp:
            candidate = tmp / f"{variant}.img"
            sparse_copy(image, candidate)
            flip_byte(candidate, offset)
            verify_esp_from_iso(iso, candidate, variant, guid)


def check_all_output(output, esp_changed, root_changed, *, uncommitted=False, profile="cli", expected_count=None,
                     path=INIT):
    root_mismatch = root_changed or uncommitted
    check_verification_summary(output, success=not (esp_changed or root_mismatch), include_esp=True, profile=profile)
    expected = [f"/dev/sda: ESP: {'mismatch' if esp_changed else 'match'}",
                f"/dev/sda: Ext2: {'mismatch' if root_mismatch else 'match'}"]
    if esp_changed:
        expected.append(f"szpontinstall: ESP: file content mismatch: {LIMINE_CONFIG}")
    lines = output.splitlines()
    checks = [line for line in lines if "ESP:" in line or "Ext2:" in line]
    require(sorted(checks) == sorted(expected), f"expected {expected}\n{output}")
    recovery = "Recovery: Try a UEFI boot without the ISO. Bootability is not guaranteed."
    if esp_changed or root_mismatch:
        area = "ESP metadata and boot files" if esp_changed else "Ext2 metadata and files"
        if uncommitted:
            area = ("ESP and " if esp_changed else "") + "uncommitted Ext2 installation"
        elif esp_changed and root_changed:
            area = "metadata and files on both ESP and Ext2"
        recovery = f"Recovery: Back up your data. Use the original installation ISO to check the {area}."
    require([line for line in lines if "Recovery:" in line] == [recovery],
            f"expected exactly one {recovery}\n{output}")
    root = "\n".join(line for line in lines if line not in checks)
    diagnosis = UNCOMMITTED if uncommitted else INSPECTION_MESSAGES["committed"]
    check_root_output(root, diagnosis, "failed" if root_changed else "match",
                      profile=profile, expected_count=expected_count, path=path)


def verify_all_from_iso(iso, image, variant, *, esp_changed=False, root_changed=False, full_iso=False,
                        profile="cli", path=INIT):
    require(profile in ("cli", "desktop"), f"unknown verification profile: {profile}")
    require(full_iso or profile == "cli", "desktop verification requires the full ISO")
    command = installer_command("--verify-all", "/dev/sda", profile=profile if full_iso else None)
    with tarfile.open(iso.parent / "initramfs.tar") as live:
        count = manifest_count(live, profile, full_iso=full_iso)
    before = fingerprint(image)
    with Guest(iso, f"installer-verify-all-{variant}", [image], 512, desktop=full_iso) as guest:
        def check_read_only(command):
            check_iso_cleanup(guest, command)
            require(fingerprint(image) == before, f"{command} changed the {variant} disk: {guest.log}")

        def inspect_committed():
            output = guest.command(INSPECT)
            check_diagnosis(output, INSPECTION_MESSAGES["committed"])
            if not root_changed:
                hints = [line for line in output.splitlines() if "Next step:" in line or "--verify-all" in line]
                require(hints == verification_hints("/dev/sda"), f"expected exactly one Next step: and desktop command\n{output}")
            check_read_only(INSPECT)

        if not root_changed:
            inspect_committed()
        # Use only the host-selected command, never the guest's hints.
        for _ in range(2):
            output = guest.command(command, status=int(esp_changed or root_changed), timeout=900 if full_iso else 300)
            check_all_output(output, esp_changed, root_changed, profile=profile, expected_count=count, path=path)
            check_read_only(command)
        # A fresh read-only mount must still be possible after the second check.
        inspect_committed()
        guest.poweroff()
    require(fingerprint(image) == before, f"ISO verification changed the {variant} disk: {guest.log}")
    print(f"PASS repeated read-only ISO ESP and Ext2 verification: {variant}", flush=True)


def verify_all(iso, image, parts):
    offset = installed_esp_offsets(image, parts)["config"]
    verify_all_from_iso(iso, image, "valid")
    for variant, esp, root in (("esp", True, False), ("root", False, True), ("both", True, True)):
        with m3_workspace(image.parent, "verify-all-") as tmp:
            candidate = tmp / f"{variant}.img"
            if root:
                boot_variant(image, candidate, parts, f"verify-all-{variant}", mutate_content)
            else:
                sparse_copy(image, candidate)
            if esp:
                flip_byte(candidate, offset)
            verify_all_from_iso(iso, candidate, variant, esp_changed=esp, root_changed=root)


def root_fingerprint(image, root):
    return range_fingerprint(image, root["start"] * 512, (root["end"] + 1) * 512, "root partition")


@contextmanager
def rejected_root(image, part, variant, *, case=None, metadata_snapshot=None):
    """Read the booted disk after guest shutdown, never the pre-boot fixture."""
    snapshot = image.parent / "root-after-rescue.img"
    try:
        extract(image, part, snapshot)
        check_ext2(snapshot)
        if metadata_snapshot is not None:
            check_metadata_snapshot(snapshot, case, metadata_snapshot)
        yield snapshot
    except (RuntimeError, OSError, subprocess.SubprocessError) as exc:
        raise RuntimeError(f"{variant}: root check after rescue failed: {exc}") from exc


def interruption_case(iso, folder, code, template, name, stop):
    phase = f"installer-interruption-{name}"
    print(f"RUN {phase}", flush=True)
    image = folder / "target.img"
    blank(image)
    neighbor = adjacent_disk(folder)
    with installer_session(iso, phase, [image, neighbor], phase) as guest:
        if stop:
            guest.command(f"export SZPONTINSTALL_STOP={stop}")
            checkpoint = f"SZPONTINSTALL_TEST: {stop}"
            output = guest.interrupt_at(INSTALL, checkpoint, timeout=300)
            stages = SYSTEM_STAGES[:-1] if stop == COPY_STOP else SYSTEM_STAGES
            check_stages(output, (*stages, checkpoint))
            require(not any(stage in output for stage in COMMIT_STAGES), output)
            if stop == COPY_STOP:
                copied = re.findall(r"Copied: (\d+)/(\d+) entries", output)
                require(copied and 0 < int(copied[-1][0]) < int(copied[-1][1]), output)
                require(not re.search(r"Verifying \d+ bytes|Verified:", output), output)
        else:
            check_stages(guest.command(INSTALL, timeout=300), STAGES)
            guest.poweroff()

    if stop == COPY_STOP:
        # A writable mount persists the dirty flag. Never repair this image before boot.
        root = partitions(image)[1]
        guid = root["partuuid"]
        with image.open("rb") as disk:
            disk.seek(root["start"] * 512 + 1024 + 56)
            require(disk.read(4) == b"\x53\xef\0\0", "expected dirty Ext2 during copy")
        root_before = root_fingerprint(image, root)
    else:
        root = inspect(iso.parent, image, folder, committed=stop is None)[1]
        guid = root["partuuid"]
        if stop == COMMIT_STOP:
            inspect_from_iso(iso, image, state="interrupted", neighbor=neighbor)
            with installer_session(iso, "installer-verify-all-interrupted", [image, neighbor],
                                   f"{phase}: ISO verification", readonly=True) as guest:
                output = guest.command(VERIFY_ALL, status=1, timeout=300)
                check_all_output(output, esp_changed=False, root_changed=False, uncommitted=True)
                check_iso_cleanup(guest, VERIFY_ALL)
                check_diagnosis(guest.command(INSPECT), INSPECTION_MESSAGES["interrupted"])
                check_iso_cleanup(guest, INSPECT)
                guest.poweroff()

    variables = folder / "vars.fd"
    shutil.copyfile(template, variables)
    with checked_rescue_guest(iso.parent, image, variables, code, phase, neighbor, phase, root) as guest:
        if stop == COPY_STOP:
            check_rescue(guest, f"[BOOT] Cannot mount /dev/sdb2 on /newroot for PARTUUID={guid} "
                                "(Read-only file system); using rescue")
        elif stop == COMMIT_STOP:
            check_rescue(guest, f"[BOOT] missing {MARKER} for PARTUUID={guid}; using rescue")
        else:
            check_disk_boot(guest, guid, "/dev/sdb2")
    if stop == COPY_STOP:
        require(root_fingerprint(image, root) == root_before, f"{phase}: rescue modified incomplete Ext2 root")
    elif stop == COMMIT_STOP:
        # PID 1 mounts root writable before rejecting the missing commit.
        with rejected_root(image, root, phase) as snapshot:
            check_fstab(snapshot, guid)
            check_missing(snapshot, MARKER, FSTAB)
    print(f"PASS {phase} without ISO", flush=True)


def interruption(iso, folder, code, template):
    print("QEMU SIGKILL models abrupt VM termination, not controller write-cache loss", flush=True)
    for name, stop in (("copy", COPY_STOP), ("before-commit", COMMIT_STOP), ("control", None)):
        with m3_workspace(folder, f"{name}-") as tmp:
            interruption_case(iso, tmp, code, template, name, stop)


def rescue_variants(iso, image, folder, parts, code, template, *, name):
    guid = parts[1]["partuuid"]
    if name == "metadata":
        mutate, cases = mutate_metadata, METADATA_CASES
    elif name == "library":
        mutate = mutate_installed_library
        cases = ("library-16-links", "missing-library", "library-cycle", "library-escape",
                 "empty-library", "library-directory", "library-17-links",
                 *LIBRARY_METADATA_CASES)
    elif name == "fstab":
        path, mutate = FSTAB, mutate_fstab
        cases = ("valid", "missing", "partuuid", "ext4", "duplicate", "symlink")
    else:
        path, mutate = MARKER, mutate_commit
        cases = ("valid", "missing", "uid", "gid", "mode", "partuuid", "etc-symlink", *DUAL_CASES, "partuuid-init")
    for case in cases:
        print(f"RUN UEFI installation {name}: {case}", flush=True)
        with m3_workspace(folder, f"{case}-") as tmp:
            candidate = tmp / "disk.img"
            variables = tmp / "vars.fd"
            shutil.copyfile(template, variables)
            metadata_snapshot = None
            if name == "metadata":
                part = parts[1]
                sparse_copy(image.parent / "root.img", tmp / "root.img")
                metadata_snapshot = mutate_metadata(tmp / "root.img", case, part["partuuid"])
                check_ext2(tmp / "root.img")
                check_metadata_snapshot(tmp / "root.img", case, metadata_snapshot)
                assemble_image(image, candidate, part, tmp / "root.img")
                require(partitions(candidate) == parts, f"{case}: changed GPT")
            else:
                boot_variant(image, candidate, parts, case, mutate)
                if name == "commit" and case != "valid":
                    marker = commit_snapshot(tmp / "root.img", case)
            state = RESCUE_INSPECTIONS.get((name, case))
            metadata = METADATA_CASES[case] if name == "metadata" else None
            if metadata:
                inspect_from_iso(iso, candidate, state=metadata.state, variant=f"metadata-{case}",
                                 comparison=metadata.comparison)
            elif case == "partuuid-init":
                inspect_from_iso(iso, candidate, state="invalid-commit", variant=case, comparison="failed")
            elif case in DUAL_CASES:
                inspect_from_iso(iso, candidate, state="invalid-commit", variant=case,
                                 additional=INSPECTION_MESSAGES["invalid-fstab"], comparison="unchecked")
            elif state:
                inspect_from_iso(iso, candidate, state=state)
            disk_boot = (metadata and metadata.boot == "disk") or case in ("valid", "library-16-links")
            with checked_rescue_guest(iso.parent, candidate, variables, code,
                                      f"installer-{name}-{case}", None,
                                      f"UEFI installation {name}: {case}", parts[1]) as guest:
                if disk_boot:
                    check_disk_boot(guest, guid, "/dev/sda2")
                elif metadata and metadata.path in ("/bin", INIT):
                    category = "invalid metadata" if metadata.path == "/bin" else "invalid metadata or content"
                    check_rescue(guest, f"[BOOT] {category} {metadata.path}; using rescue")
                elif name == "library":
                    library = library_entry(case)[0]
                    category = "missing" if case == "missing-library" else "invalid"
                    check_rescue(guest, f"[BOOT] {category} library {library}; using rescue")
                else:
                    rejected = metadata.path if metadata else ("/etc" if case == "etc-symlink" else path)
                    category = "missing" if case == "missing" else "invalid"
                    check_rescue(guest, f"[BOOT] {category} {rejected} for PARTUUID={guid}; using rescue")
            if name == "metadata" and not disk_boot:
                with rejected_root(candidate, parts[1], f"metadata-{case}", case=case,
                                   metadata_snapshot=metadata_snapshot):
                    pass
            elif not disk_boot:
                with rejected_root(candidate, parts[1], f"{name}-{case}") as snapshot:
                    if name == "commit":
                        check_commit_snapshot(snapshot, marker)
                    elif name == "fstab":
                        check_fstab_variant(snapshot, case, guid)
                    else:
                        check_fstab(snapshot, guid)
                        check_commit(snapshot, guid)
                        check_library_variant(snapshot, case)
            print(f"PASS UEFI installation {name}: {case}", flush=True)


def disk_guid(image):
    with image.open("rb") as disk:
        disk.seek(512 + 56)
        return uuid.UUID(bytes_le=disk.read(16))


def spare_gpt(image, spare, disk_id, esp_id, root_id):
    # Copy only the validated GPT geometry. Both partitions, including the ESP, stay blank.
    blank(spare)
    with image.open("rb") as source, spare.open("r+b") as disk:
        disk.write(source.read(512))
        source.seek(2 * 512)
        table = bytearray(source.read(128 * 128))
        for offset, guid in ((16, esp_id), (128 + 16, root_id)):
            table[offset:offset + 16] = guid.bytes_le
        for offset in (512, SIZE - 512):
            source.seek(offset)
            header = bytearray(source.read(512))
            header[56:72] = disk_id.bytes_le
            struct.pack_into("<I", header, 88, zlib.crc32(table))
            struct.pack_into("<I", header, 16, 0)
            struct.pack_into("<I", header, 16, zlib.crc32(header[:92]))
            disk.seek(offset)
            disk.write(header)
            entries_lba, = struct.unpack_from("<Q", header, 72)
            disk.seek(entries_lba * 512)
            disk.write(table)
    parts = partitions(spare)
    require(disk_guid(spare) == disk_id and [p['partuuid'] for p in parts] == [str(esp_id), str(root_id)],
            "unexpected spare GPT identifiers")


def root_guid_cases(image, parts):
    original = {disk_guid(image), *(uuid.UUID(p["partuuid"]) for p in parts)}
    disk_id, esp_id, control_id = uuid.uuid4(), uuid.uuid4(), uuid.uuid4()
    require(original.isdisjoint((disk_id, esp_id, control_id)), "unintended spare GUID collision")
    yield "unique", disk_id, esp_id, control_id
    yield "duplicate", disk_id, esp_id, uuid.UUID(parts[1]["partuuid"])


def check_root_conflict(guest, guid):
    expected = ("ambiguous root PARTUUID",
                f"PARTUUID={guid}: expected /dev/sda2, also found on /dev/sdb2. Cannot uniquely select root.",
                "Check devices with szpontinstall --list. With the system powered off, disconnect the "
                "unneeded copy, then boot and retry.")
    for command in (INSPECT, VERIFY, VERIFY_ESP):
        output = guest.command(command, status=1)
        check_stages(output, expected)
        require(not any(text in output for text in ("Checking the current ISO manifest", "Verifying ",
                                                    "Verified:", "ESP:", "Root:", *FILE_RESULTS.values())), output)
        check_iso_cleanup(guest, command)


def duplicate_root_inspection(iso, image, parts):
    guid = parts[1]["partuuid"]
    for case, disk_id, esp_id, root_id in root_guid_cases(image, parts):
        print(f"RUN CLI ISO root PARTUUID: {case}", flush=True)
        spare = image.parent / f"spare-{case}.img"
        spare_gpt(image, spare, disk_id, esp_id, root_id)
        disks = [image, spare]
        before = {disk: fingerprint(disk) for disk in disks}
        with Guest(iso, f"installer-duplicate-root-inspection-{case}", disks, 512) as guest:
            require(str(root_id) in guest.command("cat /sys/class/block/sdb2/partuuid").lower().splitlines(),
                    f"unexpected PARTUUID on /dev/sdb2: {guest.log}")
            if case == "unique":
                output = guest.command(INSPECT)
                check_diagnosis(output, INSPECTION_MESSAGES["committed"])
                require(f"Root: /dev/sda2 PARTUUID={guid}" in output.splitlines(), output)
                check_iso_cleanup(guest, INSPECT)
                check_verification(guest, status=0, diagnosis=INSPECTION_MESSAGES["committed"], comparison="match")
                check_esp_verification(guest, "valid", guid)
            else:
                check_root_conflict(guest, guid)
            guest.poweroff()
        for disk, digest in before.items():
            require(fingerprint(disk) == digest, f"CLI ISO modified {disk.name}: {guest.log}")
        print(f"PASS CLI ISO root PARTUUID: {case}", flush=True)


def image_baseline(disks):
    return image_integrity.image_baseline(disks, range_fingerprint)


def whole_disk(image, device):
    size = image.stat().st_size
    return image, device, size, [("whole disk", 0, size)]


def installer_session(iso, name, disks, label, *, readonly=False, **options):
    target, neighbor = disks
    protected = [whole_disk(neighbor, "/dev/sdb")]
    if readonly:
        protected.append(whole_disk(target, "/dev/sda"))
    session = partial(Guest, iso, name, disks, 512, **options)
    log = iso.parent / f"partitions-{name}.log"
    return checked_image_session(session, protected, image_baseline(protected), label, log)


def image_diagnostics(disks, before, label, log):
    return image_integrity.image_diagnostics(disks, before, label, log, range_fingerprint)


@contextmanager
def checked_rescue_guest(build, candidate, variables, code, name, spare, label, writable_root=None):
    size = candidate.stat().st_size
    regions = [("whole disk", 0, size)]
    device = "/dev/sda" if spare is None else "/dev/sdb"
    log = build / f"uefi-4cpu-{name}.log"
    if writable_root is not None:
        regions = outside_root_ranges(writable_root, size, f"{label}: {candidate.name} ({device})", log)
    disks = []
    if spare is not None:
        spare_size = spare.stat().st_size
        disks.append((spare, "/dev/sda", spare_size, [("whole disk", 0, spare_size)]))
    disks.append((candidate, device, size, regions))
    before = image_baseline(disks)
    session = partial(UefiGuest, build, candidate, variables, code, 4, name, spare=spare)
    with checked_image_session(session, disks, before, label, log) as guest:
        yield guest


def checked_image_session(start_session, disks, before, label, log):
    return image_integrity.checked_image_session(start_session, disks, before, label, log, image_diagnostics)


def duplicate_root_rescue(build, image, folder, parts, code, template):
    guid = parts[1]["partuuid"]
    for case, disk_id, esp_id, root_id in root_guid_cases(image, parts):
        print(f"RUN UEFI root PARTUUID: {case}", flush=True)
        with m3_workspace(folder, f"{case}-") as tmp:
            candidate, spare, variables = (tmp / name for name in ("disk.img", "spare.img", "vars.fd"))
            sparse_copy(image, candidate)
            shutil.copyfile(template, variables)
            spare_gpt(image, spare, disk_id, esp_id, root_id)
            with checked_rescue_guest(build, candidate, variables, code, f"installer-root-{case}", spare,
                                      f"UEFI root PARTUUID: {case}", parts[1] if case == "unique" else None) as guest:
                if case == "unique":
                    check_disk_boot(guest, guid, "/dev/sdb2")
                else:
                    check_rescue(guest, "[BOOT] Ambiguous root PARTUUID; using rescue")
        print(f"PASS UEFI root PARTUUID: {case}", flush=True)


def spare_mbr(spare, second_type):
    # Two adjacent 1 MiB extents; only the type of the second entry varies.
    sector = bytearray(512)
    for index, kind in enumerate((0x83, second_type)):
        struct.pack_into("<4xB3xII", sector, 446 + 16 * index, kind, 2048 * (index + 1), 2048)
    sector[510:] = b"\x55\xaa"
    with spare.open("xb") as disk:
        disk.write(sector)
        disk.truncate(4 * MIB)


def incomplete_inventory_install(iso, folder):
    for case, kind, expected in MBR_CASES:
        print(f"RUN CLI ISO block inventory: {case}", flush=True)
        target, spare = folder / f"target-{case}.img", folder / f"spare-{case}.img"
        blank(target)
        spare_mbr(spare, kind)
        disks = [target, spare]
        before = (("/dev/sda", target, target.stat().st_size, fingerprint(target)),
                  ("/dev/sdb", spare, spare.stat().st_size, fingerprint(spare)))
        with Guest(iso, f"installer-inventory-install-{case}", disks, 512) as guest:
            table = guest.command("cat /sys/class/block/sdb/partition_table")
            require(expected in table.splitlines(), f"expected {expected} on sdb: {table}")
            refused = expected == "incomplete"
            commands = (PREFLIGHT, DEPLOY, INSTALL) if refused else (PREFLIGHT,)
            for command in commands:
                output = guest.command(command, status=1 if refused else 0, timeout=300)
                if refused:
                    reason = "cannot establish partition identity: incomplete partition scan"
                    require(output.count(reason) == 1 and f"{reason}: /dev/sdb" in output, output)
                    require(("no disk changes made" if command == PREFLIGHT else ABORTED) in output, output)
                else:
                    check_stages(output, ("Preflight: /dev/sda", "Installation ready. No disk changes made."))
                require(not any(stage in output for stage in STAGES[1:]), output)
                check_iso_cleanup(guest, command)
                check_preflight_disks(command, before)
            guest.poweroff()
        check_preflight_disks(f"CLI ISO {case} after shutdown", before)
        print(f"PASS CLI ISO block inventory: {case}", flush=True)


def incomplete_inventory_rescue(build, image, folder, parts, code, template):
    for case, kind, expected in MBR_CASES:
        print(f"RUN UEFI block inventory: {case}", flush=True)
        with m3_workspace(folder, f"{case}-") as tmp:
            candidate, spare, variables = (tmp / name for name in ("disk.img", "spare.img", "vars.fd"))
            sparse_copy(image, candidate)
            shutil.copyfile(template, variables)
            spare_mbr(spare, kind)
            with checked_rescue_guest(build, candidate, variables, code, f"installer-inventory-{case}", spare,
                                      f"UEFI block inventory: {case}", parts[1] if case == "primary" else None) as guest:
                table = guest.command("cat /sys/class/block/sda/partition_table")
                require(expected in table.splitlines(), f"expected {expected} on sda: {table}")
                if case == "primary":
                    check_disk_boot(guest, parts[1]["partuuid"], "/dev/sdb2")
                else:
                    check_rescue(guest, "[BOOT] Incomplete block inventory at /dev/sda: cannot establish "
                                 "partition identity: incomplete partition scan; using rescue")
        print(f"PASS UEFI block inventory: {case}", flush=True)


ESP_RESERVED = 96  # Includes Limine BIOS stage 2 on 512-byte disks.


def esp_fault_lba():
    # install_fat32_geometry: two FATs, 4-byte entries.
    start, end = INSTALL_RANGES[0]
    spc = CLUSTER // 512
    divisor = spc * (512 // 4) + 2
    fat = (end - start - ESP_RESERVED + 2 * spc + divisor - 1) // divisor
    # Format ends after cluster 2. Directories occupy 2..6; fail the second
    # cluster of BOOTX64.EFI so the first proves streaming actually started.
    return start + ESP_RESERVED + 2 * fat + (8 - 2) * spc


def check_blank_ranges(image, ranges, stage):
    zero = bytes(MIB)
    with image.open("rb") as disk:
        for start, end in ranges:
            disk.seek(start * 512)
            for offset in range(start * 512, end * 512, MIB):
                require(disk.read(MIB) == zero, f"{stage} failure modified byte range at {offset}")


def check_fat32_failure(image):
    prepared_gpt(image)
    # write_prepared persists the backup BPB before publishing the primary.
    start = INSTALL_RANGES[0][0]
    with image.open("rb") as disk:
        disk.seek(start * 512)
        require(disk.read(512) == bytes(512), "FAT32 primary boot sector modified")
        disk.seek((start + 6) * 512)
        backup = disk.read(512)
        require(backup[82:90] == b"FAT32   " and backup[510:] == b"\x55\xaa",
                "missing FAT32 backup boot sector")
    check_blank_ranges(image, INSTALL_RANGES[1:], "FAT32")


def check_esp_failure(image, folder):
    parts = partitions(image)
    esp, root = folder / "esp.img", folder / "root.img"
    extract(image, parts[0], esp)
    run("fsck.fat", "-n", esp, timeout=30)
    with esp.open("rb") as disk, tarfile.open(folder.parent / "initramfs.tar") as live:
        bpb = disk.read(512)
        sector, spc, reserved, copies = struct.unpack_from("<HBHB", bpb, 11)
        fat, = struct.unpack_from("<I", bpb, 36)
        require((sector, spc, reserved, copies, bpb[82:90]) == (512, 8, ESP_RESERVED, 2, b"FAT32   "), "ESP BPB")
        data = reserved + copies * fat
        require(parts[0]["start"] + data + 6 * spc == esp_fault_lba(), "ESP fault outside cluster 8")
        disk.seek(data * sector)
        require(disk.read(5 * CLUSTER) == bytes(5 * CLUSTER), "ESP directories published")
        loader = live.extractfile("szpontinstall/BOOTX64.EFI")
        require(disk.read(CLUSTER) == loader.read(CLUSTER), "missing first EFI cluster")
        require(any(loader.read(CLUSTER)) and disk.read(CLUSTER) == bytes(CLUSTER), "EFI fault cluster")
    extract(image, parts[1], root)
    check_ext2(root)
    listing = run("debugfs", "-R", "ls -p /", root, text=True, stdout=subprocess.PIPE, timeout=30).stdout
    require(re.findall(r"^/\d+/\d+/\d+/\d+/([^/]+)/", listing, re.M) == [".", ".."], listing)


def check_preflight_disks(command, disks):
    for device, path, size, digest in disks:
        require(path.stat().st_size == size, f'{command}: {device} size changed')
        require(fingerprint(path) == digest, f'{command}: {device} SHA-256 changed')


def check_refusal_effects(guest, command, output, disks, *, occupied=False, expected_mount=None,
                          wizard_target=None):
    if wizard_target:
        # The wizard announces the selection before checking target availability.
        prefix, failure, rest = output.partition('failed at Checking target availability:')
        prefix = re.sub(rf'^Installing on {re.escape(wizard_target)}$', '', prefix, count=1, flags=re.M)
        output = prefix + failure + rest
    forbidden = STAGES[1:] + ('Installing on', 'Reserving target disk', 'ESP: writing',
                              'Ext2: copying system', 'Installation ready')
    require(not any(stage in output for stage in forbidden), f'{command}: started installation work\n{output}')
    check_preflight_disks(command, disks)
    check_iso_cleanup(guest, command, occupied=occupied, expected_mount=expected_mount)


def check_source_refusals(guest, target, disks):
    with saved_live_file(guest, '/etc/hostname', '/tmp/hostname.saved'):
        original = guest.command('cat /tmp/hostname.saved')
        require('szpontos-box' in original.splitlines(), original)
        # Preserve the 12 ASCII bytes plus newline so only the content check fails.
        guest.command('echo szpontos-alt > /etc/hostname')
        for command in (VERIFY_SOURCE, installer_command("--preflight", target),
                        installer_command("--install", target, confirm_erase=target)):
            output = guest.command(command, status=1, timeout=300)
            require('szpontinstall: /etc/hostname: content verification failed' in output.splitlines(), output)
            if command != VERIFY_SOURCE:
                require(f'szpontinstall: source verification failed; target {target} was not modified'
                        in output.splitlines(), output)
            check_refusal_effects(guest, command, output, disks)
    output = guest.command(VERIFY_SOURCE, timeout=300)
    require('Live system files and UEFI boot assets verified.' in output.splitlines(), output)


def check_confirmation_refusals(guest, target, disks):
    missing = installer_command("--install", target)
    mismatch = installer_command("--install", target, confirm_erase="/dev/sda")
    wizard = wizard_input(1, number=2, disk='/dev/sda')
    for command, status in ((missing, 2), (mismatch, 2), (wizard, 1)):
        output = guest.command(command, status=status, timeout=300)
        if command != wizard:
            diagnostics = [line for line in output.splitlines() if line.startswith('szpontinstall:')]
            require(diagnostics == ['szpontinstall: --install requires matching --disk and --confirm-erase paths'], output)
        else:
            prompt = f'Type the full path {target} to confirm, or q to cancel:'
            refusal = 'Confirmation did not match; installation cancelled.'
            require(re.findall(r'(?:Preflight for|Type the full path) (\S+)', output) == [target, target], output)
            check_stages(output, ('1) /dev/sda', f'2) {target}', 'Available profiles:', '1) CLI',
                                  'Profile number', 'Profile: cli', f'Preflight for {target}',
                                  'Plan: GPT, 512 MiB FAT32 ESP, 8192 MiB Ext2 root (/).', prompt, refusal))
            require(output.split(prompt, 1)[1].lstrip().splitlines()[0] == refusal, output)
        require(STAGES[0] not in output, f'{command}: started installation work\n{output}')
        check_refusal_effects(guest, command, output, disks)


def preflight(iso, image):
    target = "/dev/sdb"
    probe = installer_command("--preflight", target)
    install = installer_command("--install", target, confirm_erase=target)
    deploy = installer_command("--deploy", target, confirm_erase=target)
    wizard = wizard_input(1, number=2, disk=target)
    small = adjacent_disk(image.parent)
    size = small.stat().st_size
    untouched = fingerprint(small)
    blank(image)
    target_size = image.stat().st_size
    before = fingerprint(image)
    disks = (('/dev/sda', small, size, untouched), (target, image, target_size, before))
    with Guest(iso, "installer-preflight", [small, image], 512) as guest:
        for command in (installer_command("--verify-source", profile="desktop"),
                        installer_command("--preflight", target, profile="desktop"),
                        installer_command("--install", target, confirm_erase=target, profile="desktop")):
            output = guest.command(command, status=1)
            require('desktop profile unavailable; use the full ISO' in output and
                    'usr/bin/startx: missing or invalid desktop executable' in output, output)
            check_refusal_effects(guest, command, output, disks)
        output = guest.command(PREFLIGHT, status=1)
        require('Preflight refused for /dev/sda: insufficient capacity' in output, output)
        check_refusal_effects(guest, PREFLIGHT, output, disks)
        check_source_refusals(guest, target, disks)
        output = guest.command(probe, timeout=300)
        check_stages(output, ("Verifying live system files", f"Preflight: {target}", "Disk geometry:",
                              "GPT plan:", "Ext2 geometry:", "Ext2 blocks:", "Ext2 inodes:",
                              "UEFI resources: valid; ESP capacity sufficient.",
                              "Installation ready. No disk changes made."))
        require(f"logical_sector=512 B capacity={SIZE} bytes" in output, output)
        for unit in ('blocks', 'inodes'):
            match = re.search(rf"Ext2 {unit}: required=(\d+) available=(\d+)", output)
            require(match and 0 < int(match[1]) <= int(match[2]), output)
        require(not any(stage in output for stage in STAGES[1:]), output)
        check_preflight_disks(probe, disks)
        check_confirmation_refusals(guest, target, disks)
        guest.command('echo occupied > /install')
        for command in (probe, install, deploy):
            output = guest.command(command, status=1)
            require('/install: private mountpoint already exists' in output, output)
            check_refusal_effects(guest, command, output, disks, occupied=True)
        output = guest.command(wizard, status=1)
        require(f"{target}: failed at Checking target availability: private mountpoint unavailable" in output
                and "Disk writes did not start; disk was not modified." in output
                and not any(marker in output for marker in ("Installation complete.", "partially modified",
                                                            "Recovery (profile:", "--inspect", "--verify-all")), output)
        check_refusal_effects(guest, wizard, output, disks, occupied=True, wizard_target=target)
        guest.command('rm /install')
        output = guest.command(wizard, timeout=300)
        check_wizard_progress(iso, output, disk=target)
        require('install' not in guest.command('ls /').split(), 'installer left /install behind')
        check_preflight_disks(wizard, disks[:1])
        require(image.stat().st_size == target_size, f'{wizard}: {target} size changed')
        disks = (disks[0], (target, image, target_size, fingerprint(image)))
        output = guest.command(probe, status=1)
        require(f'Preflight refused for {target}: {EXISTING_NODES}' in output, output)
        check_existing_nodes_hint(output, target)
        check_refusal_effects(guest, probe, output, disks)
        guest.command(f'mount -t ext2 -o ro {target}2 /mnt')
        output = guest.command(probe, status=1)
        require(f'Preflight refused for {target}: disk or child partition is mounted' in output, output)
        check_refusal_effects(guest, probe, output, disks, expected_mount=f'{target}2 on /mnt type ext2 (ro)')
        guest.command('umount /mnt')
        guest.poweroff()
    check_preflight_disks('after shutdown', disks)
    print(f"PASS preflight: same-session wizard installation on {target}, /dev/sda unchanged", flush=True)


def adjacent_disk(folder):
    neighbor = folder / "neighbor.img"
    blank(neighbor, 32 * MIB)
    with neighbor.open("r+b") as disk:
        disk.seek(MIB)
        disk.write(b"adjacent AHCI disk")
    return neighbor


def failures(iso, folder):
    neighbor = adjacent_disk(folder)
    incomplete = "installation incomplete; disk may have been modified"
    cases = (
        ("partitioned", None, (), EXISTING_NODES),
        ("gpt", 1, STAGES[:2], "possible partial GPT write; no rollback", "primary GPT header write failed"),
        ("fat32", INSTALL_RANGES[0][0], STAGES[:3], "GPT written; filesystems may be partially modified",
         "FAT32: boot sector write failed"),
        ("esp", esp_fault_lba(), STAGES[:5], "GPT written; filesystems may be partially modified",
         "ESP: boot file or metadata write failed"),
    )
    for name, fault, stages, *errors in cases:
        print(f"RUN --install {name}", flush=True)
        image = folder / f"target-{name}.img"
        blank(image)
        if fault is None:
            run("sfdisk", "--quiet", image, input="label: gpt\nstart=2048, size=16384\n", text=True, timeout=30)
        with installer_session(iso, f"installer-{name}", [image, neighbor], f"--install {name}",
                               readonly=fault is None, fail_write_lba=fault) as guest:
            output = guest.command(INSTALL, status=1, timeout=300)
            guest.poweroff()
        require(image.stat().st_size == SIZE, f"{name}: target size changed")
        markers = (*STAGES, *errors, ABORTED, incomplete)
        observed = re.findall("|".join(map(re.escape, markers)), output)
        require(observed == [*stages, *errors, ABORTED if fault is None else incomplete], output)
        if name == "gpt":
            prepared_gpt(image, failed_primary_header=True)
            check_blank_ranges(image, INSTALL_RANGES, "GPT")
        elif name == "fat32":
            check_fat32_failure(image)
        elif name == "esp":
            check_esp_failure(image, folder)
        print(f"PASS --install {name}: exit 1, stage boundary, offline state and neighbor", flush=True)

    wizard_gpt_failure(iso, folder, "cli", neighbor)


def wizard_gpt_failure(iso, folder, profile, neighbor=None):
    desktop = profile == "desktop"
    if neighbor is None:
        neighbor = adjacent_disk(folder)
    image = folder / "target-wizard-gpt.img"
    blank(image)
    with installer_session(iso, "installer-wizard-gpt", [image, neighbor], f"{profile} wizard GPT failure",
                           fail_write_lba=1, desktop=desktop) as guest:
        output = guest.command(wizard_input(2 if desktop else 1), status=1, timeout=900 if desktop else 300)
        check_stages(output, ("Installing on /dev/sda", "GPT: writing partition table",
                              "failed at GPT: writing partition table: primary GPT header write failed",
                              "Disk writes started; disk may have been partially modified.",
                              f"Recovery (profile: {profile}): Back up your data first.",
                              "Run diagnostics from the original installation ISO.",
                              "szpontinstall --inspect --disk /dev/sda",
                              "Only if inspection recommends file verification, run:",
                              f"szpontinstall --verify-all --disk /dev/sda --profile {profile}"))
        require(all(output.count(marker) == 1 for marker in ("Recovery (profile:", "--inspect", "--verify-all"))
                and output.count("Desktop requires the full ISO.") == int(desktop)
                and not any(marker in output for marker in ("Installation complete.", "FAT32: formatting ESP",
                                                            "--confirm-erase", "boot the installed disk")), output)
        guest.poweroff()
    prepared_gpt(image, failed_primary_header=True)
    print(f"PASS {profile} wizard GPT failure: stage, write status and recovery commands", flush=True)


@contextmanager
def m3_workspace(parent, prefix=None):
    """Fail on cleanup unless a scenario failure is already propagating."""
    workspace = tempfile.TemporaryDirectory(prefix=prefix, dir=parent)
    try:
        yield Path(workspace.name)
    except BaseException:
        try:
            workspace.cleanup()
        except (Exception, SystemExit, KeyboardInterrupt) as exc:
            reason = str(exc) or type(exc).__name__
            print(f"M3 workspace-cleanup {workspace.name}: {reason}", file=sys.stderr)
        raise
    else:
        workspace.cleanup()


def m3_inputs(iso):
    return {"iso": iso, "kernel": iso.parent / "szpontos-kernel", "initramfs": iso.parent / "initramfs.tar"}


def check_m3_report(report, paths):
    def identity(path, *, follow_symlinks=True):
        try:
            try:
                info = path.stat() if follow_symlinks else path.lstat()
            except FileNotFoundError:
                # A missing input (including a dangling link) may name the future report.
                info = None
            return path.resolve(), info
        except (OSError, RuntimeError) as exc:
            raise DependencyError(f"cannot establish identity of {path} for M3 report {report}: {exc}") from exc

    destination, previous = identity(report, follow_symlinks=False)
    if previous is not None and not stat.S_ISREG(previous.st_mode):
        raise DependencyError(f"M3 report must be a regular file, not a symlink or special object: {report}")
    for path in paths:
        resolved, source = identity(path)
        if resolved == destination or (previous is not None and source is not None
                                       and os.path.samestat(previous, source)):
            raise DependencyError(f"M3 report {report} conflicts with input {path}")


def m3_preflight(iso, test_iso):
    return check_tools("uefi" if test_iso is None else "all")


def m3_check_media(iso, test_iso):
    build = iso.parent
    try:
        if not hasattr(hashlib, "file_digest"):
            raise DependencyError("Python 3.11+ required for disk fingerprints")
        for medium in (iso, test_iso):
            if medium is None:
                continue
            for path in m3_inputs(medium).values():
                if not path.is_file():
                    raise DependencyError(f"missing build artifact: {path}")
        if test_iso is None:
            return  # Desktop boots reuse one disk without sparse copies.
        for kind, cli, interruption in (("build directory", build, test_iso.parent),
                                        ("ISO", iso, test_iso)):
            try:
                shared = cli.samefile(interruption)
            except OSError as exc:
                raise DependencyError(
                    f"cannot compare {kind} identity for {cli} and {interruption}: {exc}") from exc
            if shared:
                raise DependencyError(f"interruption requires a separate {kind}: {cli} and {interruption}")
        # Probe the exact copy options: coreutils version banners vary by distribution.
        with m3_workspace(build) as tmp:
            source, copy = tmp / "source", tmp / "copy"
            source.write_bytes(b"abc")
            sparse_copy(source, copy, timeout=5)
            sparse_range(source, copy, skip=2, seek=1, count=1)
            sparse_range(source, copy, skip=1, seek=3, count=1)
            if copy.read_bytes() != b"accb":
                raise DependencyError("sparse copy requires GNU cp and dd with byte offsets")
    except (DependencyError, OSError, subprocess.SubprocessError) as exc:
        raise SystemExit(f"BLOCKED M3 preflight: {exc}") from exc


def m3_digest(path):
    try:
        return fingerprint(path).hex()
    except OSError as exc:
        raise OSError(f"cannot fingerprint {path}: {exc}") from exc


def m3_input_reads(paths):
    """Use the same ordered, measured full-file reads for both integrity passes."""
    for profile, files in paths.items():
        for kind, path in files.items():
            yield profile, kind, path, m3_digest(path)


def qualify_m3(iso, test_iso=None, *, editor=False, cli_profile=False, gui=False):
    run_start = time.monotonic()
    media = {"desktop": iso} if test_iso is None else {"cli": iso, "interruption": test_iso}
    paths = {profile: m3_inputs(medium) for profile, medium in media.items()}
    suffix = "-gui" if gui else "-cli-from-desktop" if cli_profile else ""
    report_path = iso.parent / f"m3-report{suffix}.json"
    with ExitStack() as locks:
        try:
            iso.parent.mkdir(parents=True, exist_ok=True)
            locks.enter_context(lock_m3_directories(medium.parent for medium in media.values()))
            check_m3_report(report_path, (path for files in paths.values() for path in files.values()))
        except (DependencyError, OSError) as exc:
            raise SystemExit(f"BLOCKED M3 preflight: {exc}") from exc

        report = M3Report(report_path, paths, run_start)
        try:
            run_m3(iso, test_iso, paths, report, editor=editor, cli_profile=cli_profile, gui=gui)
        except DependencyError as exc:
            # Unsafe report destination: even a BLOCKED snapshot could destroy an input.
            raise SystemExit(f"BLOCKED M3 preflight: {exc}") from exc


def run_m3(iso, test_iso, paths, report, *, editor, cli_profile, gui):
    build = iso.parent
    baseline = {}
    # Even a BLOCKED report must wait until all known firmware paths are safe.
    dependency_error = None
    try:
        firmware = m3_preflight(iso, test_iso)
    except DependencyError as exc:
        dependency_error = exc
        firmware = exc.firmware_paths
    check_m3_report(report.path, firmware)
    with report.preflight():
        if dependency_error is not None:
            raise SystemExit(f"BLOCKED M3 preflight: {dependency_error}") from dependency_error
        paths["firmware"] = dict(zip(("OVMF_CODE", "OVMF_VARS"), firmware, strict=True))
        report.start_preflight(paths["firmware"])
        try:
            revision = run("git", "rev-parse", "HEAD", cwd=Path(__file__).resolve().parent,
                           capture_output=True, text=True).stdout.strip()
            report.set_revision(revision)
        except (OSError, subprocess.SubprocessError):
            pass  # A source archive may lack Git metadata.
        m3_check_media(iso, test_iso)
        for profile, kind, path, digest in m3_input_reads(paths):
            baseline[profile, kind] = digest
            report.record_digest(profile, kind, digest)

    if gui:
        m3_gui_stages(iso, firmware, report.stage)
    elif test_iso is None:
        stage = "desktop-uefi" if editor else "desktop-boot"
        if cli_profile:
            stage = "cli-from-desktop"
        with report.stage(stage), m3_workspace(build, "installer-uefi-") as folder:
            image = folder / "installed.img"
            if cli_profile:
                cli_from_desktop(iso, image, folder, *firmware)
            else:
                desktop_boot(iso, image, folder, *firmware, editor=editor)
    else:
        m3_cli_stages(iso, test_iso, firmware, report.stage)
    with report.stage("input-integrity"):
        for profile, kind, path, digest in m3_input_reads(paths):
            require(digest == baseline[profile, kind], f"SHA-256 changed: {path}")
    report.finish()


def m3_gui_stages(iso, firmware, stage):
    build = iso.parent
    for profile, device, mismatch in (("cli", "/dev/sda", "/dev/sdb"),
                                      ("desktop", "/dev/sdb", "/dev/sda")):
        name = f"gui-{profile}"
        with ExitStack() as workspace:
            with stage(f"{name}-install"):
                folder = workspace.enter_context(m3_workspace(build, f"installer-{name}-"))
                image = folder / "installed.img"
                guid, neighbor = gui_install(iso, image, folder, profile, device, mismatch)
            with stage(f"{name}-verify-all"):
                # With the neighbor detached, even the desktop target is /dev/sda.
                try:
                    verify_all_from_iso(iso, image, name, full_iso=True, profile=profile)
                except Exception as exc:
                    log = build / f"partitions-installer-verify-all-{name}.log"
                    raise RuntimeError(f"GUI {profile} verification failed: {exc}; see {log}") from exc
            with stage(f"{name}-boot"):
                if profile == "cli":
                    boot_installed_cli(build, image, guid, *firmware, name="installer-gui-cli")
                else:
                    boot_installed_desktop(build, image, guid, *firmware, spare=neighbor)
                # Report cleanup errors before declaring this profile complete.
                workspace.close()


def m3_cli_stages(iso, test_iso, firmware, stage):
    build = iso.parent
    with ExitStack() as workspace:
        with stage("workspace-create"):
            folder = workspace.enter_context(m3_workspace(build, "installer-uefi-"))
        image = folder / "installed.img"
        with stage("preflight-install"):
            preflight(iso, image)
        with stage("inspect"):
            parts = inspect(build, image, folder)
        with stage("inspect-committed"):
            inspect_from_iso(iso, image, state="committed")
        with stage("verify-content"):
            verify_content(iso, image, parts)
        with stage("verify-esp"):
            verify_esp(iso, image, parts)
        with stage("verify-all"):
            verify_all(iso, image, parts)
        with stage("duplicate-root-inspection"):
            duplicate_root_inspection(iso, image, parts)
        for name in ("commit", "fstab", "metadata", "library"):
            with stage(f"{name}-rescue"):
                rescue_variants(iso, image, folder, parts, *firmware, name=name)
        with stage("duplicate-root-rescue"):
            duplicate_root_rescue(build, image, folder, parts, *firmware)
        with stage("incomplete-inventory-rescue"):
            incomplete_inventory_rescue(build, image, folder, parts, *firmware)
        with stage("power-loss"):
            power_loss(build, image, folder, parts, *firmware)
        with stage("power-loss-fsync"):
            power_loss(build, image, folder, parts, *firmware, fsync=True)
        # Persistence writes to the original disk only after all copies have booted.
        with stage("uefi"):
            boot_check(build, image, folder, parts, *firmware, check_document=check_cli_document,
                       check_settings_directory=check_cli_settings_directory)
        with stage("workspace-cleanup"):
            workspace.close()
    with stage("incomplete-inventory-install"), m3_workspace(build, "installer-inventory-") as tmp:
        incomplete_inventory_install(iso, tmp)
    with stage("failures"), m3_workspace(build, "installer-failures-") as tmp:
        failures(iso, tmp)
    with stage("interruption", test_iso.parent), m3_workspace(test_iso.parent, "installer-interruption-") as tmp:
        interruption(test_iso, tmp, *firmware)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path)
    scenario = parser.add_mutually_exclusive_group()
    scenario.add_argument("--gui", action="store_true", help="install CLI and desktop through SzpontUI, verify from ISO and boot each disk under UEFI")
    scenario.add_argument("--cli-from-desktop", action="store_true", help="install CLI from desktop ISO and boot without X11")
    scenario.add_argument("--desktop", action="store_true", help="install desktop and verify SzpontEdit persistence across three disk-only UEFI boots")
    scenario.add_argument("--desktop-boot", action="store_true", help="verify desktop login and home persistence across three disk-only UEFI boots")
    scenario.add_argument("--m3", type=Path, metavar="INTERRUPTION_ISO", help="qualify all installer scenarios")
    scenario.add_argument("--failures", action="store_true", help="exercise refusal and injected write failures")
    scenario.add_argument("--preflight", action="store_true", help="verify non-destructive UEFI readiness checks")
    scenario.add_argument("--verify-content", action="store_true", help="verify intact and byte-modified installations")
    scenario.add_argument("--verify-esp", action="store_true", help="verify intact ESP and FAT32 and Limine faults")
    scenario.add_argument("--verify-all", action="store_true", help="verify independent and combined ESP and Ext2 faults")
    scenario.add_argument("--commit-rescue", dest="rescue", action="store_const", const="commit",
                          help="boot valid and rejected installation commits")
    scenario.add_argument("--fstab-rescue", dest="rescue", action="store_const", const="fstab",
                          help="boot extended and rejected root fstabs")
    scenario.add_argument("--metadata-rescue", dest="rescue", action="store_const", const="metadata",
                          help="inspect, verify and boot /etc, fstab, /bin and init inode variants")
    scenario.add_argument("--library-rescue", dest="rescue", action="store_const", const="library",
                          help="boot valid and rejected installed library links")
    scenario.add_argument("--duplicate-root-inspection", action="store_true",
                          help="inspect and verify unique and duplicate root PARTUUIDs from the CLI ISO")
    scenario.add_argument("--duplicate-root-rescue", action="store_true", help="boot with unique and duplicate root PARTUUIDs")
    scenario.add_argument("--incomplete-inventory-rescue", action="store_true",
                          help="boot with complete and incomplete MBR scans on a neighboring disk")
    scenario.add_argument("--incomplete-inventory-install", action="store_true",
                          help="verify ISO installer refusal with an incomplete neighboring MBR scan")
    scenario.add_argument("--interruption", action="store_true", help="boot mid-copy, pre-commit and committed disks")
    scenario.add_argument("--power-loss", action="store_true", help="kill installed guest after sync and reboot its disk")
    scenario.add_argument("--power-loss-fsync", action="store_true", help="kill after file and directory fsync and reboot")
    args = parser.parse_args()
    if args.m3 or args.desktop or args.desktop_boot or args.cli_from_desktop or args.gui:
        try:
            iso = args.iso.resolve()
            test_iso = args.m3.resolve() if args.m3 else None
        except (OSError, RuntimeError) as exc:
            raise SystemExit(f"BLOCKED M3 preflight: cannot resolve ISO identity: {exc}") from exc
        return qualify_m3(iso, test_iso, editor=args.desktop, cli_profile=args.cli_from_desktop, gui=args.gui)
    iso = args.iso.resolve(strict=True)
    try:
        iso_only = args.failures or args.preflight or args.incomplete_inventory_install or args.duplicate_root_inspection
        firmware = check_tools("partitions" if iso_only else "uefi")
    except DependencyError as exc:
        parser.exit(1, f"{exc}\n")
    with tempfile.TemporaryDirectory(prefix="installer-uefi-", dir=iso.parent) as tmp:
        folder = Path(tmp)
        if args.failures:
            return failures(iso, folder)
        if args.incomplete_inventory_install:
            return incomplete_inventory_install(iso, folder)
        image = folder / "installed.img"
        if args.preflight:
            return preflight(iso, image)
        if args.interruption:
            return interruption(iso, folder, *firmware)
        install(iso, image)
        if args.duplicate_root_inspection:
            return duplicate_root_inspection(iso, image, partitions(image))
        parts = inspect(iso.parent, image, folder)
        if args.power_loss or args.power_loss_fsync:
            return power_loss(iso.parent, image, folder, parts, *firmware, fsync=args.power_loss_fsync)
        if args.verify_content:
            return verify_content(iso, image, parts)
        if args.verify_esp:
            return verify_esp(iso, image, parts)
        if args.verify_all:
            return verify_all(iso, image, parts)
        if args.duplicate_root_rescue:
            return duplicate_root_rescue(iso.parent, image, folder, parts, *firmware)
        if args.incomplete_inventory_rescue:
            return incomplete_inventory_rescue(iso.parent, image, folder, parts, *firmware)
        if args.rescue:
            return rescue_variants(iso, image, folder, parts, *firmware, name=args.rescue)
        inspect_from_iso(iso, image, state="committed")
        boot_check(iso.parent, image, folder, parts, *firmware, check_document=check_cli_document,
                   check_settings_directory=check_cli_settings_directory)


if __name__ == "__main__":
    main()
