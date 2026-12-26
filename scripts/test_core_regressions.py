#!/usr/bin/env python3
"""Run kernel regressions with simulated RAM/ports and host-side core utility checks."""
import pathlib
import platform
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
gc_flag = "-Wl,-dead_strip" if platform.system() == "Darwin" else "-Wl,--gc-sections"
failed = []
with tempfile.TemporaryDirectory(prefix="szpontos-regression-") as tmp:
    for name in ("vmm", "ps2", "virtqueue", "virtio_pci", "dma", "present", "event_poll", "epoll"):
        binary = pathlib.Path(tmp) / name
        compile_cmd = [
            "cc", "-std=c17", "-O1", "-g", "-ffunction-sections", "-fdata-sections",
            "-fno-builtin", gc_flag, "-idirafter" if name in ("vmm", "virtqueue", "virtio_pci", "dma", "present", "event_poll", "epoll") else "-I", str(ROOT / "kernel/include"),
            "-I", str(ROOT), str(ROOT / f"scripts/tests/{name}_regression.c"),
            "-o", str(binary),
        ]
        if name in ("vmm", "virtqueue", "virtio_pci", "dma", "present", "event_poll", "epoll"):
            compile_cmd += ["-pthread", "-Wall", "-Wextra", "-Werror"]
        try:
            subprocess.run(compile_cmd, check=True)
            subprocess.run([str(binary)], check=True, timeout=10)
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as exc:
            print(f"FAIL {name} — {exc}", file=sys.stderr)
            failed.append(name)
    if platform.system() == "Linux":
        try:
            # Keep the actual SzpontOS functions, without interposing its allocator on libc.
            obj = pathlib.Path(tmp) / "malloc.o"
            funcs = pathlib.Path(tmp) / "mkstemp.o"
            binary = pathlib.Path(tmp) / "mkstemp"
            subprocess.run(["cc", "-std=c17", "-O2", "-ffreestanding", "-ffunction-sections",
                            "-fdata-sections", "-nostdinc", "-Ilibc/include", "-Ikernel/include/uapi",
                            "-Derrno=sz_errno", "-Dopen=checked_open", "-Dmkstemp=sz_mkstemp",
                            "-Dmkstemps=sz_mkstemps", "-c", "libc/src/stdlib/malloc.c", "-o", obj],
                           cwd=ROOT, check=True)
            subprocess.run(["ld", "-r", "--gc-sections", "-u", "sz_mkstemp", "-u", "sz_mkstemps",
                            obj, "-o", funcs], check=True)
            subprocess.run(["cc", "-std=c17", "-Wall", "-Wextra", "-Werror", funcs,
                            ROOT / "scripts/tests/mkstemp_regression.c", "-o", binary], check=True)
            subprocess.run([binary], cwd=tmp, check=True, timeout=10)
        except (OSError, subprocess.CalledProcessError, subprocess.TimeoutExpired) as exc:
            print(f"FAIL mkstemp — {exc}", file=sys.stderr)
            failed.append("mkstemp")
        try:
            binary = pathlib.Path(tmp) / "epolltest-linux"
            subprocess.run(["cc", "-std=c17", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread",
                            str(ROOT / "userland/test/epolltest.c"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)
        except (OSError, subprocess.CalledProcessError, subprocess.TimeoutExpired) as exc:
            print(f"FAIL epolltest-linux — {exc}", file=sys.stderr)
            failed.append("epolltest-linux")
    try:
        binary = pathlib.Path(tmp) / "cat"
        subprocess.run(["cc", "-std=c17", "-Wall", "-Wextra", "-Werror",
                        str(ROOT / "userland/bin/cat.c"), "-o", str(binary)], check=True)
        payload = bytes(range(256)) * 31 + b"\0tail\xff"
        first, second = pathlib.Path(tmp) / "first", pathlib.Path(tmp) / "second"
        first.write_bytes(payload)
        second.write_bytes(payload[::-1])
        for args, stdin, expected in (([], payload, payload), ([str(first)], b"", payload),
                                     ([str(first), "-", str(second)], b"stdin\0bytes", payload + b"stdin\0bytes" + payload[::-1])):
            result = subprocess.run([str(binary), *args], input=stdin, capture_output=True, timeout=5)
            if result.returncode or result.stdout != expected:
                raise RuntimeError(f"cat binary copy failed: {result.stderr!r}")
        result = subprocess.run([str(binary), str(pathlib.Path(tmp) / "missing"), str(first)], capture_output=True, timeout=5)
        if result.returncode != 1 or result.stdout != payload or b"missing" not in result.stderr:
            raise RuntimeError("cat did not report an input error and continue with the next file")
        with first.open("rb") as readonly:
            result = subprocess.run([str(binary), str(second)], stdout=readonly, stderr=subprocess.PIPE, timeout=5)
        if result.returncode != 1 or b"standard output" not in result.stderr:
            raise RuntimeError("cat did not report an output error")
        print("PASS: cat binary data, stdin, concatenation, input/output errors")
    except (OSError, RuntimeError, subprocess.CalledProcessError, subprocess.TimeoutExpired) as exc:
        print(f"FAIL cat — {exc}", file=sys.stderr)
        failed.append("cat")
if failed:
    sys.exit("Failed regressions — " + ", ".join(failed))
