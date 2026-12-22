#!/usr/bin/env python3
"""Build an isolated test kernel and verify real remote TLBs under QEMU SMP."""
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build" / "vmm-smp-selftest"


def main():
    subprocess.run(["make", "limine"], cwd=ROOT, check=True)
    subprocess.run(["make", "-C", "kernel", f"-j{os.cpu_count() or 2}",
                    f"BUILD_DIR={BUILD}", "VMM_SMP_SELFTEST=1"], cwd=ROOT, check=True)
    tree = BUILD / "iso"
    boot = tree / "boot"
    limine = boot / "limine"
    limine.mkdir(parents=True, exist_ok=True)
    shutil.copy2(BUILD / "szpontos-kernel", boot / "szpontos-kernel")
    for name in ("limine-bios.sys", "limine-bios-cd.bin"):
        shutil.copy2(ROOT / "limine-bin" / name, limine / name)
    (limine / "limine.conf").write_text(
        "timeout: 0\n/SMP TLB regression\n    protocol: limine\n"
        "    resolution: 640x480x32\n    kernel_path: boot():/boot/szpontos-kernel\n")
    iso = BUILD / "test.iso"
    subprocess.run(["xorriso", "-as", "mkisofs", "-b", "boot/limine/limine-bios-cd.bin",
                    "-no-emul-boot", "-boot-load-size", "4", "-boot-info-table",
                    str(tree), "-o", str(iso)], check=True, capture_output=True)
    subprocess.run([str(ROOT / "limine-bin" / "limine"), "bios-install", str(iso)],
                   check=True, capture_output=True)
    for cpus in (2, 4):
        run_qemu(iso, cpus)


def run_qemu(iso, cpus):
    log = BUILD / f"serial-{cpus}.log"
    command = [
        "qemu-system-x86_64", "-accel", "tcg", "-cpu", "max", "-smp", str(cpus),
        "-m", "256M", "-display", "none", "-serial", "stdio", "-monitor", "none",
        "-net", "none", "-no-reboot", "-cdrom", str(iso),
        "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04",
    ]
    try:
        result = subprocess.run(command, capture_output=True, timeout=45)
    except subprocess.TimeoutExpired as exc:
        output = (exc.stdout or b"").decode(errors="replace") + (exc.stderr or b"").decode(errors="replace")
        log.write_text(output)
        raise SystemExit(f"QEMU TLB regression timed out:\n{output}") from exc
    output = result.stdout.decode(errors="replace") + result.stderr.decode(errors="replace")
    log.write_text(output)
    if result.returncode != 33 or f"VMM SMP HARDWARE PASS: {cpus} CPUs" not in output:
        raise SystemExit(f"QEMU TLB regression failed ({result.returncode}):\n{output}")
    print(f"PASS: QEMU {cpus}-vCPU hardware TLB write/NX/unmap revocation and frame reuse")


if __name__ == "__main__":
    main()
