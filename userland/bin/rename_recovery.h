/* (C) Copyright by Szpont Industries. All rights reserved. */
#ifndef RENAME_RECOVERY_H
#define RENAME_RECOVERY_H

#include <dirent.h>
#include <limits.h>
#include <pwd.h>
#include <stddef.h>
#include <sys/file.h>

#define JOURNAL_DIR ".szpont-rename"
#define ID_LEN 32

/* Immutable V1 intent (native LP64). A missing target has a zero version.
 * The commit point is the namespace change itself, not a second log write. */
struct intent {
    unsigned magic, version, noreplace, directory;
    file_version_t self, srcdir, dstdir, source, target;
    char id[ID_LEN + 1], old[PATH_MAX], new[PATH_MAX];
    unsigned checksum;
};

struct journal {
    int fd;
    char path[PATH_MAX];
    file_version_t dir, record;
    struct intent op;
};

static unsigned checksum(const struct intent *op) {
    const unsigned char *bytes = (const unsigned char *)op;
    unsigned hash = 2166136261u;
    for (size_t i = 0; i < offsetof(struct intent, checksum); ++i)
        hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}

static int valid_id(const char *id) {
    return strlen(id) == ID_LEN && strspn(id, "0123456789abcdef") == ID_LEN;
}

static int absolute_name(char *out, const char *name) {
    char cwd[PATH_MAX];
    if (*name != '/' && !getcwd(cwd, sizeof(cwd))) return -1;
    int n = *name == '/' ? snprintf(out, PATH_MAX, "%s", name)
                         : snprintf(out, PATH_MAX, "%s/%s", !strcmp(cwd, "/") ? "" : cwd, name);
    if (n >= 0 && n < PATH_MAX) return 0;
    errno = ENAMETOOLONG;
    return -1;
}

