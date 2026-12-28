/* (C) Copyright by Szpont Industries. All rights reserved. */
#pragma once

#include <limits.h>
#include <sys/syscall.h>

/* Coordinates are zero-based internally, including saved viewport anchors. */
typedef struct { off_t line, column; } position_t;
typedef struct {
    struct stat st;
#ifdef SYS_fversion
    file_version_t version;
#endif
} stamp_t;
typedef struct {
    const char *path;
    position_t pos;
    stamp_t parent, document;
} result_t;

enum { LIST_BYTES = 512 * 1024, LIST_COUNT = 4096 };
typedef struct {
    char bytes[LIST_BYTES + 1];
    result_t items[LIST_COUNT];
    int count, current, skipped;
    int root;
    char base[PATH_MAX];
    stamp_t directory;
} results_t;

static bool stamp(int fd, stamp_t *s) {
    if (fstat(fd, &s->st)) return false;
#ifdef SYS_fversion
    if (fversion(fd, &s->version)) {
        if (errno != EOPNOTSUPP) return false;
        s->version = (file_version_t){0};
    }
#endif
    return true;
}

static bool same_node(const stamp_t *a, const stamp_t *b) {
#ifdef SYS_fversion
    if (a->version.filesystem != b->version.filesystem || a->version.inode != b->version.inode ||
        a->version.generation != b->version.generation) return false;
#endif
    return a->st.st_dev == b->st.st_dev && a->st.st_ino == b->st.st_ino;
}

static bool same_document(const stamp_t *a, const stamp_t *b) {
#ifdef SYS_fversion
    if (a->version.changes != b->version.changes) return false;
#endif
    return same_node(a, b) && a->st.st_size == b->st.st_size &&
           a->st.st_mtime == b->st.st_mtime && a->st.st_mtim.tv_nsec == b->st.st_mtim.tv_nsec &&
           a->st.st_ctime == b->st.st_ctime && a->st.st_ctim.tv_nsec == b->st.st_ctim.tv_nsec;
}

