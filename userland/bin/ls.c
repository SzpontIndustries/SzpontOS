/*
 * SzpontOS - ls (List directory contents)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static bool all, almost_all, directory, detailed, human, recursive, single, tty;
static bool printed;
static int status;

typedef struct {
    char *name;
    struct stat st;
} Entry;

typedef struct {
    Entry *items;
    size_t count, capacity;
} List;

static void usage(FILE *stream) {
    fprintf(stream, "Usage: ls [-aAdlhR1] [--] [file ...]\n"
                    "       ls --numeric-stat path  (uid gid octal-mode bytes path)\n"
                    "       ls --inode-stat path    (inode links path)\n");
}

static void report(const char *parent, const char *name) {
    int error = errno;
    fprintf(stderr, "ls: %s%s%s: %s\n", parent ? parent : "",
            parent && parent[strlen(parent) - 1] != '/' ? "/" : "", name, strerror(error));
    status = 1;
}

static void no_memory(void) {
    fprintf(stderr, "ls: out of memory\n");
    exit(1);
}

static void append(List *list, const char *parent, const char *name, const struct stat *st) {
    if (list->count == list->capacity) {
        if (list->capacity > SIZE_MAX / sizeof(Entry) / 2) no_memory();
        list->capacity = list->capacity ? list->capacity * 2 : 16;
        Entry *items = realloc(list->items, list->capacity * sizeof(Entry));
        if (!items) no_memory();
        list->items = items;
    }
    char *path;
    if (parent) {
        const char *sep = parent[strlen(parent) - 1] == '/' ? "" : "/";
        if (asprintf(&path, "%s%s%s", parent, sep, name) < 0) no_memory();
    } else {
        path = strdup(name);
        if (!path) no_memory();
    }
    list->items[list->count++] = (Entry){path, *st};
}

static int compare(const void *a, const void *b) {
    const Entry *left = a, *right = b;
    return strcmp(left->name, right->name);
}

static bool dot_entry(const char *name) {
    return !strcmp(name, ".") || !strcmp(name, "..");
}

static void format_mode(mode_t mode, char *buf) {
    switch (mode & S_IFMT) {
    case S_IFREG: buf[0] = '-'; break;
    case S_IFDIR: buf[0] = 'd'; break;
    case S_IFLNK: buf[0] = 'l'; break;
    case S_IFCHR: buf[0] = 'c'; break;
    case S_IFBLK: buf[0] = 'b'; break;
    case S_IFIFO: buf[0] = 'p'; break;
    case S_IFSOCK: buf[0] = 's'; break;
    default: buf[0] = '?'; break;
    }
    for (int i = 0; i < 9; ++i)
        buf[i + 1] = mode & (0400 >> i) ? "rwx"[i % 3] : '-';
    if (mode & S_ISUID) buf[3] = mode & S_IXUSR ? 's' : 'S';
    if (mode & S_ISGID) buf[6] = mode & S_IXGRP ? 's' : 'S';
    if (mode & S_ISVTX) buf[9] = mode & S_IXOTH ? 't' : 'T';
    buf[10] = 0;
}

static void format_size(off_t size, char *buf, size_t len) {
    if (!human || size < 1024) {
        snprintf(buf, len, "%ld", (long)size);
        return;
    }
    unsigned long value = size, remainder;
    const char *unit = "KMGTPE";
    do {
        remainder = value % 1024;
        value /= 1024;
        if (value < 1024) break;
        ++unit;
    } while (true);
    unsigned long tenth = (remainder * 10 + 512) / 1024;
    if (value < 10 && tenth < 10)
        snprintf(buf, len, "%lu.%lu%c", value, tenth, *unit);
    else
        snprintf(buf, len, "%lu%c", value + (remainder >= 512), *unit);
}

static void print_metadata(const struct stat *st) {
    char mode[11], size[32], date[32], uid[16], gid[16];
    format_mode(st->st_mode, mode);
    format_size(st->st_size, size, sizeof(size));
    struct tm local;
    if (!localtime_r(&st->st_mtime, &local) ||
        !strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &local))
        snprintf(date, sizeof(date), "%ld", (long)st->st_mtime);
    struct passwd *pw = getpwuid(st->st_uid);
    struct group *gr = getgrgid(st->st_gid);
    if (!pw) snprintf(uid, sizeof(uid), "%u", (unsigned)st->st_uid);
    if (!gr) snprintf(gid, sizeof(gid), "%u", (unsigned)st->st_gid);
    printf("%s %lu %s %s %8s %s ", mode, (unsigned long)st->st_nlink,
           pw ? pw->pw_name : uid, gr ? gr->gr_name : gid, size, date);
}

static void print_target(int fd, const char *parent, const char *name) {
    for (size_t cap = 128; ; cap *= 2) {
        char *target = malloc(cap + 1);
        if (!target) no_memory();
        ssize_t n = parent ? readlinkat(fd, name, target, cap) : readlink(name, target, cap);
        if (n < 0) report(parent, name);
        else if ((size_t)n < cap) {
            target[n] = 0;
            printf(" -> %s", target);
        }
        free(target);
        if (n < 0 || (size_t)n < cap) return;
        if (cap >= SIZE_MAX / 2) no_memory();
    }
}

static const char *color_for_entry(const Entry *entry) {
    mode_t mode = entry->st.st_mode;
    if (S_ISDIR(mode)) return "\033[1;34m";
    if (S_ISLNK(mode)) return "\033[1;36m";
    if (mode & 0111) return "\033[1;32m";
    const char *ext = strrchr(entry->name, '.');
    if (!ext) return NULL;
    if (!strcmp(ext, ".c") || !strcmp(ext, ".h")) return "\033[1;33m";
    if (!strcmp(ext, ".so") || !strcmp(ext, ".a")) return "\033[1;35m";
    if (!strcmp(ext, ".sko")) return "\033[1;31m";
    if (!strcmp(ext, ".txt") || !strcmp(ext, ".md")) return "\033[1;37m";
    if (!strcmp(ext, ".conf") || !strcmp(ext, ".jsonc")) return "\033[0;90m";
    return NULL;
}

static void display(List *list, int fd, const char *parent, List *pending) {
    if (list->count > 1) qsort(list->items, list->count, sizeof(Entry), compare);
    for (size_t i = 0; i < list->count; ++i) {
        Entry *e = &list->items[i];
        if (detailed) print_metadata(&e->st);
        const char *color = tty ? color_for_entry(e) : NULL;
        if (color) fputs(color, stdout);
        fputs(e->name, stdout);
        if (color) fputs("\033[0m", stdout);
        if (detailed && S_ISLNK(e->st.st_mode)) print_target(fd, parent, e->name);
        fputs(detailed || single || !tty || i + 1 == list->count ? "\n" : "  ", stdout);
        printed = true;
    }
    /* Reverse push gives sorted depth-first traversal without retaining open directories. */
    while (list->count) {
        Entry *e = &list->items[--list->count];
        if (parent && recursive && S_ISDIR(e->st.st_mode) && !dot_entry(e->name))
            append(pending, parent, e->name, &e->st);
        free(e->name);
    }
    free(list->items);
}

