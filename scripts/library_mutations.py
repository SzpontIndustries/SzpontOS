"""Offline Ext2 library fixtures shared by both UEFI boot suites."""
import stat
import subprocess

from disk_test import inode, inode_size, run
from test_kernel import require


LIBRARY_CASES = {
    "library-16-links": ("/lib/libm.so", "../alias/step0"),
    "missing-library": ("/lib/libc.so", "absent/libc.so"),
    "library-cycle": ("/lib/libc.so", "cycle"),
    "library-escape": ("/lib/libm.so", "../../lib/real-libm.so"),
    "empty-library": ("/lib/libc.so", "empty"),
    "library-directory": ("/lib/libm.so", "/etc"),
    "library-17-links": ("/lib/libm.so", "../alias/step0"),
    "rescue-only-library": ("/lib/libm.so", "/lib/real-libm.so"),
    "long-library": ("/lib/libm.so", "/" * 256 + "lib/real-libm.so"),
}


SAVED_LIBM = "/lib/real-libm.so"
RUNTIME = "/lib/runtime"
RUNTIME_LIBM = RUNTIME + "/libm.so"
LIBRARY_METADATA_CASES = {
    f"library-{kind}-{fault}": (path, mode, uid, gid)
    for kind, path, base in (("dir", RUNTIME, 0o750), ("target", RUNTIME_LIBM, 0o640))
    for fault, mode, uid, gid in (("uid", base, 1000, 0), ("gid", base, 0, 1000),
                                  ("group-write", base | 0o020, 0, 0), ("other-write", base | 0o002, 0, 0))
}


def library_metadata(case):
    changed, mode, uid, gid = LIBRARY_METADATA_CASES[case]
    for path, kind, base in ((RUNTIME, "directory", 0o750), (RUNTIME_LIBM, "regular", 0o640)):
        yield path, kind, (mode, uid, gid) if path == changed else (base, 0, 0)


def library_entry(case):
    if case in LIBRARY_METADATA_CASES:
        return "/lib/libm.so", RUNTIME_LIBM
    return LIBRARY_CASES[case]


def library_links(case):
    yield library_entry(case)
    if case == "library-cycle":
        yield "/lib/cycle", "libc.so"
    elif case in ("library-16-links", "library-17-links"):
        # Count the directory link as well as the initial and step links.
        last = 13 if case == "library-16-links" else 14
        yield "/alias", "/lib"
        for i in range(last):
            yield f"/lib/step{i}", f"step{i+1}"
        yield f"/lib/step{last}", "real-libm.so"


def mutate_library(root, case):
    path, target = library_entry(case)
    commands = [f"rm {path}"]
    original = None
    if path == "/lib/libm.so":
        # The installer deploys a regular file. The host fixture already moved
        # it and put an absolute symlink in its place. Never add an extra hop.
        original = inode(root, path)
        if original[1] == "regular":
            commands = [f"ln {path} {SAVED_LIBM}", f"unlink {path}"]
        else:
            require(f'Fast link dest: "{SAVED_LIBM}"' in original[5], case)
            original = inode(root, SAVED_LIBM)
        require(original[1] == "regular" and inode_size(original[5]) > 0, case)
    if case == "rescue-only-library":
        # Keep the host fixture's absolute link; only the rescue tar retains its target.
        commands = [f"rm {target}"]
    else:
        commands.extend(f"symlink {link} {dest}" for link, dest in library_links(case))
    if case in LIBRARY_METADATA_CASES:
        commands.extend([f"mkdir {RUNTIME}", f"ln {SAVED_LIBM} {RUNTIME_LIBM}", f"unlink {SAVED_LIBM}"])
        for name, kind, (mode, uid, gid) in library_metadata(case):
            file_type = stat.S_IFDIR if kind == "directory" else stat.S_IFREG
            commands.extend([f"set_inode_field {name} mode 0{file_type | mode:o}",
                             f"set_inode_field {name} uid {uid}", f"set_inode_field {name} gid {gid}"])
    if case == "empty-library":
        commands.append("write /dev/null /lib/empty")
    for command in commands:
        run("debugfs", "-w", "-R", command, root, timeout=30)
    check_library_variant(root, case, original=original)


def check_library_variant(root, case, *, original=None):
    """Verify the rejection cause without rewriting any part of the fixture."""
    path, target = library_entry(case)
    for link, dest in library_links(case):
        info = inode(root, link)
        expected = f"expected symlink {link} -> {dest}"
        require(info[1] == "symlink" and inode_size(info[5]) == len(dest), expected)
        if len(dest) < 60:
            require(f'Fast link dest: "{dest}"' in info[5], expected)
    if case in ("missing-library", "rescue-only-library"):
        missing = target if target.startswith("/") else "/lib/" + target
        result = run("debugfs", "-R", f"stat {missing}", root, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        require(b"File not found" in result.stderr, f"expected missing {missing}")
    elif case == "empty-library":
        empty = inode(root, "/lib/empty")
        require(empty[1] == "regular" and inode_size(empty[5]) == 0, "expected empty /lib/empty")
    elif path == "/lib/libm.so":
        saved_path = SAVED_LIBM
        if case in LIBRARY_METADATA_CASES:
            saved_path = RUNTIME_LIBM
            for name, kind, metadata in library_metadata(case):
                require(inode(root, name)[1:5] == (kind, *metadata), f"{case}: metadata mismatch for {name}")
        saved = inode(root, saved_path)
        require(saved[1] == "regular" and inode_size(saved[5]) > 0, f"invalid {saved_path}")
        if original is not None:
            require(saved[0] == original[0], f"{case}: lost original libm")
        if case == "library-directory":
            require(inode(root, target)[1] == "directory", case)
