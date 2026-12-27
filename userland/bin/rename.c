/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define RETRY(call) ({ int rc_; do { rc_ = (call); } while (rc_ < 0 && errno == EINTR); rc_; })

static int identical(file_version_t a, file_version_t b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

static int unchanged(file_version_t a, file_version_t b) {
    return identical(a, b) && a.changes == b.changes;
}

static const char *leaf(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int open_parent(const char *path) {
    size_t prefix = leaf(path) - path;
    if (prefix <= 1) return RETRY(open(prefix ? "/" : ".", O_RDONLY | O_DIRECTORY));
    char *parent = strndup(path, prefix - 1);
    if (!parent) return -1;
    int fd = RETRY(open(parent, O_RDONLY | O_DIRECTORY));
    int error = errno;
    free(parent);
    errno = error;
    return fd;
}

/* Walk resolved parents rather than comparing path prefixes (aliases, '..'). */
static int check_ancestors(int dst, file_version_t dir, file_version_t source, file_version_t srcdir) {
    int fd = dst, error = 0;
    while (dir.filesystem == source.filesystem && !identical(dir, srcdir)) {
        if (identical(dir, source)) {
            error = EINVAL;
            break;
        }
        int up = RETRY(openat(fd, "..", O_PATH | O_DIRECTORY));
        if (up < 0) {
            error = errno;
            break;
        }
        if (fd != dst) close(fd);
        fd = up;
        file_version_t child = dir;
        if (RETRY(fversion(fd, &dir)) < 0) {
            error = errno;
            break;
        }
        if (identical(child, dir)) break;
    }
    if (fd != dst) close(fd);
    return error;
}

static int check_snapshot(int src, int dst, file_version_t srcdir, file_version_t dstdir,
                          const char *old, const char *new, file_version_t source,
                          const file_version_t *target, unsigned long epoch) {
    file_version_t a, b, from, to;
    if (RETRY(fversion(src, &a)) < 0 || RETRY(fversion(dst, &b)) < 0 ||
        RETRY(szpont_lversion(old, &from)) < 0) return errno;
    if (!unchanged(a, srcdir) || !unchanged(b, dstdir) || !unchanged(from, source)) return EAGAIN;
    if (RETRY(szpont_lversion(new, &to)) < 0) {
        if (target || errno != ENOENT) return errno;
    } else if (!target) return EEXIST;
    else if (!unchanged(to, *target)) return EAGAIN;
    return szpont_tree_epoch() == epoch ? 0 : EAGAIN;
}

enum publication { UNKNOWN, UNPUBLISHED, PUBLISHED };

/* A move can change the revision, but not the identity of the open object. */
static enum publication reconcile(const char *old, const char *new, file_version_t source) {
    unsigned long epoch = szpont_tree_epoch();
    file_version_t from, to;
    int a = RETRY(szpont_lversion(old, &from)) < 0 ? errno : 0;
    int b = RETRY(szpont_lversion(new, &to)) < 0 ? errno : 0;
    if ((a && a != ENOENT) || (b && b != ENOENT) || epoch != szpont_tree_epoch()) return UNKNOWN;
    int at_old = !a && identical(from, source);
    int at_new = !b && identical(to, source);
    if (at_old == at_new) return UNKNOWN;
    return at_new ? PUBLISHED : UNPUBLISHED;
}

static int durable_rename(const char *old, const char *new, int noreplace) {
    if (!*leaf(old) || !*leaf(new) || !strcmp(leaf(old), ".") || !strcmp(leaf(old), "..") ||
        !strcmp(leaf(new), ".") || !strcmp(leaf(new), "..")) {
        fprintf(stderr, "rename --fsync: expected two entry names\n");
        return 2;
    }

    /* Keep one snapshot across lookup, source writeback and publication. */
    unsigned long epoch = szpont_tree_epoch();
    int failed = 1, published = 0, file = -1;
    file_version_t srcdir, dstdir, source, target;
    const file_version_t *expected = &target;
    struct stat st;
    int src = open_parent(old);
    if (src < 0) {
        perror("rename: open source directory");
        return 1;
    }
    int dst = open_parent(new);
    if (dst < 0) {
        perror("rename: open target directory");
        goto out;
    }
    if (RETRY(fversion(src, &srcdir)) < 0 || RETRY(fversion(dst, &dstdir)) < 0) {
        perror("rename: directory version");
        goto out;
    }
    if (srcdir.filesystem != dstdir.filesystem) {
        errno = EXDEV;
        perror("rename: cross-volume move (EXDEV)");
        goto out;
    }
    int same = identical(srcdir, dstdir);
    file = RETRY(openat(src, leaf(old), O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (file < 0) {
        perror("rename: open source");
        goto out;
    }
    if (RETRY(fstat(file, &st)) < 0) {
        perror("rename: stat source");
        goto out;
    }
    int directory = S_ISDIR(st.st_mode);
    if (!directory && !S_ISREG(st.st_mode)) {
        fprintf(stderr, "rename: expected a regular file or directory\n");
        goto out;
    }
    if (RETRY(fversion(file, &source)) < 0) {
        perror("rename: source version");
        goto out;
    }
    if (source.filesystem != srcdir.filesystem) {
        errno = EXDEV;
        perror("rename: cross-volume move (EXDEV)");
        goto out;
    }
    if (directory) {
        int error = check_ancestors(dst, dstdir, source, srcdir);
        if (error) {
            errno = error;
            perror(error == EINVAL ? "rename: cannot move a directory into itself" : "rename: check ancestors");
            goto out;
        }
    }
    if (RETRY(szpont_lversion(new, &target)) < 0) {
        if (errno != ENOENT) {
            perror("rename: target version");
            goto out;
        }
        expected = NULL;
    } else if (noreplace) {
        errno = EEXIST;
        perror("rename: target exists");
        goto out;
    } else {
        if (target.filesystem != dstdir.filesystem) {
            errno = EXDEV;
            perror("rename: cross-volume move (EXDEV)");
            goto out;
        }
        if (RETRY(lstat(new, &st)) < 0) {
            perror("rename: stat target");
            goto out;
        }
        if (directory ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) {
            fprintf(stderr, "rename: incompatible target type\n");
            goto out;
        }
    }
    if (RETRY(fsync(file)) < 0) {
        perror("rename: fsync source");
        goto out;
    }
    int conflict = check_snapshot(src, dst, srcdir, dstdir, old, new, source, expected, epoch);
    if (conflict) {
        errno = conflict;
        perror("rename: conflict before publication");
        goto out;
    }
    /* Never retry publication, even on EINTR. Tree publication is exclusively
     * no-replace; only renameat2 supports replacing an empty directory. */
    int rc;
    if (directory && expected)
        rc = renameat2(old, new, 0);
    else if (same && !directory)
        rc = szpont_publish_sibling(old, new, &source, expected, &dstdir, epoch);
    else if (!expected)
        rc = szpont_publish_tree(old, new, &source, &dstdir, epoch);
    else
        rc = szpont_publish_file(old, new, 0, &source, expected);

    if (rc < 0) {
        int error = errno;
        if (error == EXDEV) {
            perror("rename: cross-volume move (EXDEV)");
            goto out;
        }
        enum publication state = reconcile(old, new, source);
        errno = error;
        if (state != PUBLISHED) {
            if (state == UNPUBLISHED)
                perror("rename: not published; source still at original name");
            else
                perror("rename: publication unconfirmed; check both paths before retrying");
            goto out;
        }
        perror("rename: error after publication");
    } else failed = 0;
    published = 1;
    /* A cross-parent move also rewrites '..'. Attempt every barrier even
     * after a writeback error, without ever replaying the rename. */
    if (directory && !same && RETRY(fsync(file)) < 0) {
        perror("rename: fsync moved directory");
        failed = 1;
    }
    if (RETRY(fsync(dst)) < 0) {
        perror("rename: fsync directory (target)");
        failed = 1;
    }
    if (!same && RETRY(fsync(src)) < 0) {
        perror("rename: fsync directory (source)");
        failed = 1;
    }

out:
    /* close consumes the descriptor even when it reports an error. */
    if (file >= 0 && close(file) < 0) {
        perror("rename: close source");
        failed = 1;
    }
    if (dst >= 0 && close(dst) < 0) {
        perror("rename: close target directory");
        failed = 1;
    }
    if (close(src) < 0) {
        perror("rename: close source directory");
        failed = 1;
    }
    if (published && failed)
        fprintf(stderr, "rename: published, but durability unconfirmed; retry fsync, not rename\n");
    return failed;
}

int main(int argc, char **argv) {
    int durable = 0, noreplace = 0, i = 1;
    for (; i < argc; ++i) {
        if (!strcmp(argv[i], "--fsync")) durable = 1;
        else if (!strcmp(argv[i], "--no-replace") || !strcmp(argv[i], "--noreplace") || !strcmp(argv[i], "-n"))
            noreplace = 1;
        else if (!strcmp(argv[i], "--")) { ++i; break; }
        else break;
    }
    if (argc - i != 2) {
        fprintf(stderr, "usage: rename [--fsync] [-n|--no-replace] [--] OLD NEW\n");
        return 2;
    }
    if (durable) return durable_rename(argv[i], argv[i + 1], noreplace);
    if ((noreplace ? renameat2(argv[i], argv[i + 1], RENAME_NOREPLACE) : rename(argv[i], argv[i + 1])) != 0) {
        perror("rename");
        return 1;
    }
    return 0;
}
