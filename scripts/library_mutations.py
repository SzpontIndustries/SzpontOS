"""Offline Ext2 library fixtures shared by both UEFI boot suites."""
import re
import subprocess

from disk_test import inode, run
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


def mutate_library(root, case):
    path, target = LIBRARY_CASES[case]
    commands = [f"rm {path}", f"symlink {path} {target}"]
    if path == "/lib/libm.so":
        # The installer deploys a regular file. The host fixture already moved
        # it and put an absolute symlink in its place. Never add an extra hop.
        saved = "/lib/real-libm.so"
        original = inode(root, path)
        if original[1] == "regular":
            commands[:1] = [f"ln {path} {saved}", f"unlink {path}"]
        else:
            require(f'Fast link dest: "{saved}"' in original[5], case)
            original = inode(root, saved)
        require(original[1] == "regular" and re.search(r"\bSize:\s+[1-9]", original[5]), case)
    if case == "rescue-only-library":
        # Keep the host fixture's absolute link; only the rescue tar retains its target.
        commands = [f"rm {target}"]
    elif case == "library-cycle":
        commands.append("symlink /lib/cycle libc.so")
    elif case == "empty-library":
        commands.append("write /dev/null /lib/empty")
    elif case in ("library-16-links", "library-17-links"):
        # Count the directory link as well as the initial and step links.
        last = 13 if case == "library-16-links" else 14
        commands.append("symlink /alias /lib")
        commands.extend(f"symlink /lib/step{i} step{i+1}" for i in range(last))
        commands.append(f"symlink /lib/step{last} real-libm.so")
    for command in commands:
        run("debugfs", "-w", "-R", command, root, timeout=30)
        if command.startswith("symlink "):
            _, link, dest = command.split()
            info = inode(root, link)
            require(info[1] == "symlink" and re.search(rf"\bSize:\s+{len(dest)}\b", info[5]), command)
            if len(dest) < 60:
                require(f'Fast link dest: "{dest}"' in info[5], command)
    if case in ("missing-library", "rescue-only-library"):
        require(f'Fast link dest: "{target}"' in inode(root, path)[5], case)
        missing = target if target.startswith("/") else "/lib/" + target
        result = run("debugfs", "-R", f"stat {missing}", root, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        require(b"File not found" in result.stderr, case)
    elif case == "empty-library":
        empty = inode(root, "/lib/empty")
        require(empty[1] == "regular" and re.search(r"\bSize:\s+0\b", empty[5]), case)
    elif path == "/lib/libm.so":
        require(inode(root, saved)[:2] == original[:2], f"{case}: lost original libm")
        if case == "library-directory":
            require(inode(root, target)[1] == "directory", case)
