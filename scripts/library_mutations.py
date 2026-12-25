"""Offline Ext2 library fixtures shared by both UEFI boot suites."""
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


def library_links(case):
    yield LIBRARY_CASES[case]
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
    path, target = LIBRARY_CASES[case]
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
    if case == "empty-library":
        commands.append("write /dev/null /lib/empty")
    for command in commands:
        run("debugfs", "-w", "-R", command, root, timeout=30)
    check_library_variant(root, case, original=original)


def check_library_variant(root, case, *, original=None):
    """Verify the rejection cause without rewriting any part of the fixture."""
    path, target = LIBRARY_CASES[case]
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
        saved = inode(root, SAVED_LIBM)
        require(saved[1] == "regular" and inode_size(saved[5]) > 0, f"invalid {SAVED_LIBM}")
        if original is not None:
            require(saved[0] == original[0], f"{case}: lost original libm")
        if case == "library-directory":
            require(inode(root, target)[1] == "directory", case)
