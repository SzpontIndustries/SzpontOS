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
static enum { SORT_NAME, SORT_TIME, SORT_SIZE, SORT_EXTENSION, SORT_NONE } sort_key;
static enum { TIME_MTIME, TIME_ATIME, TIME_CTIME } time_field;
static bool reverse;

static struct {
    const char *requested, *source;
    char root[PATH_MAX];
    size_t length, record;
    int fd;
    struct stat identity;
#ifdef __szpontos__
    file_version_t version;
#endif
} project = {.fd = -1};

typedef struct {
    const char *name; /* Leaf within label for directory entries. */
    char *label;      /* Owned output string. */
    struct stat st;
    size_t cells;
    size_t record;    /* Retained across sorting and recursive descent. */
} Entry;

typedef struct {
    Entry *items;
    size_t count, capacity;
} List;

static void usage(FILE *stream) {
    fprintf(stream, "Usage: ls [-aAdlhRC10tSXr] [options] [--files0-from=FILE | [--] file ...]\n"
                    "       --sort=name|time|size|extension|none (default: name)\n"
                    "       -t newest first, -S largest first, -X by final extension\n"
                    "       -r reverse order, including input order with --sort=none\n"
                    "       --time=mtime|atime|ctime  timestamp for -t and -l (default: mtime)\n"
                    "       --files0-from=FILE  literal NUL-terminated paths (- reads stdin)\n"
                    "       --base-directory=DIR  resolve relative --files0-from records inside DIR\n"
                    "       Files precede directory contents; -d lists directories as entries.\n"
                    "       -C columns, -1 one per line, -l long format\n"
                    "       -0, --zero  NUL-separated names only (paths with -R or multiple operands)\n"
                    "       --full-path      prefix entries with their directory operand\n"
                    "       --absolute-path  anchor paths at DIR or the current directory\n"
                    "       find --base-directory=docs -type f -fprint0 list.nul\n"
                    "       ls -d0 --base-directory=moved --files0-from=list.nul --absolute-path | xdg-open --files0-from=-\n"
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
    if (project.record) {
        render(stderr, project.source, error_tty);
        fprintf(stderr, ": record %zu: ", project.record);
    }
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

static void check_project(void) {
    char resolved[PATH_MAX];
    if (realpath(project.requested, resolved) && !strcmp(resolved, project.root)) {
#ifdef __szpontos__
        file_version_t named;
        if (!szpont_lversion(resolved, &named) && named.filesystem == project.version.filesystem &&
            named.inode == project.version.inode && named.generation == project.version.generation) return;
#else
        struct stat named;
        if (!lstat(resolved, &named) && named.st_dev == project.identity.st_dev &&
            named.st_ino == project.identity.st_ino && S_ISDIR(named.st_mode)) return;
#endif
    }
    diagnostic(NULL, project.requested, "base directory changed");
    exit(1);
}

static void open_project(const char *source) {
    project.source = source;
    if (!realpath(project.requested, project.root)) goto failed;
    project.length = strlen(project.root);
    project.fd = open(project.root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (project.fd < 0 || fstat(project.fd, &project.identity)) goto failed;
#ifdef __szpontos__
    if (fversion(project.fd, &project.version)) goto failed;
#endif
    check_project();
    return;
failed:
    report(NULL, project.requested);
    exit(1);
}

/* Accept find's ./ spelling without normalizing away a parent component. */
static bool relative_record(const char *part) {
    for (;;) {
        size_t n = strcspn(part, "/");
        if (!n || n > NAME_MAX || (n == 2 && !memcmp(part, "..", 2))) return false;
        if (!part[n]) return n != 1 || *part != '.';
        part += n + 1;
    }
}

/* Absolute labels still refer to the held directory for *at operations. */
static const char *relative_name(const char *label) {
    return *label == '/' ? label + project.length + (project.length > 1) : label;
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

/* Check the exported spelling as well as the descriptor lookup. In particular,
   a link may be listed with -l but must not take a consumer outside the tree. */
static bool valid_entry(const char *parent, const char *label, const struct stat *expected) {
    if (project.fd < 0) return !full_path || unchanged(label, expected);
    check_project();
    char *child = parent ? join_path(parent, label) : NULL;
    if (parent && !child) return false;
    const char *name = child ? child : label;
    char *joined = *name == '/' ? NULL : join_path(project.root, name);
    const char *path = *name == '/' ? name : joined;
    char resolved[PATH_MAX];
    bool ok = false;
    if (path) {
        const char *leaf = strrchr(name, '/');
        bool up = !strcmp(leaf ? leaf + 1 : name, ".."); /* synthetic -a entry */
        if (!realpath(path, resolved)) report(NULL, name);
        else if (strncmp(resolved, project.root, project.length) ||
                 (!resolved[project.length] ? !up : project.length > 1 && resolved[project.length] != '/'))
            diagnostic(NULL, name, "path outside base directory");
        else ok = unchanged(path, expected);
    }
    free(joined);
    free(child);
    return ok;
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
    push(list, (Entry){.name = leaf, .label = label, .st = *st, .record = project.record});
}

static const struct timespec *timestamp(const struct stat *st) {
    if (time_field == TIME_ATIME) return &st->st_atim;
    if (time_field == TIME_CTIME) return &st->st_ctim;
    return &st->st_mtim;
}

static const char *extension(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *leaf = slash ? slash + 1 : path;
    const char *dot = strrchr(leaf, '.');
    return dot && dot != leaf ? dot + 1 : "";
}

static int collate(const char *a, const char *b) {
    int order = strcoll(a, b);
    return order ? order : strcmp(a, b);
}

static int compare(const Entry *a, const Entry *b) {
    if (sort_key == SORT_TIME) {
        const struct timespec *x = timestamp(&a->st), *y = timestamp(&b->st);
        if (x->tv_sec != y->tv_sec) return x->tv_sec > y->tv_sec ? -1 : 1;
        if (x->tv_nsec != y->tv_nsec) return x->tv_nsec > y->tv_nsec ? -1 : 1;
    } else if (sort_key == SORT_SIZE) {
        if (a->st.st_size != b->st.st_size) return a->st.st_size > b->st.st_size ? -1 : 1;
    } else if (sort_key == SORT_EXTENSION) {
        int order = collate(extension(a->name), extension(b->name));
        if (order) return order;
    }
    return collate(a->name, b->name);
}

/* Bottom-up merge sort avoids quadratic libc qsort on large collections. */
static void sort_list(List *list) {
    size_t n = list->count;
    if (n < 2) return;
    if (sort_key != SORT_NONE) {
        Entry *src = list->items, *dst = malloc(n * sizeof(Entry));
        if (!dst) no_memory();
        for (size_t width = 1; width < n; width *= 2) {
            for (size_t start = 0; start < n; start += 2 * width) {
                size_t mid = start + width < n ? start + width : n;
                size_t end = mid + width < n ? mid + width : n;
                size_t i = start, j = mid;
                for (size_t k = start; k < end; ++k) {
                    if (j == end || (i < mid && compare(&src[i], &src[j]) <= 0))
                        dst[k] = src[i++];
                    else dst[k] = src[j++];
                }
            }
            Entry *swap = src;
            src = dst;
            dst = swap;
        }
        free(dst);
        list->items = src;
        list->capacity = n;
    }
    if (reverse) {
        for (size_t i = 0; i < n / 2; ++i) {
            Entry tmp = list->items[i];
            list->items[i] = list->items[n - 1 - i];
            list->items[n - 1 - i] = tmp;
        }
    }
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
    const struct timespec *when = timestamp(st);
    if (!localtime_r(&when->tv_sec, &local) ||
        !strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &local))
        snprintf(date, sizeof(date), "%ld", (long)when->tv_sec);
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
        ssize_t n = parent || project.fd >= 0 ? readlinkat(fd, name, target, cap) : readlink(name, target, cap);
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
    sort_list(list);
    size_t stride = 0, per_row = layout(list, &stride);
    for (size_t i = 0; i < list->count; ++i) {
        Entry *e = &list->items[i];
        project.record = e->record;
        if (!valid_entry(e->label == e->name ? parent : NULL, e->label, &e->st)) {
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
    project.record = entry->record;
    if (project.fd >= 0 && !valid_entry(NULL, path, &entry->st)) return;
    int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW;
    int fd = project.fd >= 0 ? openat(project.fd, relative_name(path), flags) : open(path, flags);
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
    if (!valid_entry(NULL, path, &actual)) {
        while (entries.count) free(entries.items[--entries.count].label);
        free(entries.items);
    } else display(&entries, fd, path, pending);
    if (closedir(dir) < 0) report(NULL, path);
}

static int output_status(void) {
    if (fflush(stdout) == EOF || ferror(stdout)) report(NULL, "stdout");
    return status;
}

typedef struct {
    List files, dirs;
    size_t count;
    char cwd[PATH_MAX];
} Operands;

static void add_operand(Operands *ops, const char *path) {
    ++ops->count;
    if (!*path) {
        diagnostic(NULL, path, strerror(ENOENT));
        return;
    }
    struct stat st;
    if (project.fd >= 0) {
        check_project();
        if (!relative_record(path)) {
            diagnostic(NULL, path, "expected a relative path inside the base directory (no ..)");
            return;
        }
        if (strlen(path) + project.length + (project.length > 1) >= PATH_MAX) {
            diagnostic(NULL, path, strerror(ENAMETOOLONG));
            return;
        }
        if (fstatat(project.fd, path, &st, AT_SYMLINK_NOFOLLOW) < 0) {
            report(NULL, path);
            return;
        }
        char *label = absolute_path ? join_path(project.root, path) : strdup(path);
        if (!label) no_memory();
        List *list = !directory && S_ISDIR(st.st_mode) ? &ops->dirs : &ops->files;
        push(list, (Entry){.name = relative_name(label), .label = label, .st = st, .record = project.record});
        return;
    }
    if (lstat(path, &st) < 0) {
        report(NULL, path);
        return;
    }
    char *anchored = NULL;
    if (absolute_path && *path != '/') {
        if (!*ops->cwd && !getcwd(ops->cwd, sizeof(ops->cwd))) {
            report(NULL, "getcwd");
            exit(1);
        }
        if (!strcmp(path, ".")) path = ops->cwd;
        else {
            anchored = join_path(ops->cwd, path);
            if (!anchored) return;
            path = anchored;
        }
    }
    append(!directory && S_ISDIR(st.st_mode) ? &ops->dirs : &ops->files, NULL, path, &st);
    free(anchored);
}

static void record_error(const char *source, size_t number, const char *reason) {
    char message[128];
    snprintf(message, sizeof(message), "record %zu: %s", number, reason);
    diagnostic(NULL, source, message);
}

static void read_collection(Operands *ops, const char *source) {
    bool from_stdin = !strcmp(source, "-");
    int fd = STDIN_FILENO;
    if (!from_stdin) {
        do fd = open(source, O_RDONLY); while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            report(NULL, source);
            return;
        }
    }
    char buf[8192], path[PATH_MAX];
    size_t used = 0, number = 1;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            report(NULL, source);
            break;
        }
        if (!n) {
            if (used) record_error(source, number, "missing terminating NUL");
            break;
        }
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i]) {
                /* Saturate at PATH_MAX and discard through the next delimiter. */
                if (used < sizeof(path)) path[used++] = buf[i];
                continue;
            }
            if (!used) record_error(source, number, "empty file name");
            else if (used == sizeof(path)) record_error(source, number, "path too long");
            else {
                path[used] = 0;
                if (project.fd >= 0) project.record = number;
                add_operand(ops, path);
                project.record = 0;
            }
            used = 0;
            ++number;
        }
    }
    if (!from_stdin && close(fd) < 0) report(NULL, source);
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
    const char *collection = NULL;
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
        if (!strncmp(arg, "--files0-from=", 14) || !strcmp(arg, "--files0-from")) {
            const char *source = arg[13] ? arg + 14 : argv[++i];
            if (collection || !source || !*source) {
                fputs("ls: specify one nonempty --files0-from=FILE\n", stderr);
                return 1;
            }
            collection = source;
            continue;
        }
        if (!strncmp(arg, "--base-directory=", 17) || !strcmp(arg, "--base-directory")) {
            const char *base = arg[16] ? arg + 17 : argv[++i];
            if (project.requested || !base || !*base) {
                fputs("ls: specify one nonempty --base-directory=DIR\n", stderr);
                return 1;
            }
            project.requested = base;
            continue;
        }
        if (!strncmp(arg, "--sort=", 7)) {
            const char *key = arg + 7;
            if (!strcmp(key, "name")) sort_key = SORT_NAME;
            else if (!strcmp(key, "time")) sort_key = SORT_TIME;
            else if (!strcmp(key, "size")) sort_key = SORT_SIZE;
            else if (!strcmp(key, "extension")) sort_key = SORT_EXTENSION;
            else if (!strcmp(key, "none")) sort_key = SORT_NONE;
            else {
                diagnostic(NULL, arg, "invalid sort key");
                return 1;
            }
            continue;
        }
        if (!strncmp(arg, "--time=", 7)) {
            const char *field = arg + 7;
            if (!strcmp(field, "mtime")) time_field = TIME_MTIME;
            else if (!strcmp(field, "atime")) time_field = TIME_ATIME;
            else if (!strcmp(field, "ctime")) time_field = TIME_CTIME;
            else {
                diagnostic(NULL, arg, "invalid time field");
                return 1;
            }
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
            case 't': sort_key = SORT_TIME; break;
            case 'S': sort_key = SORT_SIZE; break;
            case 'X': sort_key = SORT_EXTENSION; break;
            case 'r': reverse = true; break;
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
    Operands ops = {0};
    if (collection && count) {
        fputs("ls: cannot combine --files0-from with file operands\n", stderr);
        return 1;
    }
    if (project.requested) {
        if (!collection) {
            fputs("ls: --base-directory requires --files0-from\n", stderr);
            return 1;
        }
        open_project(collection);
    }
    if (collection) read_collection(&ops, collection);
    else if (!count) add_operand(&ops, ".");
    else for (int i = 0; i < count; ++i) add_operand(&ops, argv[i]);
    display(&ops.files, project.fd >= 0 ? project.fd : AT_FDCWD, NULL, NULL);
    sort_list(&ops.dirs);
    List pending = {0};
    for (size_t i = 0; i < ops.dirs.count; ++i) {
        list_directory(&ops.dirs.items[i], recursive || ops.count > 1, &pending);
        free(ops.dirs.items[i].label);
        while (pending.count) {
            Entry next = pending.items[--pending.count];
            list_directory(&next, true, &pending);
            free(next.label);
        }
    }
    free(pending.items);
    free(ops.dirs.items);
    if (project.fd >= 0) {
        check_project();
        project.record = 0;
        if (close(project.fd) < 0) report(NULL, project.requested);
    }
    return output_status();
}
