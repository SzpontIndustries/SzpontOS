#!/usr/bin/env python3
"""Exercise the graphical session in QEMU using the guest's keyboard and serial console."""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import tempfile
import time

from make_ext2_disk import make_ext2_image, tool

ROOT = Path(__file__).resolve().parents[1]
LOGIN_READY = r"\[szpontlogin\] Display Manager ready\."
DESKTOP_READY = r"\[szpontdesktop\] Szpont Experience Desktop Environment ready\."
APP_DRAWN = r"SzpontUI.*MIT-SHM dla okna"
EDITOR_READY = r"\[SzpontEdit\] Editor ready\n"


class SerialGuest:
    def __init__(self, process, channel, output, directory):
        self.process = process
        self.channel = channel
        self.output = output
        self.directory = directory

    def qmp(self, command, **arguments):
        packet = {"execute": command, "arguments": arguments}
        self.channel.write(json.dumps(packet).encode() + b"\n")
        while line := self.channel.readline():
            reply = json.loads(line)
            if "error" in reply:
                raise RuntimeError(f"QMP {command}: {reply['error']}")
            if "return" in reply:
                return reply["return"]
        raise RuntimeError("The QEMU monitor disconnected.")

    def log(self):
        return self.output.read_text(errors="replace").replace("\r", "")

    def mark(self):
        return len(self.log())

    def wait(self, pattern, after=0, timeout=100):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            log = self.log()
            if "KERNEL CPU EXCEPTION" in log or "USER CPU EXCEPTION" in log or self.process.poll() is not None:
                raise RuntimeError(log[-4500:])
            if match := re.search(pattern, log[after:], re.MULTILINE):
                return after + match.end()
            time.sleep(0.10)
        raise TimeoutError(f"{pattern}\n{self.log()[-5000:]}")

    def serial(self, command):
        self.process.stdin.write((command + "\n").encode())
        self.process.stdin.flush()


class DesktopControls:
    """Keyboard and framebuffer actions shared by ISO and installed guests."""

    def key(self, *keys):
        self.qmp("send-key", keys=[{"type": "qcode", "data": key} for key in keys],
                 **{"hold-time": 65})
        time.sleep(0.16)

    def type(self, text):
        special = {" ": "spc", ".": "dot", "/": "slash", "-": "minus"}
        for character in text:
            if character in special:
                self.key(special[character])
            elif character.isascii() and character.isalnum():
                if character.isupper():
                    self.key("shift", character.lower())
                else:
                    self.key(character)
            else:
                raise ValueError(f"No QEMU scancode mapping for {character!r}")

    def capture(self, name):
        screenshot = self.directory / f"{name}.ppm"
        self.qmp("screendump", filename=str(screenshot))
        with screenshot.open("rb") as file:
            assert file.readline().strip() == b"P6"
            width, height = (int(value) for value in file.readline().split())
            assert file.readline().strip() == b"255"
            return width, height, file.read()

    def launch(self, name):
        start = self.mark()
        self.key("meta_l")
        time.sleep(.65)
        self.type(name)
        self.key("ret")
        if name == "szpontedit":
            timeout = 20
            try:
                self.wait(EDITOR_READY, start, timeout=timeout)
            except TimeoutError as exc:
                raise TimeoutError(f"SzpontEdit startup timeout after {timeout}s waiting for editor focus") from exc
            return
        # A newly started SzpontUI client opens its own X11 connection.
        self.wait(r"NET: AF_UNIX connect successful![\s\S]*?" + APP_DRAWN, start)
        time.sleep(0.55)

    def login(self):
        password = next(line.split(":")[1] for line in
                        (ROOT / "userland/skeleton/etc/shadow").read_text().splitlines()
                        if line.startswith("szpont:"))
        self.type(password)
        start = self.mark()
        self.key("ret")
        self.wait(DESKTOP_READY, start)
        time.sleep(0.65)

    def logout(self):
        start = self.mark()
        self.key("alt", "q")
        self.wait(r"\[szpontlogin\] Returned to sign-in", start, timeout=25)
        return start

    def save_document(self, path, text, *, wait_after_submit=True):
        self.launch("szpontedit")
        self.type(text)
        self.key("ret")
        self.choose_document(path, "ctrl", "shift", "s", wait_after_submit=wait_after_submit)

    def choose_document(self, path, *shortcut, wait_after_submit=True):
        start = self.mark()
        self.key(*shortcut)
        timeout = 20
        try:
            self.wait(APP_DRAWN, start, timeout=timeout)
        except TimeoutError as exc:
            raise TimeoutError(f"SzpontEdit file picker timeout after {timeout}s: {path}") from exc
        time.sleep(.65)
        self.key("ctrl", "a")
        self.type(path)
        submitted = self.mark()
        self.key("ret")
        if wait_after_submit:
            time.sleep(1.0)
        return submitted


