/* SzpontOS - disk usage. (C) Copyright by Szpont Industries. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool all, human, one_fs, apparent, count_links, show_total, nul;
static uint64_t max_depth = UINT64_MAX, threshold, grand_total;
static bool upper_limit;
static const char *files_from;
static int status;

typedef struct frame {
    struct frame *parent;
    DIR *dir;
    dev_t dev;
    ino_t ino;
    uint64_t total, depth;
    char *path;
    bool incomplete;
} Frame;

static void report(Frame *frame, const char *path, int error) {
    fprintf(stderr, "du: %s: %s (incomplete measurement)\n", path, strerror(error));
    if (frame) frame->incomplete = true;
    status = 1;
}

/* Depth is decimal only. Thresholds use bytes, K/KiB (binary), KB (decimal),
 * and the corresponding larger units. A negative threshold is inclusive. */
static bool parse_limit(const char *s, bool size) {
    bool negative = size && *s == '-';
    if (negative) s++;
    if (*s < '0' || *s > '9') return false;
    uint64_t value = 0;
    do {
        unsigned digit = *s++ - '0';
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    } while (*s >= '0' && *s <= '9');
    if (!size) {
        if (*s) return false;
        max_depth = value;
        return true;
    }
    if (*s && strcmp(s, "B")) {
        static const char units[] = "KMGTPE";
        const char *unit = strchr(units, *s == 'k' ? 'K' : *s);
        if (!unit) return false;
        s++;
        unsigned base = 1024;
        if (!strcmp(s, "B")) base = 1000;
        else if (*s && strcmp(s, "iB")) return false;
        for (const char *p = units; p <= unit; p++) {
            if (value > UINT64_MAX / base) return false;
            value *= base;
        }
    }
    threshold = value;
    upper_limit = negative;
    return true;
}

static void *allocate(size_t size) {
    void *p = calloc(1, size);
    if (!p) {
        fprintf(stderr, "du: out of memory\n");
        exit(1);
    }
    return p;
}

