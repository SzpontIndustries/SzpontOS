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

#include "rename_recovery.h"
#include "rename_batch.h"

static int durable_rename(struct journal *j, int resume) {
    struct intent *op = &j->op;
    const char *old = op->old, *new = op->new;
    int noreplace = op->noreplace;
    if (!*leaf(old) || !*leaf(new) || !strcmp(leaf(old), ".") || !strcmp(leaf(old), "..") ||
        !strcmp(leaf(new), ".") || !strcmp(leaf(new), "..")) {
        fprintf(stderr, "rename --fsync: expected two entry names\n");
        return 2;
    }

    /* Keep one snapshot across lookup, source writeback and publication. */
    unsigned long epoch = szpont_tree_epoch();
    int failed = 1, published = 0, file = -1, logged = resume;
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
    int directory = op->directory;
    if (identical(srcdir, j->dir) || identical(dstdir, j->dir)) {
        fprintf(stderr, "rename: cannot move entries in the recovery journal\n");
        goto out;
    }
    if (resume) {
        enum publication state = classify(op, srcdir, dstdir, epoch);
        if (state == UNKNOWN) {
            fprintf(stderr, "rename: %s: recovery conflict; check both paths\n", op->id);
            goto out;
        }
        if (state == PUBLISHED) {
            if (directory && !same) {
                file = RETRY(openat(dst, leaf(new), O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
                if (file < 0 || RETRY(fversion(file, &source)) < 0 ||
                    !identical(source, op->source) || epoch != szpont_tree_epoch()) {
                    fprintf(stderr, "rename: cannot verify moved directory\n");
                    goto out;
                }
            }
            failed = 0;
            goto sync_parents;
        }
    }
    file = RETRY(openat(src, leaf(old), O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (file < 0) {
        perror("rename: open source");
        goto out;
    }
    if (RETRY(fstat(file, &st)) < 0) {
        perror("rename: stat source");
        goto out;
    }
    directory = S_ISDIR(st.st_mode);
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
        if (!error) error = check_ancestors(j->fd, j->dir, source, srcdir);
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
        if (identical(target, j->dir)) {
            fprintf(stderr, "rename: cannot replace the recovery journal\n");
            goto out;
        }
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
    if (expected && identical(source, target)) {
        /* POSIX rename of two names for one object is a successful no-op. */
        failed = 0;
        goto sync_parents;
    }
    if (!resume) {
        op->srcdir = srcdir;
        op->dstdir = dstdir;
        op->source = source;
        if (expected) op->target = target;
        op->directory = directory;
        if (journal_save(j)) {
            perror("rename: persist recovery record");
            goto out;
        }
        logged = 1;
    }
    /* Also required on resume if the original process died between the
     * record's atomic publication and its directory barrier. */
    if (RETRY(fsync(j->fd)) < 0) {
        perror("rename: fsync recovery journal");
        goto out;
    }
    /* Creating the log advances the global epoch. Rebind both path parents
     * and the exact intent before using a fresh publication token. */
    epoch = szpont_tree_epoch();
    file_version_t record;
    char path[PATH_MAX];
    int ready = unchanged(srcdir, op->srcdir) && unchanged(dstdir, op->dstdir) &&
                unchanged(source, op->source) &&
                (expected ? unchanged(target, op->target) : !op->target.filesystem) &&
                directory == (int)op->directory && !record_path(j, path, "") &&
                !szpont_lversion(path, &record) && unchanged(record, j->record) &&
                observe(op, epoch) == UNPUBLISHED;
    if (!ready) {
        fprintf(stderr, "rename: conflict before publication\n");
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
        enum publication state = observe(op, szpont_tree_epoch());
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
sync_parents:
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
    if (logged && !failed && observe(op, szpont_tree_epoch()) != PUBLISHED) {
        fprintf(stderr, "rename: conflict after publication; check both paths\n");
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
    if (logged && !failed && journal_remove(j)) {
        perror("rename: finish recovery record");
        failed = 1;
    } else if (logged && failed) {
        fprintf(stderr, "rename: pending %s; use --resume %s or --abort %s\n", op->id, op->id, op->id);
    }
    return failed;
}

static int recovery(const char *action, const char *id, const char *old, const char *new, int noreplace) {
    struct journal j = {0};
    if (id && !valid_id(id)) {
        fprintf(stderr, "rename: invalid recovery ID\n");
        return 2;
    }
    if (old && (absolute_name(j.op.old, old) || absolute_name(j.op.new, new))) {
        perror("rename: absolute path");
        return 1;
    }
    if (journal_open(&j, old != NULL)) {
        if (!old && !id && errno == ENOENT) return 0;
        perror("rename: open recovery journal");
        return 1;
    }
    int rc = 1;
    if (old) {
        j.op.noreplace = noreplace;
        rc = durable_rename(&j, 0);
    } else if (!id) rc = journal_list(&j);
    else if (journal_load(&j, id)) perror("rename: read recovery record");
    else if (j.op.version == 2) rc = batch_run(&j, !strcmp(action, "--abort"));
    else if (!strcmp(action, "--abort")) {
        /* Forget only this exact intent, never undo a namespace change. */
        if (journal_remove(&j)) perror("rename: abort recovery");
        else rc = 0;
    } else rc = durable_rename(&j, 1);
    if (close(j.fd) < 0) { perror("rename: close journal"); return 1; }
    return rc;
}

int main(int argc, char **argv) {
    int durable = 0, noreplace = 0, dry = 0, i = 1;
    const char *pairs = NULL;
    for (; i < argc; ++i) {
        if (!strcmp(argv[i], "--list-pending") || !strcmp(argv[i], "--resume") || !strcmp(argv[i], "--abort")) {
            int list = !strcmp(argv[i], "--list-pending");
            if (pairs || dry || noreplace || argc - i != (list ? 1 : 2)) goto usage;
            return recovery(argv[i], list ? NULL : argv[i + 1], NULL, NULL, 0);
        }
        if (!strcmp(argv[i], "--fsync")) durable = 1;
        else if (!strcmp(argv[i], "--dry-run")) dry = 1;
        else if (!strncmp(argv[i], "--pairs0-from=", 14)) {
            if (pairs || !argv[i][14]) goto usage;
            pairs = argv[i] + 14;
        }
        else if (!strcmp(argv[i], "--no-replace") || !strcmp(argv[i], "--noreplace") || !strcmp(argv[i], "-n"))
            noreplace = 1;
        else if (!strcmp(argv[i], "--")) { ++i; break; }
        else break;
    }
    if (pairs && argc == i) return batch_start(pairs, dry);
    if (pairs || dry || argc - i != 2) {
usage:
        fprintf(stderr, "usage: rename [--fsync] [-n|--no-replace] [--] OLD NEW\n"
                        "       rename [--dry-run] --pairs0-from=FILE  (OLD NUL NEW NUL, '-' for stdin)\n"
                        "       rename --list-pending | --resume ID | --abort ID\n");
        return 2;
    }
    if (durable) return recovery(NULL, NULL, argv[i], argv[i + 1], noreplace);
    if ((noreplace ? renameat2(argv[i], argv[i + 1], RENAME_NOREPLACE) : rename(argv[i], argv[i + 1])) != 0) {
        perror("rename");
        return 1;
    }
    return 0;
}
