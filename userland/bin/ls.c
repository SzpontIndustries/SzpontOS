/*
 * SzpontOS - ls (List directory contents)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <locale.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

static bool all, almost_all, directory, detailed, human, recursive, columns, zero;
static bool full_path, absolute_path;
static bool tty, error_tty;
static bool printed;
static int status;

typedef struct {
    const char *name; /* Leaf within label for directory entries. */
    char *label;      /* Owned output string. */
    struct stat st;
    size_t cells;
} Entry;

typedef struct {
    Entry *items;
    size_t count, capacity;
} List;

static void usage(FILE *stream) {
    fprintf(stream, "Usage: ls [-aAdlhRC10] [--full-path | --absolute-path] [--] [file ...]\n"
                    "       -C columns, -1 one per line, -l long format\n"
                    "       -0, --zero  NUL-separated names only (paths with -R or multiple operands)\n"
                    "       --full-path      prefix entries with their directory operand\n"
                    "       --absolute-path  anchor relative paths at the current directory\n"
                    "       ls --numeric-stat path  (uid gid octal-mode bytes path)\n"
                    "       ls --inode-stat path    (inode links path)\n");
}

static bool regional(wchar_t c) {
    return c >= 0x1f1e6 && c <= 0x1f1ff;
}

static bool pictograph(wchar_t c) {
    return (c >= 0x1f000 && c <= 0x1faff && !regional(c)) ||
           (c >= 0x2190 && c <= 0x2bff) || c == 0xa9 || c == 0xae ||
           c == 0x203c || c == 0x2049 || c == 0x2122 || c == 0x2139 ||
           c == 0x3030 || c == 0x303d || c == 0x3297 || c == 0x3299;
}

/* Measure a Szponterm cell, including flag pairs, keycaps and joined emoji. */
static size_t cell_bytes(const char *s, size_t len, int *width) {
    mbstate_t state = {0};
    wchar_t base;
    size_t n = mbrtowc(&base, s, len, &state);
    if (!n || n > len || (*width = wcwidth(base)) <= 0) return 0;
    size_t used = n;
    bool emoji = pictograph(base), join = false;
    bool key = base == '#' || base == '*' || (base >= '0' && base <= '9');
    /* Escape surplus marks rather than silently losing them at the cell limit. */
    for (int i = 0; i < 16 && used < len && (unsigned char)s[used] >= 128; ++i) {
        wchar_t c;
        n = mbrtowc(&c, s + used, len - used, &state);
        if (!n || n > len - used) break;
        bool attached = (!i && regional(base) && regional(c)) || (join && pictograph(c)) ||
                        (emoji && c >= 0x1f3fb && c <= 0x1f3ff);
        /* Do not hide bidi overrides, direction marks or invisible separators. */
        if (c == 0x61c || c == 0x200b || c == 0x200e || c == 0x200f ||
            (c >= 0x202a && c <= 0x202e) || (c >= 0x2060 && c <= 0x206f) || c == 0xfeff)
            break;
        if (!attached && wcwidth(c) != 0) break;
        if (attached || (key && c == 0x20e3) || ((key || emoji) && c == 0xfe0f))
            *width = 2;
        join = emoji && c == 0x200d;
        used += n;
    }
    return used;
}

/* A NULL stream measures the same representation used for column output.
   Consume just one bad byte so a valid character following it survives. */
static size_t render(FILE *out, const char *s, bool terminal) {
    if (out && !terminal) {
        fputs(s, out);
        return 0;
    }
    size_t cells = 0, left = strlen(s);
    const char *start = s;
    while (left) {
        int width;
        size_t n = cell_bytes(s, left, &width);
        if (terminal && (!n || *s == '\\')) {
            if (out && start != s) fwrite(start, 1, s - start, out);
            const char *escape = *s == '\\' ? "\\\\" : *s == '\n' ? "\\n" :
                                 *s == '\t' ? "\\t" : *s == '\r' ? "\\r" : NULL;
            if (escape) {
                if (out) fputs(escape, out);
                cells += 2;
            } else {
                if (out) fprintf(out, "\\x%02x", (unsigned)(unsigned char)*s);
                cells += 4;
            }
            n = 1;
            start = s + n;
        } else if (n) {
            cells += width;
        } else {
            ++cells;
            n = 1;
        }
        s += n;
        left -= n;
    }
    if (out && start != s) fwrite(start, 1, s - start, out);
    return cells;
}

static void print_path(FILE *out, const char *parent, const char *name, bool terminal) {
    if (parent && *parent) {
        render(out, parent, terminal);
        if (parent[strlen(parent) - 1] != '/') fputc('/', out);
    }
    render(out, name, terminal);
}

static void diagnostic(const char *parent, const char *name, const char *message) {
    fputs("ls: ", stderr);
    print_path(stderr, parent, name, error_tty);
    fprintf(stderr, ": %s\n", message);
    status = 1;
}

static void report(const char *parent, const char *name) {
    diagnostic(parent, name, strerror(errno));
}

