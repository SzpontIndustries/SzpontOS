/* (C) Copyright by Szpont Industries. All rights reserved. */
#ifndef TOUCH_COLLECTION_H
#define TOUCH_COLLECTION_H

#include <stdlib.h>
#include "link_paths.h"

/* Match the VFS path and directory entry capacities. */
enum { MAX_NAMES = 4096, MAX_BYTES = 256 * 1024, PATH_CAP = 256, NAME_CAP = 128 };

typedef struct {
    char path[PATH_CAP];
    struct stat st, parent;
    bool missing;
#ifdef __szpontos__
    file_version_t version;
#endif
} Document;

typedef struct {
    Document source, target;
    struct timespec times[2];
} TouchItem;

static void show_name(FILE *out, const char *name) {
    for (; *name; ++name) {
        unsigned char c = *name;
        if (c < 32 || c == 127 || c == '\\') fprintf(out, "\\%03o", (unsigned)c);
        else fputc(c, out);
    }
}

static int read_names(const char *file, char *buf, char **names) {
    bool input = !strcmp(file, "-");
    int fd = input ? STDIN_FILENO : open(file, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t used = 0;
    int error = 0;
    while (used <= MAX_BYTES) {
        ssize_t n = read(fd, buf + used, MAX_BYTES + 1 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) error = errno;
        if (n <= 0) break;
        used += n;
    }
    if (!input && close(fd) && !error) error = errno;
    if (error) return path_error(error);
    if (used > MAX_BYTES) return path_error(E2BIG);
    if (used && buf[used - 1]) {
        fprintf(stderr, "touch: missing terminating NUL\n");
        return path_error(EINVAL);
    }
    int count = 0;
    for (size_t pos = 0; pos < used;) {
        if (!buf[pos]) {
            fprintf(stderr, "touch: empty name at record %d\n", count + 1);
            return path_error(EINVAL);
        }
        if (count == MAX_NAMES) return path_error(E2BIG);
        names[count++] = buf + pos;
        pos += strlen(buf + pos) + 1;
    }
    return count;
}

static bool same_inode(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static bool same_time(struct timespec a, struct timespec b) {
    return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}

static bool unchanged(const struct stat *a, const struct stat *b) {
    return same_inode(a, b) && a->st_mode == b->st_mode && a->st_nlink == b->st_nlink &&
           a->st_size == b->st_size && same_time(a->st_mtim, b->st_mtim) && same_time(a->st_ctim, b->st_ctim);
}

static bool below(const char *root, const char *path) {
    size_t len = strlen(root);
    return !strncmp(root, path, len) && (len == 1 || path[len] == '/');
}

typedef struct {
    const char *name;
    char path[PATH_MAX];
    struct stat st;
} Tree;

static int tree_root(Tree *tree, const char *name) {
    tree->name = name;
    if (resolve_path(name, EXISTING, tree->path) || lstat(tree->path, &tree->st)) return -1;
    return S_ISDIR(tree->st.st_mode) ? 0 : path_error(ENOTDIR);
}

static int verify_root(const Tree *tree) {
    struct stat st;
    if (stat(tree->name, &st) || !same_inode(&st, &tree->st) ||
        lstat(tree->path, &st) || !same_inode(&st, &tree->st)) return path_error(EAGAIN);
    return 0;
}

static int check_name(const char *name, bool relative) {
    if (!*name || (relative && *name == '/')) return path_error(EINVAL);
    if (strlen(name) >= PATH_CAP) return path_error(ENAMETOOLONG);
    for (;;) {
        size_t n = strcspn(name, "/");
        if (n >= NAME_CAP) return path_error(ENAMETOOLONG);
        if (relative && (!n || (n == 1 && *name == '.') || (n == 2 && !memcmp(name, "..", 2))))
            return path_error(EINVAL);
        if (!name[n]) return 0;
        name += n + 1;
    }
}

/* Resolve the parent separately: -h must never inspect the link's referent.
 * A followed leaf is opened later by its confined canonical name. */
static int inspect(const char *root, const char *name, bool no_follow, bool allow_missing, Document *doc) {
    char raw[PATH_CAP], resolved[PATH_MAX], dir[PATH_MAX];
    if (check_name(name, root != NULL)) return -1;
    if (root) {
        if (snprintf(raw, sizeof(raw), "%s%s%s", root, !strcmp(root, "/") ? "" : "/", name) >= PATH_CAP)
            return path_error(ENAMETOOLONG);
    } else strcpy(raw, name);

    char *leaf = strrchr(raw, '/');
    if (leaf) *leaf++ = 0;
    if (resolve_path(leaf ? (*raw ? raw : "/") : ".", EXISTING, dir)) return -1;
    if (!leaf) leaf = raw;
    if (!*leaf || !strcmp(leaf, ".") || !strcmp(leaf, "..")) return path_error(EINVAL);
    if (root && strcmp(dir, root) && !below(root, dir)) return path_error(EXDEV);
    if (snprintf(doc->path, PATH_CAP, "%s%s%s", dir, !strcmp(dir, "/") ? "" : "/", leaf) >= PATH_CAP)
        return path_error(ENAMETOOLONG);
    doc->missing = lstat(doc->path, &doc->st) != 0;
    if (doc->missing) {
        if (!allow_missing || errno != ENOENT) return -1;
    } else {
        if (!no_follow && S_ISLNK(doc->st.st_mode)) {
            if (resolve_path(doc->path, EXISTING, resolved)) return -1;
            if (root && !below(root, resolved)) return path_error(EXDEV);
            if (check_name(resolved, false)) return -1;
            strcpy(doc->path, resolved);
            if (lstat(doc->path, &doc->st)) return -1;
            char *slash = strrchr(resolved, '/');
            slash[slash == resolved] = 0;
            strcpy(dir, resolved);
        }
        mode_t mode = doc->st.st_mode;
        if (!S_ISREG(mode) && !(no_follow && S_ISLNK(mode)) && !(!root && S_ISDIR(mode)))
            return path_error(EINVAL);
#ifdef __szpontos__
        if (szpont_lversion(doc->path, &doc->version)) return -1;
#endif
    }
    if (lstat(dir, &doc->parent)) return -1;
    return S_ISDIR(doc->parent.st_mode) ? 0 : path_error(ENOTDIR);
}

static int recheck(const Document *doc, const char *root, const char *name, bool no_follow, bool atime) {
    Document now;
    if (inspect(root, name, no_follow, doc->missing, &now)) return -1;
    if (strcmp(now.path, doc->path) || !same_inode(&now.parent, &doc->parent) || now.missing != doc->missing)
        return path_error(EAGAIN);
    if (doc->missing) return 0;
#ifdef __szpontos__
    if (memcmp(&now.version, &doc->version, sizeof(now.version))) return path_error(EAGAIN);
#endif
    if (!unchanged(&now.st, &doc->st) || (atime && !same_time(now.st.st_atim, doc->st.st_atim)))
        return path_error(EAGAIN);
    return 0;
}

/* Never pass a multi-component operand to a mutating syscall. */
static int open_parent(const Document *doc) {
    int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int fd = open("/", flags);
    char path[PATH_CAP];
    strcpy(path, doc->path + 1);
    char *part = path, *slash;
    while (fd >= 0 && (slash = strchr(part, '/'))) {
        *slash = 0;
        int next = openat(fd, part, flags);
        int error = errno;
        close(fd);
        if (next < 0) return path_error(error);
        fd = next;
        part = slash + 1;
    }
    if (fd < 0) return -1;
    struct stat st;
    int error = fstat(fd, &st) ? errno : !same_inode(&st, &doc->parent) ? EAGAIN : 0;
    if (!error) return fd;
    close(fd);
    return path_error(error);
}

static int apply_item(int parent, const TouchItem *item) {
    const Document *doc = &item->target;
    const char *leaf = strrchr(doc->path, '/') + 1;
    struct stat st;
    int flags = O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC;
    if (doc->missing) flags |= O_CREAT | O_EXCL | O_WRONLY;
    else if (S_ISLNK(doc->st.st_mode)) {
#if defined(AT_EMPTY_PATH) && defined(O_PATH)
        flags |= O_PATH;
#else
        if (fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW)) return -1;
        if (!unchanged(&st, &doc->st)) return path_error(EAGAIN);
        return utimensat(parent, leaf, item->times, AT_SYMLINK_NOFOLLOW);
#endif
    } else flags |= O_RDONLY;
    int fd = openat(parent, leaf, flags, 0666);
    if (fd < 0) return -1;
    int error = 0;
    if (!doc->missing) {
        if (fstat(fd, &st)) error = errno;
        else if (!unchanged(&st, &doc->st)) error = EAGAIN;
#ifdef __szpontos__
        file_version_t v;
        if (!error && fversion(fd, &v)) error = errno;
        if (!error && memcmp(&v, &doc->version, sizeof(v))) error = EAGAIN;
#endif
    }
    if (!error) {
#if defined(AT_EMPTY_PATH) && defined(O_PATH)
        if (!doc->missing && S_ISLNK(doc->st.st_mode)) {
            if (utimensat(fd, "", item->times, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) error = errno;
        } else
#endif
        if (futimens(fd, item->times)) error = errno;
    }
    if (close(fd) && !error) error = errno;
    return error ? path_error(error) : 0;
}

static void preview(const TouchItem *item, bool skip) {
    printf("%s ", skip ? "skip" : item->target.missing ? "create" : "update");
    if (*item->source.path) {
        show_name(stdout, item->source.path);
        printf(" -> ");
    }
    show_name(stdout, item->target.path);
    for (int i = 0; !skip && i < 2; ++i) {
        struct timespec t = item->times[i];
        if (t.tv_nsec == UTIME_OMIT) continue;
        printf(" %s=", i ? "mtime" : "atime");
        if (t.tv_nsec == UTIME_NOW) printf("now");
        else printf("%ld.%09ld", (long)t.tv_sec, t.tv_nsec);
    }
    putchar('\n');
}

static int collection(const char *list, int count, char **names, const char *source, const char *target,
                      const char *reference, const struct timespec times[2], bool no_create, bool no_follow, bool dry) {
    char *buf = NULL, **entries = NULL;
    Tree src, dst;
    Document common;
    const char *stage = "input";
    const char *problem = list;
    int done = 0, skipped = 0, status = 1;
    TouchItem *items = NULL;
    if (list) {
        buf = malloc(MAX_BYTES + 1);
        entries = malloc(MAX_NAMES * sizeof(*entries));
        if (!buf || !entries) { errno = ENOMEM; goto fail; }
        count = read_names(list, buf, entries);
        if (count < 0) goto fail;
        names = entries;
    }
    if (source) {
        problem = source;
        if (tree_root(&src, source)) goto fail;
        problem = target;
        if (tree_root(&dst, target)) goto fail;
        if (same_inode(&src.st, &dst.st)) { errno = EINVAL; goto fail; }
    } else if (reference) {
        problem = reference;
        if (inspect(NULL, reference, no_follow, false, &common)) goto fail;
    }
    if (count > MAX_NAMES) { errno = E2BIG; goto fail; }
    items = calloc(count ? count : 1, sizeof(*items));
    if (!items) { errno = ENOMEM; goto fail; }
    for (int i = 0; i < count; ++i) {
        TouchItem *item = &items[i];
        Document *from = &item->source, *to = &item->target;
        problem = names[i];
        stage = "source";
        memcpy(item->times, times, sizeof(item->times));
        if (source || reference) {
            if (reference) *from = common;
            else if (inspect(src.path, names[i], no_follow, false, from)) goto fail;
            if (times[0].tv_nsec != UTIME_OMIT) item->times[0] = from->st.st_atim;
            if (times[1].tv_nsec != UTIME_OMIT) item->times[1] = from->st.st_mtim;
        }
        stage = "target";
        if (inspect(source ? dst.path : NULL, names[i], no_follow, !source && (!no_follow || no_create), to)) goto fail;
        if (source && (to->st.st_nlink > 1 || same_inode(&from->st, &to->st) ||
                       S_ISLNK(from->st.st_mode) != S_ISLNK(to->st.st_mode))) {
            stage = "unsafe alias or type mismatch";
            errno = EINVAL;
            goto fail;
        }
        for (int j = 0; j < i; ++j) {
            const TouchItem *prev = &items[j];
            if (!strcmp(prev->target.path, to->path) ||
                (!to->missing && !prev->target.missing && same_inode(&to->st, &prev->target.st)) ||
                (source && (same_inode(&from->st, &prev->target.st) || same_inode(&to->st, &prev->source.st)))) {
                stage = "duplicate or overlapping documents";
                errno = EEXIST;
                goto fail;
            }
        }
    }
    for (int i = 0; i < count; ++i) {
        TouchItem *item = &items[i];
        problem = names[i];
        bool skip = item->target.missing && no_create;
        if (dry) { preview(item, skip); continue; }
        if (skip) { ++skipped; continue; }
        stage = "root";
        if (source && (verify_root(&src) || verify_root(&dst))) goto fail;
        stage = "source";
        if ((source || reference) && recheck(&item->source, source ? src.path : NULL, source ? names[i] : reference,
                                             no_follow, times[0].tv_nsec != UTIME_OMIT)) goto fail;
        stage = "target";
        if (recheck(&item->target, source ? dst.path : NULL, names[i], no_follow, false)) goto fail;
        int parent = open_parent(&item->target);
        if (parent < 0) goto fail;
        int error = apply_item(parent, item) ? errno : 0;
        close(parent);
        if (error) { errno = error; goto fail; }
        ++done;
    }
    status = dry && (fflush(stdout) || ferror(stdout));
    goto out;
fail: {
        int error = errno;
        fprintf(stderr, "touch: %s: ", stage);
        show_name(stderr, problem ? problem : "collection");
        const char *reason = error == EAGAIN ? "document changed" : error == EXDEV ? "outside root" : strerror(error);
        fprintf(stderr, ": %s; %s: updated=%d skipped=%d\n", reason,
                done ? "partial execution" : "stopped", done, skipped);
    }
out:
    free(items);
    free(entries);
    free(buf);
    return status;
}
#endif
