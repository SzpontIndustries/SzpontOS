#!/usr/bin/env python3
"""Repeat CLI SMP boots and exercise process exit/wait lifetime rules in QEMU."""
import argparse
import json
from pathlib import Path
import time

from test_kernel import require
from test_partitions import Guest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path)
    parser.add_argument("--boots", type=int, default=16, help="number of repeated 4-CPU boots (default: 16)")
    args = parser.parse_args()
    require(args.boots > 0, "--boots must be positive")
    iso = args.iso.resolve(strict=True)
    for cpus, boots in ((1, 1), (4, args.boots)):
        for attempt in range(boots):
            start = time.monotonic()
            with Guest(iso, f"process-{cpus}cpu-{attempt}", [], 512, cpus=cpus) as guest:
                seconds = time.monotonic() - start
                if attempt == 0:
                    guest.proc.stdin.write(b"processcheck; echo __PROCESS_STATUS_$?\n")
                    guest.proc.stdin.flush()
                    result = guest.until(r"(?m)^__PROCESS_STATUS_\d+\n", timeout=120)
                    require("__PROCESS_STATUS_0\n" in result and "PROCESSCHECK_PASS" in result,
                            f"processcheck failed, see {guest.log}:\n{result[-2000:]}")
                else:
                    guest.command("mount -a")
                metadata = json.loads(guest.log.with_suffix(".json").read_text())
                metadata["shell_ready_seconds"] = seconds
                metadata["processcheck"] = attempt == 0
                guest.log.with_suffix(".json").write_text(json.dumps(metadata, indent=2) + "\n")
            print(f"PASS process lifetime: {cpus} CPU, boot {attempt + 1}/{boots}, shell {seconds:.2f}s", flush=True)


if __name__ == "__main__":
    main()
