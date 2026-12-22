#!/usr/bin/env python3
"""Run event-descriptor readiness and blocking-wakeup regressions in QEMU."""
import argparse
import json
from pathlib import Path

from test_kernel import require
from test_partitions import Guest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path)
    parser.add_argument("--repeats", type=int, default=4, help="Boots per CPU configuration")
    args = parser.parse_args()
    require(args.repeats > 0, "--repeats must be positive")
    iso = args.iso.resolve(strict=True)
    for cpus in (1, 4):
        for attempt in range(args.repeats):
            with Guest(iso, f"events-{cpus}cpu-{attempt}", [], 512, cpus=cpus) as guest:
                result = guest.command("eventpollcheck")
                require("EVENTPOLLCHECK_PASS" in result, f"missing event descriptor result: {guest.log}")
                require("[EPOLLTEST] ALL TESTS PASSED!" in guest.command("epolltest"),
                        f"missing epoll regression result: {guest.log}")
                programs = ["eventpollcheck", "epolltest"]
                if attempt == 0:
                    for program in ("eventfdtest", "timerfdtest", "signalfdtest", "kqueuetest"):
                        guest.command(program)
                        programs.append(program)
                metadata = json.loads(guest.log.with_suffix(".json").read_text())
                metadata.update(disk="none", tests=programs, status=0)
                guest.log.with_suffix(".json").write_text(json.dumps(metadata, indent=2) + "\n")
            print(f"PASS event descriptors: {cpus} CPU, boot {attempt + 1}/{args.repeats}", flush=True)


if __name__ == "__main__":
    main()
