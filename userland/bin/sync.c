/*
 * SzpontOS - sync utility (/bin/sync)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { MAX_RECORDS = 4096, MAX_BYTES = 512 * 1024, PATH_CAP = 256, NAME_CAP = 128 };
enum { READ_FLAGS = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC };

struct object {
    char *path;
    struct stat id;
#ifdef SYS_fversion
    file_version_t version;
#endif
    unsigned depth;
    struct object *child;
    bool synced;
    bool durable;
    struct object *next;
};

struct operand {
    const char *record;
    bool valid;
    struct object target, parent;
};

static struct object base, *completed[1024];
static int base_fd = -1;
static size_t prefix;
static bool project;

static bool error_at(const char *path, const char *stage) {
    fprintf(stderr, "sync: %s: %s: %s\n", path, stage, strerror(errno));
    return false;
}

static bool changed(const struct object *obj) {
    fprintf(stderr, "sync: %s: object changed during sync\n", obj->path);
    return false;
}

static bool matches(const struct object *obj, const struct stat *actual, int fd) {
    if (obj->id.st_dev != actual->st_dev || obj->id.st_ino != actual->st_ino ||
        ((obj->id.st_mode ^ actual->st_mode) & S_IFMT)) return changed(obj);
    if (!project) return true;
    /* The anchor pins identity only. When it is also a required parent,
     * its separate plan entry checks the full directory version. */
#ifdef SYS_fversion
    file_version_t v;
    if (fd < 0 ? szpont_lversion(obj->path, &v) : fversion(fd, &v))
        return error_at(obj->path, "check version");
    if (v.filesystem != obj->version.filesystem || v.inode != obj->version.inode ||
        v.generation != obj->version.generation || (obj != &base && v.changes != obj->version.changes))
        return changed(obj);
#else
    (void)fd;
    if (obj != &base && (obj->id.st_size != actual->st_size ||
        obj->id.st_mtim.tv_sec != actual->st_mtim.tv_sec ||
        obj->id.st_mtim.tv_nsec != actual->st_mtim.tv_nsec ||
        obj->id.st_ctim.tv_sec != actual->st_ctim.tv_sec ||
        obj->id.st_ctim.tv_nsec != actual->st_ctim.tv_nsec)) return changed(obj);
#endif
    return true;
}

static bool verify(const struct object *obj) {
    struct stat current;
    if (lstat(obj->path, &current) < 0) return error_at(obj->path, "recheck path");
    return matches(obj, &current, -1);
}

static bool verify_fd(const struct object *obj, int fd) {
    struct stat current;
    if (fstat(fd, &current)) return error_at(obj->path, "fstat");
    return matches(obj, &current, fd) && verify(obj);
}

static bool inspect(struct object *obj, bool directory, const char *stage) {
    if (lstat(obj->path, &obj->id) < 0)
        return error_at(obj->path, stage);
    if (S_ISLNK(obj->id.st_mode)) {
        fprintf(stderr, "sync: %s: refusing symbolic link\n", obj->path);
        return false;
    }
    if (!S_ISDIR(obj->id.st_mode) && (directory || !S_ISREG(obj->id.st_mode))) {
        fprintf(stderr, "sync: %s: expected %s\n", obj->path,
                directory ? "directory" : "regular file or directory");
        return false;
    }
#ifdef SYS_fversion
    if (project && szpont_lversion(obj->path, &obj->version))
        return error_at(obj->path, "snapshot version");
#endif
    for (const char *p = obj->path; *p; ++p)
        if (*p != '/' && (p == obj->path || p[-1] == '/') &&
            !(*p == '.' && (!p[1] || p[1] == '/'))) ++obj->depth;
    return true;
}

/* A portable record is always opened from the pinned directory. O_NOFOLLOW
 * applies to only one component, so walk each intermediate directory too. */
