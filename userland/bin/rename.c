/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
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

/* V2 appends a bounded manifest to the V1 header. Paths are packed in
 * OLD, NEW order; step numbers refer to the deterministic V2 schedule. */
#define BATCH_LIMIT 64
/* V3 keeps the V2 layout and schedule. The old rollback bit becomes a
 * phase. The inverse plan is exactly step[done-1..0] with endpoints swapped,
 * including the original cycle-breaking names derived from the record ID. */
enum batch_phase { FORWARD, ROLLBACK, READY, UNDOING, UNDONE, RESTORING };
struct batch_data {
    unsigned count, done, phase, used;
    struct pair_version { file_version_t source, srcdir, dstdir; } pair[BATCH_LIMIT];
    char names[65536];
};

static struct batch_data batch;

static int finished(void) {
    return batch.phase == READY || batch.phase == UNDONE;
}

static int reversing(void) {
    return batch.phase == ROLLBACK || batch.phase == UNDOING;
}

static unsigned hash_bytes(unsigned hash, const void *data, size_t len) {
    const unsigned char *bytes = data;
    for (size_t i = 0; i < len; ++i)
        hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}

static unsigned checksum(const struct intent *op, size_t extra) {
    unsigned hash = hash_bytes(2166136261u, op, offsetof(struct intent, checksum));
    return hash_bytes(hash, &batch, extra);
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

/* V4 reuses two otherwise unused batch header fields: old is the absolute
 * project root, srcdir its identity. The packed manifest stays relative. */
#define PROJECT_VERSION 4
static int base_fd = -1;
static size_t base_prefix;
static char expanded[2 * BATCH_LIMIT][PATH_MAX];

static void base_close(void) {
    if (base_fd >= 0) close(base_fd);
    base_fd = -1;
    base_prefix = 0;
}

/* Open one component at a time: O_NOFOLLOW alone protects only the leaf. */
static int walk_directory(int start, const char *path, size_t len) {
    int fd = start < 0 ? RETRY(open("/", O_RDONLY | O_DIRECTORY)) : RETRY(dup(start));
    while (fd >= 0 && len) {
        const char *slash = memchr(path, '/', len);
        size_t n = slash ? (size_t)(slash - path) : len;
        char name[NAME_MAX + 1];
        if (!n || n > NAME_MAX || (n == 2 && !memcmp(path, "..", 2))) {
            close(fd);
            errno = n > NAME_MAX ? ENAMETOOLONG : EINVAL;
            return -1;
        }
        memcpy(name, path, n);
        name[n] = 0;
        struct stat st;
        int next = -1;
        if (!RETRY(fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW))) {
            if (!S_ISDIR(st.st_mode)) errno = ENOTDIR;
            else next = RETRY(openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
        }
        int error = errno;
        close(fd);
        if (next < 0) { errno = error; return -1; }
        fd = next;
        size_t consumed = n + !!slash;
        path += consumed;
        len -= consumed;
    }
    return fd;
}

/* Bind the absolute spelling used by the epoch-guarded publication calls
 * to the same directory as descriptor-relative lookups. Directory changes
 * are expected during a batch; only filesystem, inode and generation persist. */
static int base_check(struct intent *op, int create) {
    if (op->version != PROJECT_VERSION) return 0;
    int fd = walk_directory(-1, op->old + 1, strlen(op->old) - 1);
    if (fd < 0) return -1;
    file_version_t named;
    if (RETRY(fversion(fd, &named)) < 0) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    if (create) op->srcdir = named;
    if (!identical(named, op->srcdir)) {
        close(fd);
        errno = EAGAIN;
        return -1;
    }
    if (base_fd < 0) base_fd = fd;
    else close(fd);
    base_prefix = strlen(op->old) + (op->old[1] != 0);
    return 0;
}

static int base_start(struct intent *op, const char *base) {
    if (absolute_name(op->old, base)) return -1;
    /* Normalize redundant separators and '.' in the option only. */
    char *out = op->old + 1;
    for (const char *p = op->old + 1; *p;) {
        if (*p == '/') { ++p; continue; }
        size_t n = strcspn(p, "/");
        if (n != 1 || *p != '.') {
            if (out != op->old + 1) *out++ = '/';
            memmove(out, p, n);
            out += n;
        }
        p += n;
    }
    *out = 0;
    op->version = PROJECT_VERSION;
    return base_check(op, 1);
}

static int project_name(const struct intent *op, unsigned index, const char *name) {
    for (const char *p = name;;) {
        size_t n = strcspn(p, "/");
        if (!n || n > NAME_MAX || (n == 1 && *p == '.') || (n == 2 && !memcmp(p, "..", 2))) {
            errno = n > NAME_MAX ? ENAMETOOLONG : EINVAL;
            return -1;
        }
        if (!p[n]) break;
        p += n + 1;
    }
    int len = snprintf(expanded[index], PATH_MAX, "%s/%s", op->old[1] ? op->old : "", name);
    if (len < 0 || len >= PATH_MAX) { errno = ENAMETOOLONG; return -1; }
    return 0;
}

static int batch_parent(const char *path) {
    if (base_fd < 0) return open_parent(path);
    const char *relative = path + base_prefix;
    return walk_directory(base_fd, relative, leaf(relative) - relative);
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

static int record_io(int fd, void *data, size_t left, int writing) {
    char *p = data;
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
static int journal_publish(struct journal *j, const char *from, const char *to,
                           const file_version_t *expected) {
    unsigned long epoch = szpont_tree_epoch();
    file_version_t parent;
    if (RETRY(fversion(j->fd, &parent)) < 0) return -1;
    return szpont_publish_sibling(from, to, &j->record, expected, &parent, epoch);
}

static int random_id(char *id) {
    unsigned char random[ID_LEN / 2];
    ssize_t count = RETRY(getrandom(random, sizeof(random), 0));
    if (count < 0) return -1;
    if (count != sizeof(random)) { errno = EIO; return -1; }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(random); ++i) {
        id[2 * i] = hex[random[i] >> 4];
        id[2 * i + 1] = hex[random[i] & 15];
    }
    id[ID_LEN] = 0;
    return 0;
}

static int journal_write(struct journal *j, size_t extra, int replace) {
    struct intent *op = &j->op;
    char path[PATH_MAX], tmp[PATH_MAX], token[ID_LEN + 1];
    if (record_path(j, path, "") || record_path(j, tmp, ".tmp")) return -1;
    /* A crash before publication must not block the next checkpoint. */
    if (replace) {
        if (random_id(token)) return -1;
        memcpy(strrchr(tmp, '/') + 1, token, ID_LEN);
    }
    mode_t mask = umask(0077);
    int fd = openat(j->fd, leaf(tmp), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW, 0600);
    int error = errno;
    umask(mask);
    if (fd < 0) { errno = error; return -1; }
    op->magic = 0x524e414d;
    if (op->version != PROJECT_VERSION) op->version = extra ? 3 : 1;
    int rc = RETRY(fversion(fd, &op->self));
    op->checksum = checksum(op, extra);
    if (!rc) rc = record_io(fd, op, sizeof(*op), 1);
    if (!rc && extra) rc = record_io(fd, &batch, extra, 1);
    if (!rc) rc = RETRY(fsync(fd));
    file_version_t previous = j->record;
    j->record = (file_version_t){0};
    if (RETRY(fversion(fd, &j->record)) < 0) rc = -1;
    error = errno;
    if (close(fd) < 0 && !rc) { rc = -1; error = errno; }
    if (!rc) {
        rc = journal_publish(j, tmp, path, replace ? &previous : NULL);
        error = errno;
    }
    if (rc < 0) {
        if (j->record.filesystem) journal_publish(j, tmp, NULL, NULL);
        errno = error;
        return -1;
    }
    return 0;
}

static int journal_save(struct journal *j) {
    if (random_id(j->op.id)) return -1;
    return journal_write(j, 0, 0);
}

static int batch_schedule(struct journal *j);
static int batch_names(struct journal *j);
static int project_conflicts(void);
static void batch_list(struct journal *j);

static int journal_load(struct journal *j, const char *id) {
    base_close();
    struct intent *op = &j->op;
    int fd = RETRY(openat(j->fd, id, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (fd < 0) return -1;
    struct stat st = {0};
    file_version_t before;
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
             !(st.st_mode & 077) && st.st_nlink == 1 && st.st_size >= (off_t)sizeof(*op) &&
             st.st_size <= (off_t)(sizeof(*op) + sizeof(batch));
    size_t extra = ok ? st.st_size - sizeof(*op) : 0;
    ok = ok && !fversion(fd, &before) && !record_io(fd, op, sizeof(*op), 0) &&
              !record_io(fd, &batch, extra, 0) && !fversion(fd, &j->record) &&
              unchanged(before, j->record) && identical(op->self, before);
    if (close(fd) < 0) return -1;
    if (!ok || op->magic != 0x524e414d || checksum(op, extra) != op->checksum ||
        memcmp(id, op->id, sizeof(op->id))) { errno = EINVAL; return -1; }
    if ((op->version == PROJECT_VERSION || op->version == 3 || (op->version == 2 && batch.phase <= ROLLBACK)) &&
        extra > offsetof(struct batch_data, names) &&
        batch.used == extra - offsetof(struct batch_data, names)) {
        if (batch_names(j) || (op->version == PROJECT_VERSION && project_conflicts())) return -1;
        return batch_schedule(j);
    }
    if (extra || op->version != 1 || op->noreplace > 1 || op->directory > 1 ||
        (op->noreplace && op->target.filesystem) || !op->source.filesystem ||
        op->old[0] != '/' || op->new[0] != '/' || op->old[PATH_MAX-1] || op->new[PATH_MAX-1]) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static int journal_remove(struct journal *j) {
    char path[PATH_MAX];
    if (record_path(j, path, "") || journal_publish(j, path, NULL, NULL) < 0)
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

static int journal_list(struct journal *j, int history) {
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
        if (op->version != 1) {
            if (history ? batch.phase >= READY : !finished()) batch_list(j);
            continue;
        }
        if (history) continue;
        enum publication state = observe(op, szpont_tree_epoch());
        printf("%s\t%s\t%s\t%s -> %s\n", op->id, state == PUBLISHED ? "published-needs-fsync" :
               state == UNPUBLISHED ? "unpublished" : "conflict", op->noreplace ? "no-replace" : "replace",
               op->old, op->new);
    }
    return closedir(dir) < 0 || fflush(stdout) < 0 || ferror(stdout) || failed;
}

/* Slots are directory identity + basename, not just path strings. The first
 * count slots are also the original owners (indices into batch.pair). */
struct slot {
    const char *path;
    file_version_t parent;
};
struct move { unsigned from, to, owner; };
static struct {
    const char *names[2 * BATCH_LIMIT];
    unsigned slots, steps, cycles, target[BATCH_LIMIT];
    struct slot slot[2 * BATCH_LIMIT];
    struct move step[2 * BATCH_LIMIT];
    char temporary[BATCH_LIMIT / 2][PATH_MAX];
} plan;

static int parent_version(const char *path, file_version_t *v, int sync) {
    int fd = batch_parent(path);
    if (fd < 0) return -1;
    int rc = RETRY(fversion(fd, v));
    if (!rc && sync) rc = RETRY(fsync(fd));
    int error = errno;
    if (close(fd) < 0 && !rc) return -1;
    errno = error;
    return rc;
}

static int batch_read(int fd) {
    char buf[4096], name[PATH_MAX], path[PATH_MAX];
    unsigned len = 0, records = 0;
    for (;;) {
        ssize_t n = RETRY(read(fd, buf, sizeof(buf)));
        if (n < 0) return -1;
        if (!n) break;
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i]) {
                if (len == sizeof(name) - 1) { errno = ENAMETOOLONG; return -1; }
                name[len++] = buf[i];
                continue;
            }
            if (!len) { errno = EINVAL; return -1; }
            name[len] = 0;
            len = 0;
            if (base_fd < 0 && absolute_name(path, name)) return -1;
            const char *stored = base_fd < 0 ? path : name;
            size_t size = strlen(stored) + 1;
            if (records >= 2 * BATCH_LIMIT || size > sizeof(batch.names) - batch.used) {
                errno = E2BIG;
                return -1;
            }
            memcpy(batch.names + batch.used, stored, size);
            batch.used += size;
            ++records;
        }
    }
    if (len || !records || records % 2) { errno = EINVAL; return -1; }
    batch.count = records / 2;
    return 0;
}

static int batch_names(struct journal *j) {
    const char *p = batch.names, *end = p + batch.used;
    int project = j->op.version == PROJECT_VERSION;
    errno = EINVAL;
    if (!batch.count || batch.count > BATCH_LIMIT || batch.phase > RESTORING) return -1;
    if (project && (j->op.old[0] != '/' || j->op.old[PATH_MAX-1] || !j->op.srcdir.filesystem ||
                    (j->op.old[1] && !*leaf(j->op.old)))) return -1;
    for (unsigned i = 0; i < 2 * batch.count; ++i) {
        const char *zero = memchr(p, 0, end - p);
        if (!zero || zero - p >= PATH_MAX) return -1;
        if (project) {
            if (project_name(&j->op, i, p)) return -1;
            plan.names[i] = expanded[i];
        } else {
            if (*p != '/' || !*leaf(p) || strlen(leaf(p)) > NAME_MAX ||
                !strcmp(leaf(p), ".") || !strcmp(leaf(p), "..")) return -1;
            plan.names[i] = p;
        }
        p = zero + 1;
    }
    return p == end ? 0 : -1;
}

static int project_conflicts(void) {
    for (unsigned i = 0; i < 2 * batch.count; ++i) {
        const char *a = plan.names[i];
        size_t len = strlen(a);
        for (unsigned k = 0; k < 2 * batch.count; ++k) {
            const char *b = plan.names[k];
            if (i == k || strncmp(a, b, len)) continue;
            if (b[len] == '/') {
                fprintf(stderr, "rename: directory/descendant conflict in pairs %u and %u\n", i/2+1, k/2+1);
                return -1;
            }
            if (!b[len] && ((i % 2 == k % 2) || i/2 == k/2)) {
                fprintf(stderr, "rename: duplicate or unchanged name in pairs %u and %u\n", i/2+1, k/2+1);
                return -1;
            }
        }
    }
    return 0;
}

static int batch_sources(int dry, unsigned *pair) {
    for (unsigned i = 0; i < batch.count; ++i) {
        *pair = i + 1;
        const char *path = plan.names[2*i], *new = plan.names[2*i+1];
        struct pair_version *v = &batch.pair[i];
        if (parent_version(new, &v->dstdir, 0)) return -1;
        struct stat st;
        int parent = batch_parent(path);
        if (parent < 0) return -1;
        int fd = -1;
        if (!RETRY(fversion(parent, &v->srcdir))) {
            if (v->srcdir.filesystem != v->dstdir.filesystem) errno = EXDEV;
            else if (!RETRY(fstatat(parent, leaf(path), &st, AT_SYMLINK_NOFOLLOW))) {
                if (!S_ISREG(st.st_mode) || st.st_nlink != 1) errno = EINVAL;
                else fd = RETRY(openat(parent, leaf(path), O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
            }
        }
        int saved = errno;
        close(parent);
        if (fd < 0) { errno = saved; return -1; }
        /* Moving a directory could invalidate later operands or the journal.
         * Restrict batches to documents with a single, unambiguous name. */
        int rc = RETRY(fstat(fd, &st));
        if (!rc && (!S_ISREG(st.st_mode) || st.st_nlink != 1)) { errno = EINVAL; rc = -1; }
        if (!rc) rc = RETRY(fversion(fd, &v->source));
        if (!rc && !dry) rc = RETRY(fsync(fd));
        int error = errno;
        if (close(fd) < 0 && !rc) return -1;
        if (rc) { errno = error; return -1; }
    }
    return 0;
}

static unsigned find_slot(const char *path, file_version_t parent) {
    for (unsigned i = 0; i < plan.slots; ++i)
        if (identical(plan.slot[i].parent, parent) && !strcmp(leaf(plan.slot[i].path), leaf(path)))
            return i;
    return plan.slots;
}

/* Rebuild the same sequence on load without consulting a partially moved
 * namespace. Unique destinations leave only disjoint paths and cycles. */
static int batch_schedule(struct journal *j) {
    unsigned n = batch.count;
    const char **names = plan.names;
    unsigned current[BATCH_LIMIT];
    int occupied[2 * BATCH_LIMIT] = {0};
    plan.slots = plan.steps = plan.cycles = 0;
    errno = EINVAL;
    for (unsigned i = 0; i < n; ++i) {
        struct pair_version v = batch.pair[i];
        if (!v.source.filesystem || v.source.filesystem != v.srcdir.filesystem ||
            v.srcdir.filesystem != v.dstdir.filesystem || identical(v.srcdir, j->dir) ||
            identical(v.dstdir, j->dir) || find_slot(names[2*i], v.srcdir) != plan.slots) return -1;
        for (unsigned k = 0; k < i; ++k)
            if (identical(v.source, batch.pair[k].source)) return -1;
        plan.slot[plan.slots++] = (struct slot){names[2*i], v.srcdir};
        current[i] = i;
        occupied[i] = 1;
    }
    for (unsigned i = 0; i < n; ++i) {
        const char *path = names[2*i+1];
        file_version_t parent = batch.pair[i].dstdir;
        unsigned t = find_slot(path, parent);
        if (t == plan.slots) plan.slot[plan.slots++] = (struct slot){path, parent};
        /* Don't silently substitute another spelling whose parent could
         * resolve differently on replay. */
        else if (strcmp(plan.slot[t].path, path) || t == i) return -1;
        for (unsigned k = 0; k < i; ++k)
            if (plan.target[k] == t) { errno = EEXIST; return -1; }
        plan.target[i] = t;
    }
    for (unsigned left = n; left;) {
        unsigned i = 0;
        while (i < n && occupied[plan.target[i]]) ++i;
        unsigned to;
        if (i < n) {
            to = plan.target[i];
            --left;
        } else {
            /* Only cycles remain. Break one edge, then drain its chain. */
            for (i = 0; i < n && current[i] == plan.target[i]; ++i) {}
            if (i == n || plan.cycles >= BATCH_LIMIT / 2 || plan.slots >= 2 * BATCH_LIMIT) return -1;
            struct slot src = plan.slot[i];
            /* Stage beside the first source. Each edge has already been
             * checked for volume equality, even across different parents. */
            char *tmp = plan.temporary[plan.cycles++];
            size_t prefix = leaf(src.path) - src.path;
            memcpy(tmp, src.path, prefix);
            int size = snprintf(tmp + prefix, PATH_MAX - prefix, ".szrename-%s-%u", j->op.id, i);
            if (size < 0 || (size_t)size >= PATH_MAX - prefix) { errno = ENAMETOOLONG; return -1; }
            to = find_slot(tmp, src.parent);
            if (to != plan.slots) return -1;
            plan.slot[plan.slots++] = (struct slot){tmp, src.parent};
        }
        plan.step[plan.steps++] = (struct move){current[i], to, i};
        occupied[current[i]] = 0;
        occupied[to] = 1;
        current[i] = to;
    }
    if ((batch.phase == READY && batch.done != plan.steps) ||
        (batch.phase == UNDONE && batch.done)) return -1;
    return batch.done <= plan.steps ? 0 : -1;
}

/* Verify every occupied AND vacant slot at a single tree epoch, including
 * completed moves and the journal itself. Never infer progress from ENOENT. */
static int batch_matches(struct journal *j, unsigned done, unsigned long epoch) {
    if (base_check(&j->op, 0)) return 0;
    int owner[2 * BATCH_LIMIT];
    for (unsigned i = 0; i < plan.slots; ++i) owner[i] = i < batch.count ? (int)i : -1;
    for (unsigned i = 0; i < done; ++i) {
        struct move m = plan.step[i];
        owner[m.from] = -1;
        owner[m.to] = m.owner;
    }
    file_version_t v;
    char record[PATH_MAX];
    if (j->record.filesystem && (record_path(j, record, "") || RETRY(szpont_lversion(record, &v)) ||
                                 !unchanged(j->record, v))) return 0;
    for (unsigned i = 0; i < plan.slots; ++i) {
        struct slot s = plan.slot[i];
        if (parent_version(s.path, &v, 0) || !identical(s.parent, v)) return 0;
        int rc = RETRY(szpont_lversion(s.path, &v));
        if (owner[i] < 0 ? (!rc || errno != ENOENT) : (rc || !unchanged(v, batch.pair[owner[i]].source))) {
            if (!j->record.filesystem && !rc && owner[i] < 0) {
                for (unsigned k = 0; k < batch.count; ++k)
                    if (plan.target[k] == i) fprintf(stderr, "rename: pair %u: occupied destination\n", k + 1);
            }
            return 0;
        }
    }
    return epoch == szpont_tree_epoch();
}

/* At most one move can separate the durable checkpoint from the namespace. */
static int batch_position(struct journal *j, unsigned *position) {
    unsigned long epoch = szpont_tree_epoch();
    *position = batch.done;
    if (batch_matches(j, *position, epoch)) return 0;
    if (finished() || (reversing() ? !batch.done : batch.done == plan.steps)) return -1;
    *position = reversing() ? batch.done - 1 : batch.done + 1;
    return batch_matches(j, *position, epoch) ? 0 : -1;
}

/* Quote control bytes so a filename cannot forge another history row. */
static void print_path(const char *path) {
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p) {
        if (*p < 32 || *p == 127 || *p == '\\') printf("\\x%02x", (unsigned)*p);
        else putchar(*p);
    }
}

static void print_move(unsigned from, unsigned to) {
    print_path(plan.slot[from].path);
    printf(" -> ");
    print_path(plan.slot[to].path);
    putchar('\n');
}

static void batch_list(struct journal *j) {
    static const char *const labels[] = {
        "forward", "rolling-back", "ready", "undoing", "undone", "restoring"
    };
    unsigned pos;
    int conflict = batch.phase == UNDONE ? base_check(&j->op, 0) : batch_position(j, &pos);
    printf("%s\tbatch\t%s%s\t%u/%u steps\t%u pairs\n", j->op.id, labels[batch.phase],
           conflict ? " (conflict)" : "", conflict || batch.phase == UNDONE ? batch.done : pos,
           plan.steps, batch.count);
    for (unsigned i = 0; i < batch.count; ++i) {
        putchar('\t');
        print_move(i, plan.target[i]);
    }
    for (unsigned i = 0; i < plan.cycles; ++i) {
        printf("\ttemporary: ");
        print_path(plan.temporary[i]);
        putchar('\n');
    }
}

static int batch_checkpoint(struct journal *j) {
    if (journal_write(j, offsetof(struct batch_data, names) + batch.used, j->record.filesystem != 0))
        return -1;
    return RETRY(fsync(j->fd));
}

static int batch_sync(struct move m) {
    struct slot from = plan.slot[m.from], to = plan.slot[m.to];
    file_version_t v;
    if (parent_version(to.path, &v, 1) || !identical(v, to.parent)) return -1;
    if (!identical(from.parent, to.parent) &&
        (parent_version(from.path, &v, 1) || !identical(v, from.parent))) return -1;
    return 0;
}

enum recovery_action { RESUME, ABORT, UNDO, PREVIEW, FORGET, LIST_PENDING, LIST_UNDO };

static int batch_run(struct journal *j, enum recovery_action action) {
    unsigned pos;
    if (action == FORGET) {
        if (!finished()) {
            fprintf(stderr, "rename: cannot forget an unfinished batch\n");
            return 1;
        }
        if (journal_remove(j)) { perror("rename: forget history"); return 1; }
        return 0;
    }
    if (base_check(&j->op, 0)) {
        perror("rename: base directory changed or unavailable");
        return 1;
    }
    if (action == UNDO || action == PREVIEW) {
        if (batch.phase == UNDONE) {
            printf("%s\talready undone\n", j->op.id);
            return action != PREVIEW && RETRY(fsync(j->fd)) < 0;
        }
        if (batch.phase != READY && batch.phase != UNDOING) {
            fprintf(stderr, "rename: unfinished batch; use --resume or --abort\n");
            return 1;
        }
        if (action == PREVIEW) {
            if (batch_position(j, &pos)) goto conflict;
            while (pos) {
                struct move m = plan.step[--pos];
                print_move(m.to, m.from);
            }
            return fflush(stdout) < 0 || ferror(stdout);
        }
    } else if (finished()) {
        if (action == ABORT) {
            fprintf(stderr, "rename: already completed; use --forget-undo ID to remove history\n");
            return 1;
        }
        /* Retrying after the terminal checkpoint must never start a move. */
        return RETRY(fsync(j->fd)) < 0;
    }
    if (RETRY(fsync(j->fd)) < 0) goto failure;
    if (batch_position(j, &pos)) goto conflict;
    if (pos != batch.done) {
        /* Crash after publication: finish the barriers, not the rename. */
        if (batch_sync(plan.step[reversing() ? pos : batch.done])) goto failure;
        batch.done = pos;
        if (batch_checkpoint(j)) goto failure;
    }
    /* Persist direction before moving anything. Aborting a partial undo
     * returns to the completed batch, keeping the same history ID. */
    unsigned previous = batch.phase;
    if (action == UNDO) batch.phase = UNDOING;
    else if (action == ABORT && previous == FORWARD) batch.phase = ROLLBACK;
    else if (action == ABORT && previous == UNDOING) batch.phase = RESTORING;
    if (previous != batch.phase && batch_checkpoint(j)) goto failure;
    int reverse = reversing();
    while (reverse ? batch.done > 0 : batch.done < plan.steps) {
        struct move m = plan.step[reverse ? batch.done - 1 : batch.done];
        struct slot a = plan.slot[reverse ? m.to : m.from];
        struct slot b = plan.slot[reverse ? m.from : m.to];
        unsigned long epoch = szpont_tree_epoch();
        file_version_t parent;
        if (!batch_matches(j, batch.done, epoch) || parent_version(b.path, &parent, 0) ||
            !identical(parent, b.parent)) goto conflict;
        file_version_t *source = &batch.pair[m.owner].source;
        int rc = identical(a.parent, b.parent)
            ? szpont_publish_sibling(a.path, b.path, source, NULL, &parent, epoch)
            : szpont_publish_tree(a.path, b.path, source, &parent, epoch);
        if (rc < 0 || batch_sync(m)) goto failure;
        batch.done = reverse ? batch.done - 1 : batch.done + 1;
        if (batch_checkpoint(j)) goto failure;
    }
    if (!batch_matches(j, batch.done, szpont_tree_epoch())) goto conflict;
    if (batch.phase == ROLLBACK) {
        if (journal_remove(j)) goto failure;
    } else {
        batch.phase = reverse ? UNDONE : READY;
        if (batch_checkpoint(j)) goto failure;
        printf("%s\t%s\n", j->op.id, reverse ? "undone" : "ready");
    }
    return 0;
conflict:
    fprintf(stderr, "rename: batch conflict; check original, target and temporary names\n");
    if (finished() || action == PREVIEW) return 1;
    goto pending;
failure:
    perror("rename: batch publication or sync");
pending:
    fprintf(stderr, "rename: pending %s; use --list-pending, --resume ID or --abort ID\n", j->op.id);
    return 1;
}

static int batch_start(const char *file, int dry, const char *base) {
    struct journal j = {.fd = -1};
    if (base && base_start(&j.op, base)) { perror("rename: open base directory"); return 1; }
    int fd = !strcmp(file, "-") ? STDIN_FILENO : RETRY(open(file, O_RDONLY));
    if (fd < 0) { perror("rename: open pairs"); return 1; }
    int rc = batch_read(fd);
    if (fd != STDIN_FILENO && close(fd) < 0) rc = -1;
    if (rc) { perror("rename: expected OLD NUL NEW NUL pairs"); return 1; }
    if (batch_names(&j)) {
        perror(base ? "rename: expected relative names without empty, '.' or '..' components" :
                      "rename: invalid batch names");
        return 1;
    }
    if (journal_open(&j, 0) && errno != ENOENT) {
        perror("rename: open recovery journal");
        return 1;
    }
    rc = 1;
    unsigned long epoch = szpont_tree_epoch();
    unsigned pair = 0;
    if (base && project_conflicts()) goto out;
    if (base_check(&j.op, 0)) perror("rename: base directory changed or unavailable");
    else if (batch_sources(dry, &pair))
        fprintf(stderr, "rename: pair %u: invalid document or parent directory: %s\n", pair, strerror(errno));
    else if (random_id(j.op.id) || batch_schedule(&j))
        perror("rename: invalid batch (expected unique regular files and destinations)");
    else if (!batch_matches(&j, 0, epoch))
        fprintf(stderr, "rename: batch conflict or occupied destination\n");
    else if (dry) {
        for (unsigned i = 0; i < plan.steps; ++i) {
            struct move m = plan.step[i];
            print_move(m.from, m.to);
        }
        rc = fflush(stdout) < 0 || ferror(stdout);
    } else if (j.fd < 0 && journal_open(&j, 1)) perror("rename: create recovery journal");
    else if (batch_schedule(&j) || !batch_matches(&j, 0, szpont_tree_epoch()))
        fprintf(stderr, "rename: batch conflict before logging\n");
    else if (batch_checkpoint(&j)) perror("rename: persist batch plan");
    else rc = batch_run(&j, RESUME);
out:
    if (rc && dry) {
        for (unsigned i = 0; i < batch.count; ++i) {
            printf("pair %u: ", i + 1);
            print_path(plan.names[2*i]);
            printf(" -> ");
            print_path(plan.names[2*i+1]);
            putchar('\n');
        }
        fflush(stdout);
    }
    if (j.fd >= 0 && close(j.fd) < 0) { perror("rename: close journal"); return 1; }
    return rc;
}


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

static int recovery(enum recovery_action action, const char *id, const char *old, const char *new, int noreplace) {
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
    } else if (!id) rc = journal_list(&j, action == LIST_UNDO);
    else if (journal_load(&j, id)) perror("rename: read recovery record");
    else if (j.op.version != 1) rc = batch_run(&j, action);
    else if (action == ABORT) {
        /* Forget only this exact intent, never undo a namespace change. */
        if (journal_remove(&j)) perror("rename: abort recovery");
        else rc = 0;
    } else if (action == RESUME) rc = durable_rename(&j, 1);
    else fprintf(stderr, "rename: ID does not refer to a batch\n");
    base_close();
    if (close(j.fd) < 0) { perror("rename: close journal"); return 1; }
    return rc;
}

int main(int argc, char **argv) {
    int durable = 0, noreplace = 0, dry = 0, i = 1;
    const char *pairs = NULL, *base = NULL;
    for (; i < argc; ++i) {
        static const struct { const char *name; enum recovery_action action; } commands[] = {
            {"--list-pending", LIST_PENDING}, {"--resume", RESUME}, {"--abort", ABORT},
            {"--list-undo", LIST_UNDO}, {"--undo", UNDO}, {"--forget-undo", FORGET}
        };
        for (size_t k = 0; k < sizeof(commands) / sizeof(commands[0]); ++k) {
            if (strcmp(argv[i], commands[k].name)) continue;
            enum recovery_action action = commands[k].action;
            int list = action == LIST_PENDING || action == LIST_UNDO;
            if (action == UNDO && argc - i == 3 && !strcmp(argv[i + 2], "--dry-run")) {
                dry = 1;
                --argc;
            }
            if (pairs || base || (dry && action != UNDO) || noreplace || argc - i != (list ? 1 : 2)) goto usage;
            return recovery(dry ? PREVIEW : action, list ? NULL : argv[i + 1], NULL, NULL, 0);
        }
        if (!strcmp(argv[i], "--fsync")) durable = 1;
        else if (!strcmp(argv[i], "--dry-run")) dry = 1;
        else if (!strncmp(argv[i], "--base-directory=", 17)) {
            if (base || !argv[i][17]) goto usage;
            base = argv[i] + 17;
        }
        else if (!strncmp(argv[i], "--pairs0-from=", 14)) {
            if (pairs || !argv[i][14]) goto usage;
            pairs = argv[i] + 14;
        }
        else if (!strcmp(argv[i], "--no-replace") || !strcmp(argv[i], "--noreplace") || !strcmp(argv[i], "-n"))
            noreplace = 1;
        else if (!strcmp(argv[i], "--")) { ++i; break; }
        else break;
    }
    if (pairs && argc == i) {
        int rc = batch_start(pairs, dry, base);
        base_close();
        return rc;
    }
    if (pairs || base || dry || argc - i != 2) {
usage:
        fprintf(stderr, "usage: rename [--fsync] [-n|--no-replace] [--] OLD NEW\n"
                        "       rename [--dry-run] [--base-directory=DIR] --pairs0-from=FILE\n"
                        "              OLD NUL NEW NUL, '-' for stdin; under DIR use relative names only\n"
                        "       rename --list-pending | --resume ID | --abort ID\n"
                        "       rename --list-undo | [--dry-run] --undo ID | --forget-undo ID\n");
        return 2;
    }
    if (durable) return recovery(RESUME, NULL, argv[i], argv[i + 1], noreplace);
    if ((noreplace ? renameat2(argv[i], argv[i + 1], RENAME_NOREPLACE) : rename(argv[i], argv[i + 1])) != 0) {
        perror("rename");
        return 1;
    }
    return 0;
}