class Guest(SerialGuest, DesktopControls):
    pass


def brightness(frame, x, y):
    width, height, data = frame
    index = (int(y * height) * width + int(x * width)) * 3
    return sum(data[index:index + 3])


def check_appearance(guest, size, scale_200):
    dark = guest.capture("login-dark")
    assert dark[:2] == size, f"Expected {size}, got {dark[:2]}"
    guest.key("tab")
    guest.key("tab")
    guest.key("ret")
    time.sleep(1.0)
    light = guest.capture("login-light")
    assert brightness(light, .17, .14) > brightness(dark, .17, .14) + 360, "Greeter theme did not change"
    # Live greeter: theme -> power -> installer -> accounts -> password.
    for _ in range(4):
        guest.key("tab")
    guest.type("incorrect")
    guest.key("ret")
    time.sleep(.65)
    failure = guest.capture("login-error")
    assert failure[2] != light[2]
    guest.login()
    desktop = guest.capture("desktop-dark")
    assert brightness(desktop, .45, .12) < brightness(light, .17, .14) - 360, "Greeter theme leaked into profile"
    assert brightness(desktop, .5, .005) < 120, "Unexpected top bar over desktop wallpaper"

    term_start = len(guest.log())
    guest.key("alt", "2")
    guest.wait(APP_DRAWN, term_start, timeout=20)
    time.sleep(0.55)
    guest.type("help")
    guest.key("ret")
    time.sleep(0.25)
    guest.key("meta_l", "right")
    time.sleep(0.35)
    guest.launch("szpontsettings")
    guest.capture("desktop-term-and-settings")
    # Focus starts on sidebar Search -> 6 Tabs reach Theme ListBox (5 tabs + Search), Down picks Light, 7 Tabs reach Apply
    for _ in range(6):
        guest.key("tab")
    guest.key("down")
    for _ in range(7):
        guest.key("tab")
    guest.key("ret")
    start = len(guest.log())
    time.sleep(1.0)
    guest.serial("cat /home/szpont/.config/szpontos/appearance.conf")
    guest.wait(r"^theme=light$", start, timeout=20)
    deadline = time.monotonic() + 15
    while True:
        live = guest.capture("desktop-light")
        if brightness(live, .8, .02) > brightness(desktop, .8, .02) + 360 and \
           brightness(live, .90, .978) > brightness(desktop, .90, .978) + 300:
            break
        if time.monotonic() >= deadline:
            raise AssertionError("Desktop theme or floating bottom taskbar did not update")
        time.sleep(.5)
    print("PASS  greeter, password retry, live profile theme")

    if scale_200:
        # From Apply, 5 Shift+Tabs reach UI Scale SegmentedControl; 3x Right picks 200%
        for _ in range(5):
            guest.key("shift", "tab")
        for _ in range(3):
            guest.key("right")
        for _ in range(5):
            guest.key("tab")
        guest.key("ret")
        start = len(guest.log())
        time.sleep(1.0)
        guest.serial("cat /home/szpont/.config/szpontos/appearance.conf")
        guest.wait(r"^scale=200$", start, timeout=20)
        guest.capture("desktop-scale-200")
        print("PASS  200% profile scale")