static int open_object(const struct object *obj) {
    int flags = READ_FLAGS | (S_ISDIR(obj->id.st_mode) ? O_DIRECTORY : 0);
    if (base_fd < 0) return open(obj->path, flags);
    if (!verify_fd(&base, base_fd)) { errno = EAGAIN; return -1; }
    if (!strcmp(obj->path, base.path)) return dup(base_fd);
    char relative[PATH_CAP];
    strcpy(relative, obj->path + prefix);
    int fd = base_fd;
    char *part = relative;
    for (;;) {
        char *slash = strchr(part, '/');
        if (slash) *slash = 0;
        int next = openat(fd, part, slash ? READ_FLAGS | O_DIRECTORY : flags);
        int saved = errno;
        if (fd != base_fd && close(fd) && next >= 0) {
            saved = errno;
            close(next);
            next = -1;
        }
        if (next < 0) { errno = saved; return -1; }
        if (!slash) return next;
        fd = next;
        part = slash + 1;
    }
}

static char *parent_path(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash) return strdup(".");
    size_t n = slash - path;
    while (n > 1 && path[n - 1] == '/') --n;
    return strndup(path, n ? n : 1);
}

static bool prepare(struct operand *op, const char *path, bool parents) {
    size_t len = strlen(path);
    if (!len) {
        fprintf(stderr, "sync: empty path\n");
        return false;
    }
    bool directory = path[len - 1] == '/';
    while (len > 1 && path[len - 1] == '/') --len;
    op->target.path = strndup(path, len);
    if (!op->target.path) return error_at(path, "allocate path");
    if (!inspect(&op->target, directory, "lstat")) return false;
    if (!parents) return true;

    op->parent.path = parent_path(op->target.path);
    if (!op->parent.path) return error_at(path, "allocate parent path");
    op->parent.child = &op->target;
    return inspect(&op->parent, true, "lstat parent");
}

/* Check both the original spelling and the entry in the opened directory. */
static bool verify_entry(int fd, const struct object *target) {
    const char *slash = strrchr(target->path, '/');
    const char *name = slash ? slash + 1 : target->path;
    struct stat entry;
    if (fstatat(fd, *name ? name : ".", &entry, AT_SYMLINK_NOFOLLOW) < 0)
        return error_at(target->path, "recheck directory entry");
    return matches(target, &entry, -1) && verify(target);
}

static bool same_object(const struct object *a, const struct object *b) {
#ifdef SYS_fversion
    if (project) return a->version.filesystem == b->version.filesystem &&
        a->version.inode == b->version.inode && a->version.generation == b->version.generation &&
        a->version.changes == b->version.changes;
#endif
    return a->id.st_dev == b->id.st_dev && a->id.st_ino == b->id.st_ino &&
           !((a->id.st_mode ^ b->id.st_mode) & S_IFMT);
}

static bool flush(struct object *obj) {
    const struct object *child = obj->child;
    if (child && !child->synced) return false;
    int fd = open_object(obj);
    if (fd < 0) return error_at(obj->path, child ? "open parent" : "open");

    bool ok = verify_fd(obj, fd) && (!child || verify_entry(fd, child));
    /* Share the writeback result, including EIO, but validate every name
     * independently. A stale child must not poison its siblings. */
    if (ok) {
        struct object **bucket = &completed[obj->id.st_ino % 1024];
        struct object *prior = *bucket;
        while (prior && !same_object(obj, prior)) prior = prior->next;
        if (prior) ok = prior->durable;
        else {
            if (fsync(fd) < 0) ok = error_at(obj->path, child ? "fsync parent" : "fsync");
            obj->durable = ok;
            obj->next = *bucket;
            *bucket = obj;
        }
    }
    if (ok) ok = verify_fd(obj, fd) && (!child || verify_entry(fd, child));
    if (close(fd) < 0) obj->durable = ok = error_at(obj->path, "close");
    obj->synced = ok;
    return ok;
}

static const char *relative_name(const char *name) {
    return !strncmp(name, "./", 2) ? name + 2 : name;
}

static bool valid_record(const char *name) {
    const char *p = base.path ? relative_name(name) : name;
    if (!*p || (base.path && *p == '/') || prefix + strlen(p) >= PATH_CAP) return false;
    while (*p) {
        size_t n = strcspn(p, "/");
        if (n >= NAME_CAP || (n == 2 && !strncmp(p, "..", 2))) return false;
        if (base.path && (!n || (n == 1 && *p == '.'))) return false;
        p += n;
        if (*p) ++p;
    }
    return true;
}

/* Validate the entire stream before creating the retry file or flushing
 * anything. Keep the original bytes for replay, including a leading './'. */