/* A list can select a single-link file directly and again through an ancestor.
 * Keep the first occurrence of each identity across all listed trees. */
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
    if (!st->st_ino || (!files_from && st->st_nlink < 2)) return false;
    if (count >= capacity / 2) {
        Identity *old = links;
        size_t n = capacity;
        if (n > SIZE_MAX / 2 / sizeof(*links)) {
            fprintf(stderr, "du: too many file identities\n");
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
static int print_size(uint64_t bytes) {
    if (!human) {
        return printf("%lu\t", (unsigned long)(bytes / 1024 + (bytes % 1024 != 0)));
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
    if (!unit) return printf("%u\t", whole);
    if (whole < 10) {
        unsigned tenth = (rem * 10 + scale - 1) / scale;
        return printf("%u.%u%c\t", whole + tenth / 10, tenth % 10, units[unit]);
    }
    if (whole == 1023 && rem) return printf("1.0%c\t", units[unit + 1]);
    return printf("%u%c\t", whole + (rem != 0), units[unit]);
}

static void output_error(void) {
    fprintf(stderr, "du: standard output: %s\n", strerror(errno ? errno : EIO));
    exit(1);
}

static void display(const char *path, uint64_t bytes) {
    size_t len = strlen(path);
    errno = 0;
    if (print_size(bytes) < 0 || fwrite(path, 1, len, stdout) != len ||
        fputc(nul ? '\0' : '\n', stdout) == EOF || ferror(stdout)) output_error();
}

static void finish(Frame *parent, char *path, uint64_t bytes, bool directory) {
    if (parent || show_total) {
        uint64_t *sum = parent ? &parent->total : &grand_total;
        if (UINT64_MAX - *sum < bytes)
            report(parent, parent ? parent->path : "total", EOVERFLOW);
        else *sum += bytes;
    }
    if ((!parent || (parent->depth < max_depth && (directory || all))) &&
        (upper_limit ? bytes <= threshold : bytes >= threshold)) display(path, bytes);
    free(path);
}

static char *pathname(Frame *parent, const char *name) {
    size_t prefix = parent ? strlen(parent->path) : 0, len = strlen(name);
    if (prefix > SIZE_MAX - len - 2) {
        report(parent, name, ENAMETOOLONG);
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
        report(parent, path, errno);
        free(path);
        return parent;
    }
    bool directory = S_ISDIR(st.st_mode);
    if ((one_fs && parent && parent->dev != st.st_dev) ||
        (!directory && !count_links && duplicate(&st))) {
        free(path);
        return parent;
    }
    uint64_t bytes = 0;
    if (apparent) {
        /* Directory records and device capacities are not document data. */
        if (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) {
            if (st.st_size < 0) {
                report(parent, path, EOVERFLOW);
                free(path);
                return parent;
            }
            bytes = st.st_size;
        }
    } else if ((uint64_t)st.st_blocks > UINT64_MAX / 512) {
        report(parent, path, EOVERFLOW);
        free(path);
        return parent;
    } else bytes = (uint64_t)st.st_blocks * 512;
    if (!directory) {
        finish(parent, path, bytes, false);
        return parent;
    }
    for (Frame *p = parent; p && st.st_ino; p = p->parent) {
        if (p->ino == st.st_ino && p->dev == st.st_dev) {
            report(parent, path, ELOOP);
            free(path);
            return parent;
        }
    }
    int fd = openat(at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    DIR *dir = fd < 0 ? NULL : fdopendir(fd);
    if (!dir) {
        report(parent, path, fd < 0 ? errno : ENOMEM);
        if (fd >= 0) close(fd);
        free(path);
        return parent;
    }
    if (files_from && !count_links && duplicate(&st)) {
        if (closedir(dir) < 0) report(parent, path, errno);
        free(path);
        return parent;
    }
    Frame *frame = allocate(sizeof(*frame));
    *frame = (Frame){.parent = parent, .dir = dir, .dev = st.st_dev, .ino = st.st_ino,
                     .total = bytes, .depth = parent ? parent->depth + 1 : 0, .path = path};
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
        if (errno) report(frame, frame->path, errno);
        if (closedir(frame->dir) < 0) report(frame, frame->path, errno);
        Frame *parent = frame->parent;
        if (frame->incomplete) {
            if (parent) parent->incomplete = true;
            free(frame->path);
        } else finish(parent, frame->path, frame->total, true);
        free(frame);
        frame = parent;
    }
}

static void walk_list(void) {
    bool from_stdin = !strcmp(files_from, "-");
    const char *source = from_stdin ? "standard input" : files_from;
    int fd = from_stdin ? STDIN_FILENO : open(files_from, O_RDONLY);
    if (fd < 0) {
        report(NULL, source, errno);
        return;
    }

    char buffer[8192], path[PATH_MAX];
    size_t len = 0;
    unsigned long record = 1;
    for (;;) {
        ssize_t n = read(fd, buffer, sizeof(buffer));
        if (n < 0) {
            if (errno == EINTR) continue;
            report(NULL, source, errno);
            break;
        }
        if (!n) {
            if (len) {
                fprintf(stderr, "du: %s: record %lu: missing terminating NUL\n", source, record);
                status = 1;
            }
            break;
        }
        for (ssize_t i = 0; i < n; i++) {
            if (buffer[i]) {
                /* Saturate at PATH_MAX and discard through the next NUL. */
                if (len < sizeof(path)) path[len++] = buffer[i];
                continue;
            }
            if (!len || len == sizeof(path)) {
                fprintf(stderr, "du: %s: record %lu: %s\n", source, record,
                        len ? strerror(ENAMETOOLONG) : "empty file name");
                status = 1;
            } else {
                path[len] = '\0';
                walk(path);
            }
            len = 0;
            record++;
        }
    }
    if (!from_stdin && close(fd) < 0) report(NULL, source, errno);
}

int main(int argc, char **argv) {
    bool options = true, summary = false, depth_set = false;
    int operands = 0;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!options || arg[0] != '-' || !arg[1]) argv[operands++] = argv[i];
        else if (!strcmp(arg, "--")) options = false;
        else if (!strcmp(arg, "--apparent-size")) apparent = true;
        else if (!strcmp(arg, "--count-links")) count_links = true;
        else if (!strcmp(arg, "--total")) show_total = true;
        else if (!strcmp(arg, "--null")) nul = true;
        else {
            bool size;
            if (arg[1] == '-') {
                const char *eq = strchr(arg, '=');
                size_t len = eq ? (size_t)(eq - arg) : strlen(arg);
                if (len == strlen("--files0-from") && !strncmp(arg, "--files0-from", len)) {
                    if (files_from || (!eq && ++i == argc)) goto usage;
                    files_from = eq ? eq + 1 : argv[i];
                    if (!*files_from) goto usage;
                    continue;
                }
                if (len == strlen("--threshold") && !strncmp(arg, "--threshold", len)) size = true;
                else if (len == strlen("--max-depth") && !strncmp(arg, "--max-depth", len)) size = false;
                else goto usage;
                arg = eq ? eq + 1 : NULL;
            } else {
                while (*++arg && *arg != 'd' && *arg != 't') {
                    switch (*arg) {
                    case 'a': all = true; break;
                    case 's': summary = true; break;
                    case 'c': show_total = true; break;
                    case 'l': count_links = true; break;
                    case '0': nul = true; break;
                    case 'h': human = true; break;
                    case 'k': human = false; break;
                    case 'x': one_fs = true; break;
                    default: goto usage;
                    }
                }
                if (!*arg) continue;
                size = *arg == 't';
                arg = arg[1] ? arg + 1 : NULL;
            }
            if (!arg) {
                if (++i == argc) goto usage;
                arg = argv[i];
            }
            if (!parse_limit(arg, size)) goto usage;
            if (!size) depth_set = true;
        }
    }
    if (summary && (all || (depth_set && max_depth))) goto usage;
    if (summary) max_depth = 0;
    if (files_from && operands) goto usage;
    if (files_from) walk_list();
    else if (!operands) walk(".");
    for (int i = 0; i < operands; i++) walk(argv[i]);
    free(links);
    if (show_total && !status) display("total", grand_total);
    errno = 0;
    if (fflush(stdout) || ferror(stdout) || fclose(stdout)) output_error();
    return status;
usage:
    fprintf(stderr, "Usage: du [-a|-s] [-hkx] [--apparent-size] [-0|--null] [-c|--total]\n"
                    "          [-l|--count-links] [-d N|--max-depth=N] [-t SIZE|--threshold=SIZE]\n"
                    "          [--files0-from=LIST | [--] FILE...]\n"
                    "LIST: NUL-terminated paths, or - for standard input (find -print0).\n"
                    "SIZE: minimum bytes, or -SIZE for a maximum (K/KiB=1024, KB=1000).\n");
    return 1;
}
