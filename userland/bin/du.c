/* SzpontOS - disk usage. (C) Copyright by Szpont Industries. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool all, summary, human, one_fs, apparent;
static int status;

static void report(const char *path, int error) {
    fprintf(stderr, "du: %s: %s\n", path, strerror(error));
    status = 1;
}

static void *allocate(size_t size) {
    void *p = calloc(1, size);
    if (!p) {
        fprintf(stderr, "du: out of memory\n");
        exit(1);
    }
    return p;
}

/* Only multiply linked files need to survive across subtrees and operands. */
typedef struct {
    dev_t dev;
    ino_t ino;
    bool used;
} Identity;

static Identity *links;
static size_t capacity, count;

static Identity *slot(dev_t dev, ino_t ino) {
    size_t i = (ino ^ (dev * 2654435761UL)) & (capacity - 1);
    while (links[i].used && (links[i].dev != dev || links[i].ino != ino))
        i = (i + 1) & (capacity - 1);
    return &links[i];
}

static bool duplicate(const struct stat *st) {
    if (st->st_nlink < 2) return false;
    if (count >= capacity / 2) {
        Identity *old = links;
        size_t n = capacity;
        if (n > SIZE_MAX / 2 / sizeof(*links)) {
            fprintf(stderr, "du: too many hard links\n");
            exit(1);
        }
        capacity = n ? n * 2 : 64;
        links = allocate(capacity * sizeof(*links));
        for (size_t i = 0; i < n; i++)
            if (old[i].used) *slot(old[i].dev, old[i].ino) = old[i];
        free(old);
    }
    Identity *id = slot(st->st_dev, st->st_ino);
    if (id->used) return true;
    *id = (Identity){st->st_dev, st->st_ino, true};
    count++;
    return false;
}

/* Round only for display, never before adding a child to its parent. */
static void display(const char *path, uint64_t bytes) {
    if (!human) {
        printf("%lu\t%s\n", (unsigned long)(bytes / 1024 + (bytes % 1024 != 0)), path);
        return;
    }
    static const char units[] = "BKMGTPE";
    uint64_t scale = 1;
    unsigned unit = 0;
    while (bytes / scale >= 1024) {
        scale *= 1024;
        unit++;
    }
    unsigned whole = bytes / scale;
    uint64_t rem = bytes % scale;
    if (!unit) printf("%u\t%s\n", whole, path);
    else if (whole < 10) {
        unsigned tenth = (rem * 10 + scale - 1) / scale;
        printf("%u.%u%c\t%s\n", whole + tenth / 10, tenth % 10, units[unit], path);
    } else if (whole == 1023 && rem) {
        printf("1.0%c\t%s\n", units[unit + 1], path);
    } else printf("%u%c\t%s\n", whole + (rem != 0), units[unit], path);
}

typedef struct frame {
    struct frame *parent;
    DIR *dir;
    dev_t dev;
    ino_t ino;
    uint64_t total;
    char *path;
} Frame;

static void finish(Frame *parent, char *path, uint64_t bytes, bool directory) {
    if (!parent || (!summary && (directory || all))) display(path, bytes);
    if (parent) {
        if (UINT64_MAX - parent->total < bytes) {
            report(parent->path, EOVERFLOW);
            parent->total = UINT64_MAX;
        } else parent->total += bytes;
    }
    free(path);
}

static char *pathname(Frame *parent, const char *name) {
    size_t prefix = parent ? strlen(parent->path) : 0, len = strlen(name);
    if (prefix > SIZE_MAX - len - 2) {
        report(name, ENAMETOOLONG);
        return NULL;
    }
    char *path = allocate(prefix + len + 2);
    if (prefix) {
        memcpy(path, parent->path, prefix);
        if (path[prefix - 1] != '/') path[prefix++] = '/';
    }
    memcpy(path + prefix, name, len + 1);
    return path;
}

/* Resolve names relative to the pinned parent. Paths are for output only. */
static Frame *visit(Frame *parent, const char *name) {
    int at = parent ? dirfd(parent->dir) : AT_FDCWD;
    char *path = pathname(parent, name);
    if (!path) return parent;
    struct stat st;
    if (fstatat(at, name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
        report(path, errno);
        free(path);
        return parent;
    }
    bool directory = S_ISDIR(st.st_mode);
    if ((one_fs && parent && parent->dev != st.st_dev) || (!directory && duplicate(&st))) {
        free(path);
        return parent;
    }
    uint64_t bytes = 0;
    if (apparent) {
        /* Directory records and device capacities are not document data. */
        if (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) {
            if (st.st_size < 0) report(path, EOVERFLOW);
            else bytes = st.st_size;
        }
    } else if ((uint64_t)st.st_blocks > UINT64_MAX / 512) {
        report(path, EOVERFLOW);
        bytes = UINT64_MAX;
    } else bytes = (uint64_t)st.st_blocks * 512;
    if (!directory) {
        finish(parent, path, bytes, false);
        return parent;
    }
    for (Frame *p = parent; p && st.st_ino; p = p->parent) {
        if (p->ino == st.st_ino && p->dev == st.st_dev) {
            report(path, ELOOP);
            free(path);
            return parent;
        }
    }
    int fd = openat(at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    DIR *dir = fd < 0 ? NULL : fdopendir(fd);
    if (!dir) {
        report(path, fd < 0 ? errno : ENOMEM);
        if (fd >= 0) close(fd);
        finish(parent, path, bytes, true);
        return parent;
    }
    Frame *frame = allocate(sizeof(*frame));
    *frame = (Frame){parent, dir, st.st_dev, st.st_ino, bytes, path};
    return frame;
}

static void walk(const char *operand) {
    Frame *frame = visit(NULL, operand);
    while (frame) {
        errno = 0;
        struct dirent *entry = readdir(frame->dir);
        if (entry) {
            if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
                frame = visit(frame, entry->d_name);
            continue;
        }
        if (errno) report(frame->path, errno);
        if (closedir(frame->dir) < 0) report(frame->path, errno);
        Frame *parent = frame->parent;
        finish(parent, frame->path, frame->total, true);
        free(frame);
        frame = parent;
    }
}

int main(int argc, char **argv) {
    bool options = true;
    int operands = 0;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!options || arg[0] != '-' || !arg[1]) argv[operands++] = argv[i];
        else if (!strcmp(arg, "--")) options = false;
        else if (!strcmp(arg, "--apparent-size")) apparent = true;
        else while (*++arg) {
            switch (*arg) {
            case 'a': all = true; break;
            case 's': summary = true; break;
            case 'h': human = true; break;
            case 'k': human = false; break;
            case 'x': one_fs = true; break;
            default: goto usage;
            }
        }
    }
    if (all && summary) goto usage;
    if (!operands) walk(".");
    for (int i = 0; i < operands; i++) walk(argv[i]);
    free(links);
    if (fflush(stdout) || ferror(stdout)) return 1;
    return status;
usage:
    fprintf(stderr, "Usage: du [-a|-s] [-hkx] [--apparent-size] [--] [FILE...]\n");
    return 1;
}
