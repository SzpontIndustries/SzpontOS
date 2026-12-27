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

typedef struct {
    mode_t who, bits;
    char op, copy;
    bool conditional_x;
} Change;

static Change *changes;
static size_t count;
static mode_t numeric, creation_mask;
static bool recursive;
static char traversal = 'H';
static enum { QUIET, VERBOSE, CHANGED } output;
static int status;

static bool is_op(char c) {
    return c == '+' || c == '-' || c == '=';
}

/* Compile all clauses before touching any operand. A copy must be the
 * entire right-hand side of one operation, e.g. g=u-w,o=g. */
static bool parse_mode(const char *p) {
    if (*p >= '0' && *p <= '9') {
        /* At most four permission digits, optionally prefixed by zero. */
        if (*p == '0') ++p;
        const char *digits = p;
        for (; *p; ++p) {
            if (*p < '0' || *p > '7' || p - digits >= 4) return false;
            numeric = numeric * 8 + (*p - '0');
        }
        return true;
    }

    do {
        mode_t who = 0;
        while (*p && strchr("ugoa", *p)) {
            switch (*p++) {
            case 'u': who |= 04700; break;
            case 'g': who |= 02070; break;
            case 'o': who |= 01007; break;
            case 'a': who = 07777; break;
            }
        }
        if (!is_op(*p)) return false;
        do {
            Change *c = &changes[count++];
            c->who = who;
            c->op = *p++;
            if (*p && strchr("ugo", *p)) {
                c->copy = *p++;
                continue;
            }
            /* Only assignment can clear a class with an empty RHS. */
            const char *start = p;
            while (*p && *p != ',' && !is_op(*p)) {
                switch (*p++) {
                case 'r': c->bits |= 0444; break;
                case 'w': c->bits |= 0222; break;
                case 'x': c->bits |= 0111; break;
                case 'X': c->conditional_x = true; break;
                case 's': c->bits |= 06000; break;
                case 't': c->bits |= 01000; break;
                default: return false;
                }
            }
            if (p == start && c->op != '=') return false;
        } while (is_op(*p));
        if (!*p) return true;
        if (*p++ != ',') return false;
    } while (*p);
    return false;
}

static mode_t new_mode(mode_t original) {
    if (!count) return numeric;
    mode_t mode = original & 07777;
    for (size_t i = 0; i < count; ++i) {
        const Change *c = &changes[i];
        mode_t bits = c->bits;
        if (c->copy) {
            int shift = c->copy == 'u' ? 6 : c->copy == 'g' ? 3 : 0;
            bits = ((mode >> shift) & 7) * 0111;
        }
        if (c->conditional_x && (S_ISDIR(original) || (mode & 0111))) bits |= 0111;
        mode_t who = c->who ? c->who : 07777;
        /* Preserve directory set-ID bits unless explicitly addressed. */
        if (S_ISDIR(original) && !(bits & 06000)) who &= ~06000;
        bits &= who;
        if (!c->who) bits &= ~creation_mask;
        if (c->op == '=') mode &= ~who;
        if (c->op == '-') mode &= ~bits;
        else mode |= bits;
    }
    return mode;
}

static void report(const char *path, int error) {
    fprintf(stderr, "chmod: %s: %s\n", path, strerror(error));
    status = 1;
}

static char *child_path(const char *path, const char *name) {
    size_t n = strlen(path), m = strlen(name);
    if (n > SIZE_MAX - m - 2) return NULL;
    char *result = malloc(n + m + 2);
    if (!result) return NULL;
    memcpy(result, path, n);
    if (n && path[n - 1] != '/') result[n++] = '/';
    memcpy(result + n, name, m + 1);
    return result;
}

typedef struct ancestor {
    dev_t dev;
    ino_t ino;
    const struct ancestor *parent;
} Ancestor;

static void replaced(const char *path) {
    fprintf(stderr, "chmod: %s: entry changed during lookup\n", path);
    status = 1;
}

/* Follow only a link actually observed under the selected policy. Never
 * retry a failed descriptor operation by changing permissions by name. */
static int open_verified(int parent, const char *name, const char *path, ino_t ino,
                         bool follow, bool require_dir, struct stat *actual) {
    struct stat expected;
    if (fstatat(parent, name, &expected, AT_SYMLINK_NOFOLLOW) < 0) {
        report(path, errno);
        return -1;
    }
    if (ino && ino != expected.st_ino) {
        replaced(path);
        return -1;
    }
    int flags = O_NONBLOCK | O_NOCTTY | O_CLOEXEC;
    if (S_ISLNK(expected.st_mode)) {
        if (!follow) return -1;
        if (fstatat(parent, name, &expected, 0) < 0) {
            report(path, errno);
            return -1;
        }
    } else flags |= O_NOFOLLOW;
    if (require_dir || S_ISDIR(expected.st_mode)) flags |= O_DIRECTORY;
    int fd = openat(parent, name, O_RDONLY | flags);
    if (fd < 0 && errno == EACCES && S_ISREG(expected.st_mode))
        fd = openat(parent, name, O_WRONLY | flags);
    if (fd < 0) {
        report(path, errno);
        return -1;
    }
    if (fstat(fd, actual) < 0) report(path, errno);
    else if (actual->st_dev != expected.st_dev || actual->st_ino != expected.st_ino ||
             ((actual->st_mode ^ expected.st_mode) & S_IFMT)) replaced(path);
    else return fd;
    close(fd);
    return -1;
}