static void list_directory(const Entry *entry, bool header, List *pending) {
    const char *path = entry->name;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) {
        report(NULL, path);
        return;
    }
    struct stat actual;
    if (fstat(fd, &actual) < 0) {
        report(NULL, path);
        close(fd);
        return;
    }
    if (actual.st_dev != entry->st.st_dev || actual.st_ino != entry->st.st_ino) {
        fprintf(stderr, "ls: %s: directory changed during traversal\n", path);
        status = 1;
        close(fd);
        return;
    }
    DIR *dir = fdopendir(fd);
    if (!dir) {
        report(NULL, path);
        close(fd);
        return;
    }
    if (header) {
        printf("%s%s:\n", printed ? "\n" : "", path);
        printed = true;
    }
    List entries = {0};
    /* Some native filesystems omit the two implicit directory entries. */
    if (all) {
        append(&entries, NULL, ".", &actual);
        struct stat up;
        if (fstatat(fd, "..", &up, AT_SYMLINK_NOFOLLOW) < 0) report(path, "..");
        else append(&entries, NULL, "..", &up);
    }
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de) {
            if (errno == EINTR) continue;
            if (errno) report(NULL, path);
            break;
        }
        const char *name = de->d_name;
        if (name[0] == '.' && ((!all && !almost_all) || dot_entry(name))) continue;
        struct stat st;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) < 0) report(path, name);
        else append(&entries, NULL, name, &st);
    }
    display(&entries, fd, path, pending);
    if (closedir(dir) < 0) report(NULL, path);
}

static int output_status(void) {
    if (fflush(stdout) == EOF || ferror(stdout)) report(NULL, "stdout");
    return status;
}

int main(int argc, char *argv[]) {
    bool inode_stat = argc > 1 && !strcmp(argv[1], "--inode-stat");
    if (inode_stat || (argc > 1 && !strcmp(argv[1], "--numeric-stat"))) {
        if (argc != 3) {
            usage(stderr);
            return 1;
        }
        struct stat st;
        if (lstat(argv[2], &st) != 0) {
            perror(argv[2]);
            return 1;
        }
        if (inode_stat)
            printf("%lu %lu %s\n", (unsigned long)st.st_ino, (unsigned long)st.st_nlink, argv[2]);
        else
            printf("%u %u %o %ld %s\n", (unsigned)st.st_uid, (unsigned)st.st_gid,
                   (unsigned)st.st_mode, (long)st.st_size, argv[2]);
        return output_status();
    }

    bool options = true;
    int count = 0;
    for (int i = 1; i < argc; ++i) {
        char *arg = argv[i];
        if (!options || arg[0] != '-' || !arg[1]) {
            argv[count++] = arg;
            continue;
        }
        if (!strcmp(arg, "--")) {
            options = false;
            continue;
        }
        if (!strcmp(arg, "--help")) {
            usage(stdout);
            return output_status();
        }
        for (const char *opt = arg + 1; *opt; ++opt) {
            switch (*opt) {
            case 'a': all = true; break;
            case 'A': almost_all = true; break;
            case 'd': directory = true; break;
            case 'l': detailed = true; break;
            case 'h': human = true; break;
            case 'R': recursive = true; break;
            case '1': single = true; break;
            default:
                fprintf(stderr, "ls: invalid option -- '%c'\n", *opt);
                usage(stderr);
                return 1;
            }
        }
    }
    tty = isatty(STDOUT_FILENO);
    if (!count) argv[count++] = ".";
    List files = {0}, dirs = {0};
    for (int i = 0; i < count; ++i) {
        struct stat st;
        if (lstat(argv[i], &st) < 0) report(NULL, argv[i]);
        else append(!directory && S_ISDIR(st.st_mode) ? &dirs : &files, NULL, argv[i], &st);
    }
    display(&files, AT_FDCWD, NULL, NULL);
    if (dirs.count > 1) qsort(dirs.items, dirs.count, sizeof(Entry), compare);
    List pending = {0};
    for (size_t i = 0; i < dirs.count; ++i) {
        list_directory(&dirs.items[i], recursive || count > 1, &pending);
        free(dirs.items[i].name);
        while (pending.count) {
            Entry next = pending.items[--pending.count];
            list_directory(&next, true, &pending);
            free(next.name);
        }
    }
    free(pending.items);
    free(dirs.items);
    return output_status();
}
