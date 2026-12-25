"""Host-side SHA-256 checks for logical disk images and half-open byte ranges."""
import hashlib
import time
from contextlib import contextmanager
from contextvars import ContextVar

MIB = 1024 * 1024
_reads = ContextVar("image_reads", default=None)


@contextmanager
def collect_reads(records):
    """Attribute fingerprints, including those in shared guest helpers, to this scope."""
    token = _reads.set(records)
    try:
        yield
    finally:
        _reads.reset(token)


def fingerprint(image):
    return range_fingerprint(image, 0, None, "whole disk")


def range_fingerprint(image, start, end, region):
    """Hash [start, end) exactly, or read to EOF when end is None."""
    records = _reads.get()
    if records is None:
        return _hash_range(image, start, end, region, None)
    record = dict(path=str(image), region=region, start=start, end=end,
                  bytes=0, operations=0, duration_ns=0, complete=False)
    records.append(record)
    digest = _hash_range(image, start, end, region, record)
    record["complete"] = True
    return digest


def _hash_range(image, start, end, region, record):
    digest = hashlib.sha256()
    # Read holes as zeroes, without buffered read-ahead into a writable partition.
    with image.open("rb", buffering=0) as disk:
        if start:
            disk.seek(start)
        offset = start
        while end is None or offset < end:
            count = MIB if end is None else min(MIB, end - offset)
            if record is None:
                chunk = disk.read(count)
            else:
                record["operations"] += 1
                began = time.monotonic_ns()
                try:
                    chunk = disk.read(count)
                finally:
                    record["duration_ns"] += time.monotonic_ns() - began
                record["bytes"] += len(chunk)
            offset += len(chunk)
            if end is not None and len(chunk) != count:
                raise RuntimeError(f"unexpected EOF in {region} at image byte {offset}")
            if not chunk:
                break
            digest.update(chunk)
    return digest.digest()


def outside_partition_ranges(partitions, size, label, log):
    """Complement ordered (name, partition) pairs with inclusive GPT LBAs in bytes."""
    regions = []
    cursor = 0
    previous = None
    for name, part in partitions:
        start, end = part.get("start"), part.get("end")
        if not (type(start) is int and type(end) is int and 0 < start <= end
                and cursor <= start * 512 and (end + 1) * 512 < size):
            raise RuntimeError(f"{label}: invalid {name} geometry: LBA {start}..{end}, size {size}; "
                               f"QEMU not started ({log})")
        if cursor < start * 512:
            area = f"before {name}" if previous is None else f"between {previous} and {name}"
            regions.append((area, cursor, start * 512))
        cursor = (end + 1) * 512
        previous = name
    regions.append((f"after {previous}" if previous is not None else "whole disk", cursor, size))
    return regions


def outside_root_ranges(root, size, label, log):
    return outside_partition_ranges([("root", root)], size, label, log)


def image_baseline(disks, read_range=range_fingerprint):
    return {(disk, area): read_range(disk, lo, hi, area)
            for disk, _, _, ranges in disks for area, lo, hi in ranges}


def image_diagnostics(disks, before, label, log, read_range=range_fingerprint):
    changed, errors = [], []
    for disk, device, expected, ranges in disks:
        image = f"{disk.name} ({device})"
        try:
            actual = disk.stat().st_size
        except OSError as exc:
            errors.append(f"{image} stat failed: {exc}")
            continue
        if actual != expected:
            changed.append(f"{image} image size {expected} -> {actual} [{min(expected, actual)}, {max(expected, actual)})")
        for area, lo, hi in ranges:
            region = f"{image} {area} [{lo}, {hi})"
            try:
                digest = read_range(disk, lo, hi, area)
            except (OSError, RuntimeError) as exc:
                errors.append(f"{region} read failed: {exc}")
                continue
            if digest != before[disk, area]:
                changed.append(region)
    if changed:
        errors.insert(0, f"modified {', '.join(changed)}")
    return f"{label}: {'; '.join(errors)}: {log}" if errors else None


@contextmanager
def checked_image_session(start_session, disks, before, label, log, diagnostics=image_diagnostics):
    """Check after guest teardown, preserving any startup, guest or teardown failure."""
    try:
        with start_session() as guest:
            log = guest.log
            yield guest
    except BaseException as failure:
        if diagnostic := diagnostics(disks, before, label, log):
            failure.add_note(diagnostic)
        raise
    if diagnostic := diagnostics(disks, before, label, log):
        raise RuntimeError(diagnostic)