static void apply_mode(int fd, const char *path) {
    struct stat st;
    if (fstat(fd, &st) < 0 || fchmod(fd, new_mode(st.st_mode)) < 0) {
        report(path, errno);
        return;
    }
    if (output == QUIET) return;
    unsigned before = st.st_mode & 07777;
    if (fstat(fd, &st) < 0) {
        report(path, errno);
        return;
    }
    unsigned after = st.st_mode & 07777;
    if (output == VERBOSE || before != after)
        printf("%s: %04o -> %04o\n", path, before, after);
}

static void visit(int parent, const char *name, const char *path, ino_t ino,
                  const Ancestor *chain, bool require_dir) {
    bool follow = !recursive || traversal == 'L' || (traversal == 'H' && !chain);
    struct stat st;
    int fd = open_verified(parent, name, path, ino, follow, require_dir, &st);
    if (fd < 0) return;
    if (!recursive || !S_ISDIR(st.st_mode)) {
        apply_mode(fd, path);
        if (close(fd) < 0) report(path, errno);
        return;
    }
    for (const Ancestor *a = chain; a; a = a->parent) {
        if (a->dev == st.st_dev && a->ino == st.st_ino) {
            report(path, ELOOP);
            close(fd);
            return;
        }
    }
    Ancestor here = { st.st_dev, st.st_ino, chain };
    DIR *dir = fdopendir(fd);
    if (!dir) report(path, errno);
    while (dir) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno == EINTR) continue;
            if (errno) report(path, errno);
            break;
        }
        const char *child = entry->d_name;
        if (!strcmp(child, ".") || !strcmp(child, "..")) continue;
        if (!*child || strchr(child, '/')) {
            report(path, EIO);
            continue;
        }
        char *display = child_path(path, child);
        if (!display) {
            report(path, ENOMEM);
            continue;
        }
        visit(fd, child, display, entry->d_ino, &here, false);
        free(display);
    }
    /* Keep search permission until the last child has been visited. */
    apply_mode(fd, path);
    if ((dir ? closedir(dir) : close(fd)) < 0) report(path, errno);
}

int main(int argc, char **argv) {
    const char *reference = NULL;
    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        if (!strcmp(argv[i], "--")) {
            ++i;
            break;
        }
        if (!strncmp(argv[i], "--reference=", 12)) {
            if (reference || !argv[i][12]) {
                fprintf(stderr, "chmod: expected one nonempty reference path\n");
                return 1;
            }
            reference = argv[i++] + 12;
            continue;
        }
        if (!strcmp(argv[i], "--changes")) {
            output = CHANGED;
            ++i;
            continue;
        }
        const char *opt = argv[i] + 1;
        if (!reference && *opt && strchr("rwxXstugo", *opt)) break; /* e.g. -w */
        if (!*opt) break;
        for (; *opt; ++opt) {
            if (*opt == 'R') recursive = true;
            else if (*opt == 'v') output = VERBOSE;
            else if (*opt == 'c') output = CHANGED;
            else if (strchr("HLP", *opt)) traversal = *opt;
            else {
                fprintf(stderr, "chmod: invalid option: -%c\n", *opt);
                return 1;
            }
        }
        ++i;
    }
    if (argc - i < (reference ? 1 : 2)) {
        fprintf(stderr, "Usage: chmod [-R] [-H|-L|-P] [-v|-c|--changes] [--] MODE FILE...\n"
                        "       chmod [options] --reference=FILE [--] FILE...\n"
                        "With -R: -H follows operand links only (default), -L all links, -P none.\n");
        return 1;
    }
    if (reference) {
        struct stat st;
        int fd = open_verified(AT_FDCWD, reference, reference, 0, true, false, &st);
        if (fd < 0) return 1;
        numeric = st.st_mode & 07777;
        if (close(fd) < 0) {
            report(reference, errno);
            return 1;
        }
    } else {
        const char *text = argv[i++];
        changes = calloc(strlen(text) + 1, sizeof(*changes));
        if (!changes) {
            report("mode", ENOMEM);
            return 1;
        }
        if (!parse_mode(text)) {
            fprintf(stderr, "chmod: invalid mode: '%s'\n", text);
            free(changes);
            return 1;
        }
        creation_mask = umask(0);
        umask(creation_mask);
    }
    for (; i < argc; ++i) {
        char *path = argv[i];
        size_t n = strlen(path);
        /* A trailing slash would otherwise dereference a link before -P
         * can inspect it. Retain the directory requirement on open. */
        bool require_dir = n && path[n - 1] == '/';
        if (recursive && traversal == 'P')
            while (n > 1 && path[n - 1] == '/') path[--n] = '\0';
        visit(AT_FDCWD, path, path, 0, NULL, require_dir);
    }
    free(changes);
    return status;
}