def check_applications(guest):
    guest.save_document("/home/szpont/desktop-check.txt", "draft")
    start = len(guest.log())
    guest.serial("cat /home/szpont/desktop-check.txt")
    guest.wait(r"^draft$", start, timeout=20)
    guest.key("ctrl", "a")
    guest.key("ctrl", "c")
    guest.key("ctrl", "end")
    guest.key("ctrl", "v")
    guest.key("ctrl", "s")
    time.sleep(.65)
    start = len(guest.log())
    guest.serial("cat /home/szpont/desktop-check.txt")
    guest.wait(r"^draft\ndraft$", start, timeout=20)
    guest.type(" unsaved")
    guest.key("alt", "f4")
    time.sleep(.5)
    guest.capture("editor-discard-confirmation")
    guest.key("esc")
    for _ in " unsaved":
        guest.key("ctrl", "z")
    guest.key("ctrl", "s")
    time.sleep(.65)
    start = len(guest.log())
    guest.serial("cat /home/szpont/desktop-check.txt")
    guest.wait(r"^draft\ndraft$", start, timeout=20)
    print("PASS  editor save, clipboard, undo, close confirmation")

    guest.launch("szpontcalc")
    guest.type("12")
    guest.key("shift", "equal")
    guest.type("3")
    guest.key("shift", "8")
    guest.type("4")
    guest.key("ret")
    time.sleep(.6)
    guest.capture("calculator")
    guest.key("tab")
    guest.key("tab")
    guest.key("ret")
    guest.key("meta_l", "left")
    time.sleep(.5)
    guest.capture("calculator-snapped")
    guest.key("alt", "tab")
    guest.key("ctrl", "end")
    guest.key("ctrl", "v")
    time.sleep(.5)
    guest.key("ret")
    guest.key("ctrl", "s")
    time.sleep(.65)
    start = len(guest.log())
    guest.serial("cat /home/szpont/desktop-check.txt")
    guest.wait(r"^24$", start, timeout=20)
    guest.key("alt", "f4")
    guest.key("alt", "f4")
    print("PASS  calculator result, cross-application clipboard and window snapping")


def check_restored(guest, scale_200):
    guest.login()
    restored = guest.capture("after-reboot")
    assert brightness(restored, .45, .12) > 400, "Light theme was not loaded after reboot"
    start = len(guest.log())
    guest.serial("cat /home/szpont/.config/szpontos/appearance.conf")
    guest.wait(r"^theme=light\nscale=" + ("200" if scale_200 else "100") + "$", start, timeout=20)
    start = len(guest.log())
    guest.serial("cat /home/szpont/desktop-check.txt")
    guest.wait(r"^draft\ndraft\n24$", start, timeout=20)
    print("PASS  theme and editor document restored after reboot")


def run(args, iso, qmp_path, disk=None, verify=False):
    log = args.output / ("serial-reboot.log" if verify else "serial.log")
    video = ["-vga", "std", "-global", "VGA.vgamem_mb=64"] if args.gpu == "vga" else [
        "-vga", "virtio", "-global", f"virtio-vga.xres={args.size[0]}",
        "-global", f"virtio-vga.yres={args.size[1]}",
    ]
    command = ["qemu-system-x86_64", "-M", "q35,i8042=on", "-cpu", "max", "-smp", "2", "-m", "1024",
               *video, "-display", "none", "-boot", "d", "-cdrom", str(iso), "-serial", "stdio", "-monitor", "none",
               "-nic", "none", "-no-reboot", "-qmp", f"unix:{qmp_path},server=on,wait=off"]
    if disk:
        command.extend(["-drive", f"file={str(disk).replace(',', ',,')},format=raw,if=ide,index=0,file.locking=on"])
    with log.open("wb") as file:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=file, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 10
            while not qmp_path.exists() and time.monotonic() < deadline:
                if process.poll() is not None:
                    raise RuntimeError(log.read_text(errors="replace"))
                time.sleep(.05)
            with socket.socket(socket.AF_UNIX) as connection:
                connection.settimeout(35)
                connection.connect(str(qmp_path))
                with connection.makefile("rwb", buffering=0) as channel:
                    json.loads(channel.readline())
                    guest = Guest(process, channel, log, args.output)
                    guest.qmp("qmp_capabilities")
                    if args.force_software:
                        forced = guest.wait(r"Forced software fallback via XORG_SW=1")
                        guest.wait(LOGIN_READY, forced)
                    else:
                        guest.wait(LOGIN_READY)
                    time.sleep(0.8)
                    if disk and "VFS: Mounted /dev/sda (ext2) at '/home'" not in guest.log():
                        raise RuntimeError("No persistent /home before login")
                    if verify:
                        check_restored(guest, args.scale_200)
                    else:
                        check_appearance(guest, args.size, args.scale_200)
                        if not args.quick:
                            check_applications(guest)
                    start = guest.logout()
                    if disk:
                        # Shut down while only the serial shell is reading COM1.
                        guest.serial("poweroff" if verify else "reboot")
                        if process.wait(timeout=25) or "VFS: Unmounted '/home'" not in guest.log()[start:]:
                            raise RuntimeError(guest.log()[-1800:])
                        return
                    guest.login()
                    second_session = guest.capture("second-session")
                    assert brightness(second_session, .45, .12) > 400, "Profile theme did not survive logout"
                    start = guest.logout()
                    for _ in range(3):
                        guest.key("tab")
                    guest.key("ret")
                    guest.key("tab")
                    guest.key("tab")
                    guest.key("ret")
                    guest.wait(r"X11 session ended cleanly. Returning to TTY", start, timeout=25)
                    print("PASS  logout, profile restored, return to console")
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


