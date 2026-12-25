"""Read SZDEP001 deployment manifests from live initramfs archives."""
import struct
import tarfile
from typing import NamedTuple
import zlib

from test_kernel import require


MAIN_MANIFEST = "etc/szpontinstall.manifest"
CLI_MANIFEST = "szpontinstall/cli.manifest"
MANIFEST_HEADER = struct.Struct("<8sII")
MANIFEST_RECORD = struct.Struct("<IIHHHc256s104sx")  # install_deploy.c entry_t


class ManifestRecord(NamedTuple):
    size: int
    crc32: int
    mode: int
    uid: int
    gid: int
    kind: bytes
    path: bytes
    link: bytes


def read_manifest(live: tarfile.TarFile, name: str) -> list[ManifestRecord]:
    """Validate the entire member before returning records with unpadded byte strings."""
    try:
        member = live.getmember(name)
    except KeyError:
        raise RuntimeError(f"{name}: missing manifest") from None
    require(member.isfile(), f"{name}: expected a regular file")
    require(member.size >= MANIFEST_HEADER.size, f"{name}: truncated header")
    try:
        with live.extractfile(member) as stream:
            header = stream.read(MANIFEST_HEADER.size)
            require(len(header) == MANIFEST_HEADER.size, f"{name}: truncated header")
            magic, count, crc = MANIFEST_HEADER.unpack(header)
            require(magic == b"SZDEP001", f"{name}: invalid magic")
            require(1 <= count <= 32768, f"{name}: invalid record count: {count}")
            size = count * MANIFEST_RECORD.size
            require(member.size == MANIFEST_HEADER.size + size, f"{name}: manifest length mismatch")
            records = stream.read(size)
    except (tarfile.TarError, OSError, EOFError) as exc:
        raise RuntimeError(f"{name}: cannot read manifest: {exc}") from exc
    require(len(records) == size, f"{name}: truncated records")
    require(zlib.crc32(records) == crc, f"{name}: CRC32 mismatch")

    def string_field(raw: bytes, field: str, record: int) -> bytes:
        terminator = raw.find(b"\0")
        require(terminator >= 0, f"{name}: record {record} {field} is not NUL-terminated")
        require(not any(raw[terminator + 1:]),
                f"{name}: record {record} {field} has nonzero padding after NUL")
        return raw[:terminator]

    result = []
    for index, (length, checksum, mode, uid, gid, kind, path, link) in enumerate(
            MANIFEST_RECORD.iter_unpack(records), 1):
        # The trailing 'x' skips the reserved byte during unpacking.
        require(records[index * MANIFEST_RECORD.size - 1] == 0,
                f"{name}: record {index} reserved byte is nonzero")
        path = string_field(path, "path", index)
        link = string_field(link, "link", index)
        record = f"{name}: record {index}"
        require(kind in (b"d", b"f", b"l"), f"{record} kind {kind!r} is invalid")
        require(mode <= 0o7777, f"{record} mode {mode:#o} exceeds 0o7777")
        require(bool(link) == (kind == b"l"), f"{record} link {link!r} is invalid for kind {kind!r}")
        if kind != b"f":
            require(length == 0, f"{record} size {length} must be zero for kind {kind!r}")
            require(checksum == 0, f"{record} crc32 {checksum:#010x} must be zero for kind {kind!r}")
        if result and result[-1].path >= path:
            previous = result[-1].path
            if previous == path:
                raise RuntimeError(f"{name}: record {index} duplicate path {path!r}")
            raise RuntimeError(f"{name}: record {index} descending paths: {previous!r} > {path!r}")
        result.append(ManifestRecord(length, checksum, mode, uid, gid, kind, path, link))
    return result


def check_full_iso_manifests(live: tarfile.TarFile) -> tuple[dict[bytes, ManifestRecord], dict[bytes, ManifestRecord]]:
    """Return desktop and CLI indexes after checking the CLI subset record by record."""
    def index(name):
        return {entry.path: entry for entry in read_manifest(live, name)}

    desktop = index(MAIN_MANIFEST)
    cli = index(CLI_MANIFEST)
    for path, entry in cli.items():
        require(path in desktop, f"{MAIN_MANIFEST}: missing CLI path {path!r}")
        if desktop[path] != entry:
            fields = [field for field in ManifestRecord._fields
                      if getattr(desktop[path], field) != getattr(entry, field)]
            raise RuntimeError(f"{path!r}: desktop and CLI differ in {', '.join(fields)}")
    return desktop, cli