static void no_memory(void) {
    fprintf(stderr, "ls: out of memory\n");
    exit(1);
}

/* Keep link names and intermediate '..' components intact. */
static char *join_path(const char *parent, const char *name) {
    size_t len = strlen(parent), n = strlen(name);
    bool slash = len && parent[len - 1] != '/';
    if (len >= PATH_MAX || n + slash >= PATH_MAX - len) {
        diagnostic(parent, name, strerror(ENAMETOOLONG));
        return NULL;
    }
    char *path = malloc(len + slash + n + 1);
    if (!path) no_memory();
    memcpy(path, parent, len);
    if (slash) path[len++] = '/';
    memcpy(path + len, name, n + 1);
    return path;
}

static bool unchanged(const char *path, const struct stat *expected) {
    struct stat st;
    if (lstat(path, &st) < 0) report(NULL, path);
    else if (st.st_dev != expected->st_dev || st.st_ino != expected->st_ino ||
             (st.st_mode & S_IFMT) != (expected->st_mode & S_IFMT))
        diagnostic(NULL, path, "entry changed during traversal");
    else return true;
    return false;
}

static void push(List *list, Entry entry) {
    if (list->count == list->capacity) {
        if (list->capacity > SIZE_MAX / sizeof(Entry) / 2) no_memory();
        list->capacity = list->capacity ? list->capacity * 2 : 16;
        Entry *items = realloc(list->items, list->capacity * sizeof(Entry));
        if (!items) no_memory();
        list->items = items;
    }
    list->items[list->count++] = entry;
}

static void append(List *list, const char *parent, const char *name, const struct stat *st) {
    char *label = parent ? join_path(parent, name) : strdup(name);
    if (!label && !parent) no_memory();
    if (!label) return;
    /* Sort and perform descriptor-relative lookups by the original leaf. */
    char *leaf = parent ? label + strlen(label) - strlen(name) : label;
    push(list, (Entry){.name = leaf, .label = label, .st = *st});
}

static int compare(const void *a, const void *b) {
    const Entry *left = a, *right = b;
    int order = strcoll(left->name, right->name);
    return order ? order : strcmp(left->name, right->name);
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
    printf("%s %lu ", mode, (unsigned long)st->st_nlink);
    render(stdout, pw ? pw->pw_name : uid, tty);
    putchar(' ');
    render(stdout, gr ? gr->gr_name : gid, tty);
    printf(" %8s %s ", size, date);
}