def fixture_iso(directory, size, force_software):
    staging = directory / "iso"
    shutil.copytree(ROOT / "build/iso_root", staging, copy_function=os.link)
    config = staging / "boot/limine/limine.conf"
    settings = config.read_text()
    config.unlink()
    config.write_text(settings.replace("2560x1440x32", f"{size[0]}x{size[1]}x32"))
    if force_software:
        rootfs = directory / "rootfs"
        shutil.copytree(ROOT / "build/rootfs", rootfs, copy_function=os.link, symlinks=True)
        startx = rootfs / "usr/bin/startx"
        startx.rename(startx.with_name("startx-real"))
        launcher = directory / "software-xorg.c"
        launcher.write_text(
            '#include <stdlib.h>\n#include <unistd.h>\n'
            'int main(int argc, char **argv) { (void)argc; '
            'if (setenv("XORG_SW", "1", 1) != 0) return 1; '
            'execv("/usr/bin/startx-real", argv); return 1; }\n'
        )
        compiler = (shutil.which("x86_64-elf-gcc") or
                    shutil.which("x86_64-linux-gnu-gcc") or shutil.which("gcc"))
        if not compiler:
            raise RuntimeError("The forced software fixture requires an x86_64 GCC toolchain.")
        subprocess.run(
            [compiler, "-ffreestanding", "-fno-stack-protector", "-nostdlib",
             "-I", str(ROOT / "libc/include"), str(ROOT / "build/libc/crt0.o"), str(launcher),
             "-L", str(ROOT / "build/rootfs/lib"), "-lc", "-o", str(startx)],
            check=True,
        )
        startx.chmod(0o755)
        archive = staging / "boot/initramfs.tar"
        archive.unlink()
        subprocess.run(["python3", str(ROOT / "scripts/make_initramfs.py"), str(rootfs), str(archive),
                        "--kernel", staging / "boot/szpontos-kernel", "--efi", staging / "EFI/BOOT/BOOTX64.EFI"],
                       check=True, stdout=subprocess.DEVNULL)
    image = directory / "test.iso"
    subprocess.run(["xorriso", "-as", "mkisofs", "-b", "boot/limine/limine-bios-cd.bin",
                    "-no-emul-boot", "-boot-load-size", "4", "-boot-info-table",
                    "--efi-boot", "boot/limine/limine-uefi-cd.bin", "-efi-boot-part",
                    "--efi-boot-image", "--protective-msdos-label", str(staging), "-o", str(image)],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run([str(ROOT / "limine-bin/limine"), "bios-install", str(image)],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--gpu", choices=["vga", "virtio"], default="vga")
    parser.add_argument("--iso", type=Path, default=ROOT / "build/szpontos.iso")
    parser.add_argument("--output", type=Path, default=ROOT / "build/desktop-test")
    parser.add_argument("--small", action="store_true", help="Build a temporary 800×600 image from make iso staging")
    parser.add_argument("--scale-200", action="store_true", help="Exercise 200%% UI scale at 2560×1440")
    parser.add_argument("--force-software", action="store_true")
    parser.add_argument("--quick", action="store_true", help="Exercise logins and appearance only")
    parser.add_argument("--persistence", action="store_true", help="Save and verify a profile over two boots of one Ext2 image")
    args = parser.parse_args()
    if args.persistence and args.quick:
        parser.error("--persistence requires the editor test, omit --quick")
    args.size = (800, 600) if args.small else (2560, 1440)
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="szgui-") as directory:
        temporary = Path(directory)
        iso = (
            fixture_iso(temporary, args.size, args.force_software)
            if args.small or args.force_software else args.iso.resolve()
        )
        if args.persistence:
            disk = temporary / "home.img"
            make_ext2_image(disk, 48, 4096)
            for verify in (False, True):
                run(args, iso, temporary / f"qmp-{int(verify)}", disk, verify)
                subprocess.run([tool("e2fsck"), "-fn", disk], check=True)
        else:
            run(args, iso, temporary / "qmp")


if __name__ == "__main__":
    main()
