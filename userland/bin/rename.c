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

/* A move can change the revision, but not the identity of the open file. */
static int moved(const char *old, const char *new, file_version_t source) {
    file_version_t now;
    if (RETRY(szpont_lversion(new, &now)) < 0 || !identical(now, source)) return 0;
    if (RETRY(szpont_lversion(old, &now)) < 0) return errno == ENOENT;
    return !identical(now, source);
}

static int durable_rename(const char *old, const char *new, int noreplace) {
    if (!*leaf(old) || !*leaf(new)) {
        fprintf(stderr, "rename --fsync: expected two file names\n");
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
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "rename: source is not a regular file\n");
        goto out;
    }
    if (RETRY(fversion(file, &source)) < 0) {
        perror("rename: source version");
        goto out;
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
    }
    if (RETRY(fsync(file)) < 0) {
        perror("rename: fsync source");
        goto out;
    }
    /* Never retry publication, even on EINTR. Cross-directory replacement
     * guards both files in the kernel but has no parent epoch argument. */
    int rc;
    if (same)
        rc = szpont_publish_sibling(old, new, &source, expected, &dstdir, epoch);
    else if (!expected)
        rc = szpont_publish_tree(old, new, &source, &dstdir, epoch);
    else {
        if (szpont_tree_epoch() != epoch) {
            fprintf(stderr, "rename: directory tree changed before publication\n");
            goto out;
        }
        rc = szpont_publish_file(old, new, 0, &source, expected);
    }

    if (rc < 0) {
        int error = errno;
        if (error == EXDEV) {
            perror("rename: cross-volume move (EXDEV)");
            goto out;
        }
        published = moved(old, new, source);
        errno = error;
        if (!published) {
            if (error == EAGAIN || error == EEXIST || error == ENOENT || error == ENOTDIR || error == ELOOP)
                perror("rename: conflict before publication");
            else
                perror("rename: publication failed or unconfirmed; check both paths before retrying");
            goto out;
        }
        perror("rename: error after publication");
    } else {
        published = 1;
        failed = 0;
    }
    /* Persist the new name first. Attempt both barriers even on failure. */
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
        fprintf(stderr, "rename: published, but durability unconfirmed; do not retry rename\n");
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