static int read_manifest(const char *file, char *data) {
    bool input = !strcmp(file, "-");
    struct object source = {.path = (char *)file};
    if (!input && !inspect(&source, false, "manifest")) return -1;
    if (!input && !S_ISREG(source.id.st_mode)) {
        fprintf(stderr, "sync: %s: expected a regular manifest file\n", file);
        return -1;
    }
    int fd = input ? STDIN_FILENO : open(file, READ_FLAGS);
    if (fd < 0) { error_at(file, "open manifest"); return -1; }
    bool ok = input || verify_fd(&source, fd);
    size_t used = 0;
    while (ok && used <= MAX_BYTES) {
        ssize_t n = read(fd, data + used, MAX_BYTES + 1 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) ok = error_at(file, "read manifest");
        if (n <= 0) break;
        used += n;
    }
    if (!input) {
        if (ok) ok = verify_fd(&source, fd);
        if (close(fd)) ok = error_at(file, "close manifest");
    }
    if (!ok) return -1;
    int count = 0;
    if (used > MAX_BYTES || (used && data[used - 1])) goto invalid;
    for (size_t off = 0; off < used; off += strlen(data + off) + 1) {
        if (++count > MAX_RECORDS || !valid_record(data + off)) goto invalid;
    }
    return count;
invalid:
    fprintf(stderr, "sync: %s: invalid or oversized NUL manifest\n", file);
    return -1;
}

static bool write_record(int fd, const char *record) {
    size_t left = strlen(record) + 1;
    while (left) {
        ssize_t n = write(fd, record, left);
        if (n < 0 && errno == EINTR) continue;
        if (!n) errno = EIO;
        if (n <= 0) return false;
        left -= n;
        record += n;
    }
    return true;
}

static bool pin_base(void) {
    if (!inspect(&base, true, "base directory")) return false;
    base_fd = open(base.path, READ_FLAGS | O_DIRECTORY);
    if (base_fd < 0) return error_at(base.path, "open base directory");
    return verify_fd(&base, base_fd);
}

static bool commit_retry(const char *path, int out, const struct stat *created) {
    struct object file = {.path = (char *)path};
    bool ok = fsync(out) == 0;
    if (!ok) error_at(path, "fsync retry list");
    if (ok) ok = inspect(&file, false, "retry list") && verify_fd(&file, out);
    if (ok && (created->st_dev != file.id.st_dev || created->st_ino != file.id.st_ino))
        ok = changed(&file);
    if (close(out)) ok = error_at(path, "close retry list");
    if (!ok) return false;
    char *parent = parent_path(path);
    if (!parent) return error_at(path, "allocate retry parent");
    int fd = open(parent, READ_FLAGS | O_DIRECTORY);
    if (fd < 0) ok = error_at(parent, "open retry parent");
    else {
        if (fsync(fd)) ok = error_at(parent, "fsync retry parent");
        if (ok) ok = verify_entry(fd, &file);
        if (close(fd)) ok = error_at(parent, "close retry parent");
    }
    free(parent);
    return ok;
}

