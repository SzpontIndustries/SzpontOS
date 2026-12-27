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

struct object {
    char *path;
    struct stat id;
    bool synced;
    struct object *next_dir;
};

struct operand {
    struct object target, parent;
};

static bool error_at(const char *path, const char *stage) {
    fprintf(stderr, "sync: %s: %s: %s\n", path, stage, strerror(errno));
    return false;
}

static bool matches(const struct object *obj, const struct stat *actual) {
    if (obj->id.st_dev == actual->st_dev && obj->id.st_ino == actual->st_ino &&
        ((obj->id.st_mode ^ actual->st_mode) & S_IFMT) == 0)
        return true;
    fprintf(stderr, "sync: %s: object changed during sync\n", obj->path);
    return false;
}

static bool verify(const struct object *obj) {
    struct stat current;
    if (lstat(obj->path, &current) < 0) return error_at(obj->path, "recheck path");
    return matches(obj, &current);
}

/* Resolve intermediate components normally, but never follow a link at
 * the final component of a target or a directory we intend to flush. */
static bool inspect(struct object *obj, bool directory, const char *stage) {
    if (lstat(obj->path, &obj->id) < 0)
        return error_at(obj->path, stage);
    if (S_ISLNK(obj->id.st_mode)) {
        fprintf(stderr, "sync: %s: refusing symbolic link\n", obj->path);
        return false;
    }
    if (S_ISDIR(obj->id.st_mode) || (!directory && S_ISREG(obj->id.st_mode))) return true;
    fprintf(stderr, "sync: %s: expected %s\n", obj->path,
            directory ? "directory" : "regular file or directory");
    return false;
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

    const char *slash = strrchr(op->target.path, '/');
    if (!slash) {
        op->parent.path = strdup(".");
    } else {
        size_t n = slash - op->target.path;
        while (n > 1 && path[n - 1] == '/') --n;
        op->parent.path = strndup(path, n ? n : 1);
    }
    if (!op->parent.path) return error_at(path, "allocate parent path");
    return inspect(&op->parent, true, "lstat parent");
}

/* Check both the original spelling and the entry in the opened directory. */
static bool verify_entry(int fd, const struct object *target) {
    const char *slash = strrchr(target->path, '/');
    const char *name = slash ? slash + 1 : target->path;
    struct stat entry;
    if (fstatat(fd, *name ? name : ".", &entry, AT_SYMLINK_NOFOLLOW) < 0)
        return error_at(target->path, "recheck directory entry");
    return matches(target, &entry) && verify(target);
}

static bool flush(struct object *obj, const struct object *child, struct object **synced_dirs) {
    bool directory = S_ISDIR(obj->id.st_mode);
    int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
    int fd = open(obj->path, flags | (directory ? O_DIRECTORY : 0));
    if (fd < 0) return error_at(obj->path, child ? "open parent" : "open");

    struct stat opened;
    bool ok = fstat(fd, &opened) == 0;
    if (!ok) error_at(obj->path, "fstat");
    ok = ok && matches(obj, &opened) && verify(obj) && (!child || verify_entry(fd, child));

    /* Aliases still need validation, even when their directory is durable. */
    bool done = false;
    if (ok && directory) {
        for (const struct object *dir = *synced_dirs; dir; dir = dir->next_dir) {
            if (dir->id.st_dev == opened.st_dev && dir->id.st_ino == opened.st_ino) {
                done = true;
                break;
            }
        }
    }
    if (ok && !done && fsync(fd) < 0)
        ok = error_at(obj->path, child ? "fsync parent" : "fsync");
    if (ok && !done) ok = verify(obj) && (!child || verify_entry(fd, child));
    if (close(fd) < 0) ok = error_at(obj->path, "close");
    if (ok && directory && !done) {
        obj->next_dir = *synced_dirs;
        *synced_dirs = obj;
    }
    obj->synced = ok;
    return ok;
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
    int first = 1;
    while (first < argc && argv[first][0] == '-' && argv[first][1]) {
        const char *arg = argv[first++];
        if (!strcmp(arg, "--")) break;
        if (!strcmp(arg, "--parents")) parents = true;
        else {
            fprintf(stderr, "sync: unknown option: %s\n", arg);
            return 1;
        }
    }
    if (first == argc) {
        if (!parents) return sync_all();
        fprintf(stderr, "sync: --parents requires a file or directory\n");
        return 1;
    }

    int count = argc - first;
    struct operand *ops = calloc(count, sizeof(*ops));
    if (!ops) {
        perror("sync");
        return 1;
    }
    int status = 0;
    int valid = 0;
    for (int i = first; i < argc; ++i) {
        struct operand op = {0};
        if (prepare(&op, argv[i], parents)) ops[valid++] = op;
        else {
            free(op.target.path);
            free(op.parent.path);
            status = 1;
        }
    }
    /* Explicit directories can also be parents of later operands. */
    struct object *synced_dirs = NULL;
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < valid; ++i) {
            struct object *target = &ops[i].target;
            if (S_ISDIR(target->id.st_mode) != (pass == 1)) continue;
            if (!flush(target, NULL, &synced_dirs)) status = 1;
        }
    }
    if (parents) {
        for (int i = 0; i < valid; ++i) {
            if (ops[i].target.synced && !flush(&ops[i].parent, &ops[i].target, &synced_dirs))
                status = 1;
        }
    }
    for (int i = 0; i < valid; ++i) {
        free(ops[i].target.path);
        free(ops[i].parent.path);
    }
    free(ops);
    return status;
}
