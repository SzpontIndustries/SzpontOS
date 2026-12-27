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
static bool recursive, verbose;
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

static void apply_mode(int parent, const char *name, const char *path, int fd, mode_t original) {
    mode_t mode = new_mode(original);
    int rc;
    if (fd >= 0)
        rc = fchmod(fd, mode);
    else if (parent == AT_FDCWD)
        rc = chmod(name, mode);
    else
        rc = fchmodat(parent, name, mode, AT_SYMLINK_NOFOLLOW);

    if (rc < 0) report(path, errno);
    else if (verbose)
        printf("%s: %04o -> %04o\n", path, (unsigned)(original & 07777), (unsigned)mode);
}

static void visit(int parent, const char *name, const char *path) {
    /* Follow explicit operands only. Descendants are always single names
     * relative to a pinned directory, including the final chmod lookup. */
    int flags = parent == AT_FDCWD ? 0 : AT_SYMLINK_NOFOLLOW;
    struct stat st;
    if (fstatat(parent, name, &st, flags) < 0) {
        report(path, errno);
        return;
    }
    if (S_ISLNK(st.st_mode)) return;
    if (!recursive || !S_ISDIR(st.st_mode)) {
        apply_mode(parent, name, path, -1, st.st_mode);
        return;
    }

    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | (flags ? O_NOFOLLOW : 0));
    if (fd < 0) {
        int error = errno;
        report(path, error);
        /* Ownership can permit chmod even when enumeration is denied. */
        if (error == EACCES) apply_mode(parent, name, path, -1, st.st_mode);
        return;
    }
    struct stat actual;
    if (fstat(fd, &actual) < 0) {
        report(path, errno);
        close(fd);
        return;
    }
    if (actual.st_dev != st.st_dev || actual.st_ino != st.st_ino) {
        fprintf(stderr, "chmod: %s: directory changed during traversal\n", path);
        status = 1;
        close(fd);
        return;
    }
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
        visit(fd, child, display);
        free(display);
    }
    /* Keep search permission until the last child has been visited. */
    apply_mode(parent, name, path, fd, actual.st_mode);
    if ((dir ? closedir(dir) : close(fd)) < 0) report(path, errno);
}

int main(int argc, char **argv) {
    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        if (!strcmp(argv[i], "--")) {
            ++i;
            break;
        }
        const char *opt = argv[i] + 1;
        if (*opt != 'R' && *opt != 'v') break; /* e.g. -w */
        for (; *opt; ++opt) {
            if (*opt == 'R') recursive = true;
            else if (*opt == 'v') verbose = true;
            else {
                fprintf(stderr, "chmod: invalid option: -%c\n", *opt);
                return 1;
            }
        }
        ++i;
    }
    if (argc - i < 2) {
        fprintf(stderr, "Usage: chmod [-Rv] [--] MODE FILE...\n");
        return 1;
    }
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
    for (; i < argc; ++i) visit(AT_FDCWD, argv[i], argv[i]);
    free(changes);
    return status;
}