static int journal_open(struct journal *j, int create) {
    /* Recovery must find the same journal even from a different session. */
    struct passwd *pw = getpwuid(geteuid());
    const char *home = pw ? pw->pw_dir : NULL;
    if (!home || *home != '/') { errno = EINVAL; return -1; }
    int n = snprintf(j->path, sizeof(j->path), "%s/" JOURNAL_DIR, home);
    if (n < 0 || n + ID_LEN + 7 >= PATH_MAX) { errno = ENAMETOOLONG; return -1; }
    int parent = RETRY(open(home, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (parent < 0) return -1;
    int fd = -1;
    if (create) {
        mode_t mask = umask(0077);
        int error = mkdirat(parent, JOURNAL_DIR, 0700) < 0 ? errno : 0;
        umask(mask);
        if (error && error != EEXIST) { errno = error; goto out; }
    }
    fd = RETRY(openat(parent, JOURNAL_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) goto out;
    struct stat st;
    if (fstat(fd, &st) < 0) goto fail;
    if (st.st_uid != geteuid() || (st.st_mode & 0777) != 0700) { errno = EACCES; goto fail; }
    /* Serialize abort, replay and publication, including the final unlink. */
    if (RETRY(flock(fd, LOCK_EX)) < 0 || RETRY(fversion(fd, &j->dir)) < 0 ||
        (create && RETRY(fsync(parent)) < 0)) goto fail;
    j->fd = fd;
    close(parent);
    return 0;
fail:
    { int error = errno; close(fd); errno = error; }
out:
    { int error = errno; close(parent); errno = error; }
    return -1;
}

static int record_io(int fd, struct intent *op, int writing) {
    char *p = (char *)op;
    size_t left = sizeof(*op);
    while (left) {
        ssize_t n = writing ? write(fd, p, left) : read(fd, p, left);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return -1;
        if (!n) { errno = EIO; return -1; }
        p += n;
        left -= n;
    }
    return 0;
}

static int record_path(struct journal *j, char *path, const char *suffix) {
    int n = snprintf(path, PATH_MAX, "%s/%s%s", j->path, j->op.id, suffix);
    if (n >= 0 && n < PATH_MAX) return 0;
    errno = ENAMETOOLONG;
    return -1;
}

/* Bind path-based publication and removal to the locked journal directory. */
static int journal_publish(struct journal *j, const char *from, const char *to) {
    unsigned long epoch = szpont_tree_epoch();
    file_version_t parent;
    if (RETRY(fversion(j->fd, &parent)) < 0) return -1;
    return szpont_publish_sibling(from, to, &j->record, NULL, &parent, epoch);
}

static int journal_save(struct journal *j) {
    struct intent *op = &j->op;
    unsigned char random[ID_LEN / 2];
    ssize_t count = RETRY(getrandom(random, sizeof(random), 0));
    if (count < 0) return -1;
    if (count != sizeof(random)) { errno = EIO; return -1; }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(random); ++i) {
        op->id[2 * i] = hex[random[i] >> 4];
        op->id[2 * i + 1] = hex[random[i] & 15];
    }
    char path[PATH_MAX], tmp[PATH_MAX];
    if (record_path(j, path, "") || record_path(j, tmp, ".tmp")) return -1;
    mode_t mask = umask(0077);
    int fd = openat(j->fd, leaf(tmp), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW, 0600);
    int error = errno;
    umask(mask);
    if (fd < 0) { errno = error; return -1; }
    op->magic = 0x524e414d;
    op->version = 1;
    int rc = RETRY(fversion(fd, &op->self));
    op->checksum = checksum(op);
    if (!rc) rc = record_io(fd, op, 1);
    if (!rc) rc = RETRY(fsync(fd));
    if (RETRY(fversion(fd, &j->record)) < 0) rc = -1;
    error = errno;
    if (close(fd) < 0 && !rc) { rc = -1; error = errno; }
    if (!rc) {
        rc = journal_publish(j, tmp, path);
        error = errno;
    }
    if (rc < 0) {
        if (j->record.filesystem) journal_publish(j, tmp, NULL);
        errno = error;
        return -1;
    }
    return 0;
}

static int journal_load(struct journal *j, const char *id) {
    struct intent *op = &j->op;
    int fd = RETRY(openat(j->fd, id, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (fd < 0) return -1;
    struct stat st;
    file_version_t before;
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
             !(st.st_mode & 077) && st.st_nlink == 1 && st.st_size == sizeof(*op) &&
             !fversion(fd, &before) && !record_io(fd, op, 0) && !fversion(fd, &j->record) &&
             unchanged(before, j->record) && identical(op->self, before);
    if (close(fd) < 0) return -1;
    if (!ok || op->magic != 0x524e414d || op->version != 1 || checksum(op) != op->checksum ||
        memcmp(id, op->id, sizeof(op->id)) || op->noreplace > 1 || op->directory > 1 ||
        (op->noreplace && op->target.filesystem) || !op->source.filesystem ||
        op->old[0] != '/' || op->new[0] != '/' || op->old[PATH_MAX-1] || op->new[PATH_MAX-1]) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static int journal_remove(struct journal *j) {
    char path[PATH_MAX];
    if (record_path(j, path, "") || journal_publish(j, path, NULL) < 0)
        return -1;
    return RETRY(fsync(j->fd));
}

static enum publication classify(const struct intent *op, file_version_t a, file_version_t b,
                                 unsigned long epoch) {
    if (!identical(a, op->srcdir) || !identical(b, op->dstdir)) return UNKNOWN;
    file_version_t from, to;
    int x = RETRY(szpont_lversion(op->old, &from)) < 0 ? errno : 0;
    int y = RETRY(szpont_lversion(op->new, &to)) < 0 ? errno : 0;
    if (epoch != szpont_tree_epoch()) return UNKNOWN;
    if (x == ENOENT && !y && identical(to, op->source)) {
        /* Ext2 updates '..' on a cross-parent directory move; tmpfs keeps
         * the original revision. Neither changes a moved regular file. */
        if (unchanged(to, op->source) || (op->directory && !identical(a, b) &&
            to.changes == op->source.changes + 1)) return PUBLISHED;
    }
    if (!x && unchanged(from, op->source) && unchanged(a, op->srcdir) && unchanged(b, op->dstdir) &&
        (op->target.filesystem ? !y && unchanged(to, op->target) : y == ENOENT)) return UNPUBLISHED;
    return UNKNOWN;
}

static enum publication observe(const struct intent *op, unsigned long epoch) {
    file_version_t a, b;
    int src = open_parent(op->old), dst = open_parent(op->new);
    enum publication state = UNKNOWN;
    if (src >= 0 && dst >= 0 && !RETRY(fversion(src, &a)) && !RETRY(fversion(dst, &b)))
        state = classify(op, a, b, epoch);
    if (src >= 0) close(src);
    if (dst >= 0) close(dst);
    return state;
}

static int journal_list(struct journal *j) {
    int fd = dup(j->fd);
    DIR *dir = fdopendir(fd);
    if (!dir) {
        perror("rename: list journal");
        if (fd >= 0) close(fd);
        return 1;
    }
    int failed = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) { perror("rename: read journal"); failed = 1; }
            break;
        }
        if (!valid_id(entry->d_name)) continue;
        if (journal_load(j, entry->d_name)) {
            fprintf(stderr, "rename: %s: invalid or unreadable record\n", entry->d_name);
            failed = 1;
            continue;
        }
        struct intent *op = &j->op;
        enum publication state = observe(op, szpont_tree_epoch());
        printf("%s\t%s\t%s\t%s -> %s\n", op->id, state == PUBLISHED ? "published-needs-fsync" :
               state == UNPUBLISHED ? "unpublished" : "conflict", op->noreplace ? "no-replace" : "replace",
               op->old, op->new);
    }
    return closedir(dir) < 0 || failed;
}
#endif