/* Walk one component at a time: O_NOFOLLOW only protects the last name. */
static int walk_directory(int fd, const char *p, const char *end) {
    while (fd >= 0 && p < end) {
        size_t n = strcspn(p, "/");
        const char *next_part = p + n;
        if (next_part < end) ++next_part;
        if (!n || (n == 1 && *p == '.')) { p = next_part; continue; }
        char part[NAME_MAX + 1];
        if (n > NAME_MAX) { close(fd); errno = ENAMETOOLONG; return -1; }
        memcpy(part, p, n);
        part[n] = 0;
        struct stat st;
        int next = -1;
        if (!fstatat(fd, part, &st, AT_SYMLINK_NOFOLLOW)) {
            if (!S_ISDIR(st.st_mode)) errno = S_ISLNK(st.st_mode) ? ELOOP : ENOTDIR;
            else next = openat(fd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        int error = errno;
        close(fd);
        if (next < 0) { errno = error; return -1; }
        fd = next;
        p = next_part;
    }
    return fd;
}

static int open_base(const char *base) {
    return walk_directory(open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC), base, base + strlen(base));
}

static bool bind_base(results_t *list, const char *base) {
    list->root = -1;
    if (!base) return true;
    char cwd[PATH_MAX] = "";
    if (*base != '/' && !getcwd(cwd, sizeof cwd)) return false;
    int n = snprintf(list->base, PATH_MAX, "%s%s%s", cwd, *cwd && cwd[1] ? "/" : "", base);
    if (n < 0 || n >= PATH_MAX) { errno = ENAMETOOLONG; return false; }
    while (n > 1 && list->base[n - 1] == '/') list->base[--n] = 0;
    list->root = open_base(list->base);
    return list->root >= 0 && stamp(list->root, &list->directory);
}

static bool portable_name(const char *p) {
    for (;;) {
        size_t n = strcspn(p, "/");
        if (!n || n > NAME_MAX || (n == 1 && *p == '.') || (n == 2 && !memcmp(p, "..", 2))) return false;
        if (!p[n]) return true;
        p += n + 1;
    }
}

/* Ordinary operands may follow links, but replacing their containing directory
 * must invalidate the snapshot even if the same file is linked back into it. */
static int named_parent(const char *path, stamp_t *identity) {
    char dir[PATH_MAX];
    const char *slash = strrchr(path, '/');
    size_t len = slash ? (size_t)(slash - path) + 1 : 0;
    if (len >= sizeof dir) { errno = ENAMETOOLONG; return -1; }
    memcpy(dir, path, len);
    dir[len] = 0;
    int fd = open(len ? dir : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0 && !stamp(fd, identity)) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

/* The editor needs a pathname. Check its base against the pinned directory,
 * then resolve the actual input from that descriptor, never from the cwd. */
static int open_result(const results_t *list, result_t *item, char *name, bool initial, bool refresh) {
    int flags = O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC;
    int fd;
    if (!list || list->root < 0) {
        if (strlen(item->path) >= PATH_MAX) { errno = ENAMETOOLONG; return -1; }
        strcpy(name, item->path);
        stamp_t dir;
        int parent = named_parent(name, &dir);
        if (parent < 0) return -1;
        const char *leaf = strrchr(name, '/');
        leaf = leaf ? leaf + 1 : name;
        struct stat st;
        fd = -1;
        if (!initial && !same_node(&dir, &item->parent)) errno = ENOTDIR;
        else if (!fstatat(parent, leaf, &st, 0)) {
            if (!S_ISREG(st.st_mode)) errno = EINVAL;
            else fd = openat(parent, leaf, flags);
        }
        int error = errno;
        close(parent);
        if (fd < 0) errno = error;
        if (initial) item->parent = dir;
    } else {
        int n = snprintf(name, PATH_MAX, "%s/%s", list->base[1] ? list->base : "", item->path);
        if (n < 0 || n >= PATH_MAX) { errno = ENAMETOOLONG; return -1; }
        int named = open_base(list->base);
        stamp_t dir;
        if (named < 0) return -1;
        bool valid = stamp(named, &dir) && same_node(&dir, &list->directory);
        close(named);
        if (!valid) { errno = ENOTDIR; return -1; }
        const char *leaf = strrchr(item->path, '/');
        leaf = leaf ? leaf + 1 : item->path;
        int parent = walk_directory(dup(list->root), item->path, leaf);
        if (parent < 0) return -1;
        if (!stamp(parent, &dir) || (!initial && !same_node(&dir, &item->parent))) {
            close(parent);
            errno = ENOTDIR;
            return -1;
        }
        if (initial) item->parent = dir;
        struct stat st;
        fd = -1;
        if (!fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW)) {
            if (!S_ISREG(st.st_mode)) errno = S_ISLNK(st.st_mode) ? ELOOP : EINVAL;
            else fd = openat(parent, leaf, flags | O_NOFOLLOW);
        }
        int error = errno;
        close(parent);
        if (fd < 0) errno = error;
    }
    if (fd < 0) return -1;
    stamp_t current;
    if (!stamp(fd, &current) || !S_ISREG(current.st.st_mode) || current.st.st_size < 0) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    if (initial || refresh) item->document = current;
    else if (!same_document(&current, &item->document)) {
        close(fd);
        errno = EAGAIN;
        return -1;
    }
    return fd;
}

static bool result_current(const results_t *list, result_t *item, int fd) {
    char name[PATH_MAX];
    int check = open_result(list, item, name, false, false);
    if (check < 0) return false;
    close(check);
    stamp_t current;
    return stamp(fd, &current) && same_document(&current, &item->document);
}

/* R accepts one new document version, not a new directory. Every hit still
 * goes through exact coordinate lookup when selected, including duplicates. */
static void accept_version(results_t *list, const result_t *fresh) {
    for (int i = 0; i < list->count; ++i) {
        result_t *item = &list->items[i];
        if (!strcmp(item->path, fresh->path) && same_node(&item->parent, &fresh->parent))
            item->document = fresh->document;
    }
}

static bool coordinate(const char *s, off_t *out) {
    long value = 0;
    for (; *s; ++s) {
        int digit = *s - '0';
        if (digit < 0 || digit > 9 || value > (LONG_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    if (!value) return false;
    *out = value - 1;
    return true;
}

static bool read_results(results_t *list, const char *name) {
    bool standard = !strcmp(name, "-");
    int fd = standard ? STDIN_FILENO : open(name, O_RDONLY | O_NOCTTY);
    if (fd < 0) { perror("more: positions0"); return false; }
    size_t size = 0;
    while (size <= LIST_BYTES) {
        ssize_t n = read(fd, list->bytes + size, sizeof list->bytes - size);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            perror("more: positions0");
            if (!standard) close(fd);
            return false;
        }
        if (!n) break;
        size += n;
    }
    if (!standard) close(fd);
    if (size > LIST_BYTES) {
        fprintf(stderr, "more: positions0 exceeds 512 KiB\n");
        return false;
    }

    const char *p = list->bytes, *end = p + size;
    for (int record = 1; p < end; ++record) {
        if (record > LIST_COUNT) {
            fprintf(stderr, "more: positions0 exceeds 4096 records\n");
            return false;
        }
        /* Consume the entire triple before validating to stay synchronized. */
        const char *fields[3];
        for (int i = 0; i < 3; ++i) {
            fields[i] = p;
            const char *nul = memchr(p, 0, end - p);
            if (!nul) {
                fprintf(stderr, "more: incomplete positions0 record %d\n", record);
                ++list->skipped;
                return list->count > 0;
            }
            p = nul + 1;
        }
        result_t item = {.path = fields[0]};
        const char *problem = NULL;
        if (!*item.path || strlen(item.path) >= PATH_MAX || (list->root >= 0 && !portable_name(item.path)))
            problem = "invalid document path";
        else if (!coordinate(fields[1], &item.pos.line) || !coordinate(fields[2], &item.pos.column))
            problem = "invalid line or column";
        else if (list->count && !strcmp(item.path, list->items[list->count - 1].path)) {
            /* grep typically emits many consecutive matches from one snapshot. */
            item.parent = list->items[list->count - 1].parent;
            item.document = list->items[list->count - 1].document;
        } else {
            char resolved[PATH_MAX];
            int input = open_result(list, &item, resolved, true, false);
            if (input < 0) problem = strerror(errno);
            else close(input);
        }
        if (problem) {
            fprintf(stderr, "more: skipping positions0 record %d: %s\n", record, problem);
            ++list->skipped;
            continue;
        }
        list->items[list->count++] = item;
    }
    if (!list->count) fprintf(stderr, "more: no valid positions0 results\n");
    return list->count > 0;
}