static int run_plan(struct operand *ops, int count, bool parents, const char *retry) {
    int out = -1;
    struct stat output;
    if (retry) {
        out = open(retry, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (out < 0) { error_at(retry, "create retry list"); return 1; }
        if (fstat(out, &output)) {
            error_at(retry, "stat retry list");
            close(out);
            return 1;
        }
    }
    bool ready = !base.path || pin_base();
    unsigned deepest = 0;
    for (int i = 0; ready && i < count; ++i) {
        struct operand *op = &ops[i];
        const char *path = op->record;
        char joined[PATH_CAP];
        if (base.path) {
            strcpy(joined, base.path);
            if (prefix > strlen(joined)) strcat(joined, "/");
            strcat(joined, relative_name(path));
            path = joined;
        }
        if (!prepare(op, path, parents)) continue;
        if (retry && output.st_dev == op->target.id.st_dev && output.st_ino == op->target.id.st_ino) {
            fprintf(stderr, "sync: %s: target is the retry list\n", path);
            continue;
        }
        op->valid = true;
        if (op->target.depth > deepest) deepest = op->target.depth;
    }

    /* Interleave implicit parents with explicit directories by depth, so
     * an explicit ancestor is never committed ahead of a deeper parent. */
    for (int i = 0; i < count; ++i)
        if (ops[i].valid && S_ISREG(ops[i].target.id.st_mode)) flush(&ops[i].target);
    for (int depth = (int)deepest; depth >= 0; --depth) {
        for (int i = 0; i < count; ++i) {
            struct object *obj = &ops[i].target;
            if (ops[i].valid && S_ISDIR(obj->id.st_mode) && obj->depth == (unsigned)depth) flush(obj);
        }
        if (parents) for (int i = 0; i < count; ++i)
            if (ops[i].valid && ops[i].parent.depth == (unsigned)depth) flush(&ops[i].parent);
    }

    if (ready && base.path) ready = verify_fd(&base, base_fd);
    if (base_fd >= 0 && close(base_fd)) ready = error_at(base.path, "close base directory");
    int status = ready ? 0 : 1;
    bool writable = out >= 0;
    for (int i = 0; i < count; ++i) {
        struct operand *op = &ops[i];
        bool ok = ready && op->target.synced && (!parents || op->parent.synced);
        if (ok && project) ok = verify(&op->target) && verify(&op->parent);
        if (!ok) {
            status = 1;
            if (writable && !write_record(out, op->record))
                writable = error_at(retry, "write retry list");
        }
        free(op->target.path);
        free(op->parent.path);
    }
    if (out >= 0 && (!commit_retry(retry, out, &output) || !writable)) {
        fprintf(stderr, "sync: %s: retry list may be incomplete\n", retry);
        status = 1;
    }
    return status;
}

static int sync_all(void) {
    /* POSIX sync() discards the kernel's flush result. */
    long result = syscall(SYS_sync);
    if (result < 0) {
        errno = (int)-result;
        perror("sync");
        return 1;
    }
    return 0;
}

int main(int argc, char *argv[]) {
    if (argc == 1) return sync_all();
    bool parents = false;
    const char *manifest = NULL, *dir = NULL, *retry = NULL;
    int first = 1;
    while (first < argc && argv[first][0] == '-' && argv[first][1]) {
        const char *arg = argv[first++];
        if (!strcmp(arg, "--")) break;
        if (!strcmp(arg, "--parents")) parents = true;
        else if (!strncmp(arg, "--files0-from=", 14) && !manifest && arg[14]) manifest = arg + 14;
        else if (!strncmp(arg, "--base-directory=", 17) && !dir && arg[17]) dir = arg + 17;
        else if (!strncmp(arg, "--retry0=", 9) && !retry && arg[9]) retry = arg + 9;
        else goto usage;
    }
    if ((manifest && first < argc) || (!manifest && (dir || retry))) goto usage;
    if (!manifest && first == argc) {
        if (parents) goto usage;
        return sync_all();
    }
    project = manifest != NULL;
    if (dir) {
        size_t len = strlen(dir);
        while (len > 1 && dir[len - 1] == '/') --len;
        if (len >= PATH_CAP) goto usage;
        base.path = strndup(dir, len);
        if (!base.path) { perror("sync"); return 1; }
        prefix = len + (dir[len - 1] != '/');
    }
    int status = 1;
    char *data = NULL;
    int count = argc - first;
    if (manifest) {
        data = malloc(MAX_BYTES + 1);
        if (!data) { perror("sync"); goto done; }
        count = read_manifest(manifest, data);
        if (count < 0) goto done;
    }
    struct operand *ops = calloc(count ? count : 1, sizeof(*ops));
    if (!ops) { perror("sync"); goto done; }
    const char *record = data;
    for (int i = 0; i < count; ++i) {
        ops[i].record = manifest ? record : argv[first + i];
        if (manifest) record += strlen(record) + 1;
    }
    status = run_plan(ops, count, parents || project, retry);
    free(ops);
done:
    free(data);
    free(base.path);
    return status;
usage:
    fprintf(stderr, "usage: sync [--parents] [--] [FILE ...]\n"
                    "       sync [--parents] --files0-from=FILE [--base-directory=DIR] [--retry0=FILE]\n"
                    "  NUL lists include parent sync; use - for stdin (4096 paths, 512 KiB).\n"
                    "  --retry0 creates a new list of unresolved records.\n");
    return 1;
}