static void print_target(int fd, const char *parent, const char *name) {
    for (size_t cap = 128; ; cap *= 2) {
        char *target = malloc(cap + 1);
        if (!target) no_memory();
        ssize_t n = parent ? readlinkat(fd, name, target, cap) : readlink(name, target, cap);
        if (n < 0) report(parent, name);
        else if ((size_t)n < cap) {
            target[n] = 0;
            fputs(" -> ", stdout);
            render(stdout, target, tty);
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

static size_t layout(List *list, size_t *stride) {
    if (!columns || detailed || zero || list->count < 2) return 1;
    struct winsize ws;
    size_t available = ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col ? ws.ws_col : 80;
    size_t widest = 0;
    for (size_t i = 0; i < list->count; ++i) {
        Entry *e = &list->items[i];
        e->cells = render(NULL, e->label, tty);
        if (e->cells > widest) widest = e->cells;
    }
    *stride = widest + 2;
    size_t per_row = (available + 2) / *stride;
    return per_row ? per_row : 1;
}

static void display(List *list, int fd, const char *parent, List *pending) {
    if (list->count > 1) qsort(list->items, list->count, sizeof(Entry), compare);
    size_t stride = 0, per_row = layout(list, &stride);
    for (size_t i = 0; i < list->count; ++i) {
        Entry *e = &list->items[i];
        if (full_path && !unchanged(e->label, &e->st)) {
            free(e->label);
            e->label = NULL;
            continue;
        }
        if (zero) {
            size_t bytes = strlen(e->label) + 1;
            if (fwrite(e->label, 1, bytes, stdout) != bytes) {
                report(NULL, "stdout");
                exit(1);
            }
            continue;
        }
        if (detailed) print_metadata(&e->st);
        const char *color = tty ? color_for_entry(e) : NULL;
        if (color) fputs(color, stdout);
        render(stdout, e->label, tty);
        if (color) fputs("\033[0m", stdout);
        if (detailed && S_ISLNK(e->st.st_mode)) print_target(fd, parent, e->name);
        if (i + 1 == list->count || (i + 1) % per_row == 0) putchar('\n');
        else for (size_t j = e->cells; j < stride; ++j) putchar(' ');
        printed = true;
        if (ferror(stdout)) {
            report(NULL, "stdout");
            exit(1);
        }
    }
    /* Reverse push gives sorted depth-first traversal without retaining open directories. */
    while (list->count) {
        Entry *e = &list->items[--list->count];
        if (!e->label) continue;
        if (parent && recursive && S_ISDIR(e->st.st_mode) && !dot_entry(e->name)) {
            if (e->label != e->name) {
                push(pending, *e);
                continue;
            }
            append(pending, parent, e->name, &e->st);
        }
        free(e->label);
    }
    free(list->items);
}

static void list_directory(const Entry *entry, bool header, List *pending) {
    const char *path = entry->label;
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
        diagnostic(NULL, path, "directory changed during traversal");
        close(fd);
        return;
    }
    DIR *dir = fdopendir(fd);
    if (!dir) {
        report(NULL, path);
        close(fd);
        return;
    }
    if (header && !zero && !full_path) {
        if (printed) putchar('\n');
        render(stdout, path, tty);
        fputs(":\n", stdout);
        printed = true;
    }
    List entries = {0};
    const char *prefix = full_path || (zero && header) ? path : NULL;
    /* Some native filesystems omit the two implicit directory entries. */
    if (all) {
        append(&entries, prefix, ".", &actual);
        struct stat up;
        if (fstatat(fd, "..", &up, AT_SYMLINK_NOFOLLOW) < 0) report(path, "..");
        else append(&entries, prefix, "..", &up);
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
        else append(&entries, prefix, name, &st);
    }
    if (full_path && !unchanged(path, &actual)) {
        while (entries.count) free(entries.items[--entries.count].label);
        free(entries.items);
    } else display(&entries, fd, path, pending);
    if (closedir(dir) < 0) report(NULL, path);
}

static int output_status(void) {
    if (fflush(stdout) == EOF || ferror(stdout)) report(NULL, "stdout");
    return status;
}

int main(int argc, char *argv[]) {
    setlocale(LC_CTYPE, "C.UTF-8");
    setlocale(LC_COLLATE, "");
    tty = isatty(STDOUT_FILENO);
    error_tty = isatty(STDERR_FILENO);
    columns = tty;
    bool inode_stat = argc > 1 && !strcmp(argv[1], "--inode-stat");
    if (inode_stat || (argc > 1 && !strcmp(argv[1], "--numeric-stat"))) {
        if (argc != 3) {
            usage(stderr);
            return 1;
        }
        struct stat st;
        if (lstat(argv[2], &st) != 0) {
            report(NULL, argv[2]);
            return 1;
        }
        if (inode_stat)
            printf("%lu %lu ", (unsigned long)st.st_ino, (unsigned long)st.st_nlink);
        else
            printf("%u %u %o %ld ", (unsigned)st.st_uid, (unsigned)st.st_gid,
                   (unsigned)st.st_mode, (long)st.st_size);
        render(stdout, argv[2], tty);
        putchar('\n');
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
        if (!strcmp(arg, "--zero")) {
            zero = true;
            continue;
        }
        if (!strcmp(arg, "--full-path") || !strcmp(arg, "--absolute-path")) {
            full_path = true;
            absolute_path = !strcmp(arg, "--absolute-path");
            continue;
        }
        for (const char *opt = arg + 1; *opt; ++opt) {
            switch (*opt) {
            case 'a': all = true; break;
            case 'A': almost_all = true; break;
            case 'd': directory = true; break;
            case 'l': detailed = true; break;
            case 'h': human = true; break;
            case 'R': recursive = true; break;
            case '1': columns = false; break;
            case 'C': columns = true; detailed = false; break;
            case '0': zero = true; break;
            default:
                fputs("ls: invalid option -- '", stderr);
                render(stderr, opt, error_tty);
                fputs("'\n", stderr);
                usage(stderr);
                return 1;
            }
        }
    }
    if (!count) argv[count++] = ".";
    List files = {0}, dirs = {0};
    char cwd[PATH_MAX] = {0};
    for (int i = 0; i < count; ++i) {
        struct stat st;
        const char *path = argv[i];
        if (!*path) {
            diagnostic(NULL, path, strerror(ENOENT));
            continue;
        }
        if (lstat(path, &st) < 0) {
            report(NULL, path);
            continue;
        }
        char *anchored = NULL;
        if (absolute_path && *path != '/') {
            if (!*cwd && !getcwd(cwd, sizeof(cwd))) {
                report(NULL, "getcwd");
                return 1;
            }
            if (!strcmp(path, ".")) path = cwd;
            else {
                anchored = join_path(cwd, path);
                if (!anchored) continue;
                path = anchored;
            }
        }
        append(!directory && S_ISDIR(st.st_mode) ? &dirs : &files, NULL, path, &st);
        free(anchored);
    }
    display(&files, AT_FDCWD, NULL, NULL);
    if (dirs.count > 1) qsort(dirs.items, dirs.count, sizeof(Entry), compare);
    List pending = {0};
    for (size_t i = 0; i < dirs.count; ++i) {
        list_directory(&dirs.items[i], recursive || count > 1, &pending);
        free(dirs.items[i].label);
        while (pending.count) {
            Entry next = pending.items[--pending.count];
            list_directory(&next, true, &pending);
            free(next.label);
        }
    }
    free(pending.items);
    free(dirs.items);
    return output_status();
}
