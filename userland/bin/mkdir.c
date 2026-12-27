#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* vfs_path_t and vfs_entry_t have smaller buffers than libc's PATH_MAX
 * and NAME_MAX. Both capacities include the terminating NUL. */
enum { PATH_CAP = 256, NAME_CAP = 128 };
enum { FAILED = 1, UNSYNCED = 2 };
static bool parents, verbose, sync_parents;
static mode_t parent_mode, final_mode;

static const char *reason(int error) {
    switch (error) {
    case ENAMETOOLONG: return "File name too long";
    case ELOOP: return "Too many levels of symbolic links";
    case EMFILE: return "Too many open files";
    case EAGAIN: return "Directory identity changed; retry";
    case E2BIG: return "Too many distinct manifest components";
    default: return strerror(error);
    }
}

static int fail(const char *path, int error) {
    fprintf(stderr, "mkdir: cannot create directory '%s': %s (errno %d)\n",
            path, reason(error), error);
    return FAILED;
}

/* Symbolic modes modify a directory starting at a=rwx. An omitted class
 * filters the requested bits through the original creation mask. */
static bool parse_mode(const char *s, mode_t mask) {
    mode_t mode = 0777;
    if (*s >= '0' && *s <= '9') {
        mode = 0;
        for (; *s; ++s) {
            if (*s < '0' || *s > '7' || mode > 0777) return false;
            mode = mode * 8 + (*s - '0');
        }
    } else for (;;) {
        mode_t who = 0;
        while (*s && strchr("ugoa", *s)) {
            switch (*s++) {
            case 'u': who |= 04700; break;
            case 'g': who |= 02070; break;
            case 'o': who |= 01007; break;
            case 'a': who = 07777; break;
            }
        }
        do {
            if (!*s || !strchr("+-=", *s)) return false;
            char op = *s++;
            mode_t bits = 0;
            if (*s && strchr("ugo", *s)) {
                int shift = *s == 'u' ? 6 : *s == 'g' ? 3 : 0;
                bits = ((mode >> shift) & 7) * 0111;
                ++s;
            } else {
                while (*s && !strchr(",+-=", *s)) {
                    switch (*s++) {
                    case 'r': bits |= 0444; break;
                    case 'w': bits |= 0222; break;
                    case 'x': case 'X': bits |= 0111; break;
                    case 's': bits |= 06000; break;
                    case 't': bits |= 01000; break;
                    default: return false;
                    }
                }
            }
            bits &= who ? who : ~mask;
            if (op == '=') mode &= ~(who ? who : 07777);
            if (op == '-') mode &= ~bits;
            else mode |= bits;
        } while (*s && *s != ',');
        if (!*s) break;
        ++s;
    }
    final_mode = mode;
    return true;
}

static int validate(const char *path) {
    if (!*path) return ENOENT;
    size_t length = strlen(path);
    if (length >= PATH_CAP) return ENAMETOOLONG;
    size_t component = 0;
    for (const char *p = path; *p; ++p) {
        if (*p == '/') component = 0;
        else if (++component >= NAME_CAP) return ENAMETOOLONG;
    }
    if (*path != '/') {
        char cwd[PATH_CAP];
        if (!getcwd(cwd, sizeof(cwd))) return errno == ERANGE ? ENAMETOOLONG : errno;
        size_t base = strlen(cwd);
        if (base + (base > 1) + length >= PATH_CAP) return ENAMETOOLONG;
    }
    /* Let the VFS check expanded symlinks with the entire suffix present.
     * Diagnose other lookup failures at the exact component during the walk. */
    struct stat st;
    if (fstatat(AT_FDCWD, path, &st, AT_SYMLINK_NOFOLLOW) && errno == ENAMETOOLONG)
        return ENAMETOOLONG;
    return 0;
}

static int sync_parent(int fd, const char *path) {
    int error = EACCES;
    if (fd >= 0) {
        int rc;
        do { rc = fsync(fd); } while (rc < 0 && errno == EINTR);
        if (!rc) return 0;
        error = errno;
    }
    fprintf(stderr, "mkdir: created '%s', durability unconfirmed: parent fsync: %s (errno %d)\n",
            path, reason(error), error);
    return UNSYNCED;
}

static int make_path(const char *operand) {
    int error = validate(operand);
    if (error) return fail(operand, error);

    char path[PATH_CAP];
    strcpy(path, operand);
    char *part = path;
    while (*part == '/') ++part;
    if (!*part) return parents ? 0 : fail(path, EEXIST);

    const char *base = *path == '/' ? "/" : ".";
    int fd = open(base, O_RDONLY | O_DIRECTORY);
    if (fd < 0 && errno != EACCES) return fail(base, errno);
    /* Search permission suffices for traversal. If a directory can't be
     * opened for reading, retain the suffix relative to the last usable fd. */
    char *relative = part;
    if (fd < 0) {
        fd = AT_FDCWD;
        relative = path;
    }
    int status = 0;
    while (*part) {
        char *end = part;
        while (*end && *end != '/') ++end;
        char *next = end;
        while (*next == '/') ++next;
        bool last = !*next;
        *end = 0;
        bool created = false;
        if (last || parents) {
            if (!mkdirat(fd, relative, last ? final_mode : parent_mode)) {
                created = true;
                if (verbose) printf("mkdir: created directory '%s'\n", path);
                if (sync_parents) status |= sync_parent(relative == part ? fd : -1, path);
            } else if (!parents || errno != EEXIST) {
                status |= fail(path, errno);
                break;
            }
        }
        if (last && created) break;
        int child = last ? -1 : openat(fd, relative, O_RDONLY | O_DIRECTORY);
        if (child < 0) {
            if (!last && errno != EACCES) {
                status |= fail(path, errno);
                break;
            }
            struct stat st;
            if (fstatat(fd, relative, &st, 0)) {
                status |= fail(path, errno);
                break;
            }
            if (!S_ISDIR(st.st_mode)) {
                status |= fail(path, last ? EEXIST : ENOTDIR);
                break;
            }
            if (last) break;
        } else {
            if (fd >= 0) close(fd);
            fd = child;
            relative = next;
        }
        *end = '/';
        part = next;
    }
    if (fd >= 0) close(fd);
    return status;
}

/* The insertion list is parent-first; the hash index merges repeated paths
 * without losing document leaves needed for conflict checks. */
enum { PLAN_BUCKETS = 4096, PLAN_LIMIT = 65536 };
typedef struct component {
    struct component *parent, *next, *bucket;
    unsigned long dev, ino;
    bool document, target, exists, has_dirs, anchor, created;
    char path[];
} Component;

typedef struct {
    Component *index[PLAN_BUCKETS], *first, *last, *base;
    unsigned count, records, missing, created, existing;
    int status;
} Plan;

static const char *component_name(const Component *c) {
    return strrchr(c->path, '/') + 1;
}

static Component *add_component(Plan *plan, Component *parent, const char *path, bool document) {
    unsigned hash = 0;
    for (const unsigned char *s = (const unsigned char *)path; *s; ++s) hash = hash * 31 + *s;
    Component **bucket = &plan->index[hash % PLAN_BUCKETS];
    for (Component *c = *bucket; c; c = c->bucket) {
        if (strcmp(path, c->path)) continue;
        if (c->document == document) return c;
        fprintf(stderr, "mkdir: '%s' listed as both document and directory\n", path);
        errno = ENOTDIR;
        return NULL;
    }
    if (plan->count == PLAN_LIMIT) { errno = E2BIG; return NULL; }
    Component *c = calloc(1, sizeof(*c) + strlen(path) + 1);
    if (!c) { errno = ENOMEM; return NULL; }
    strcpy(c->path, path);
    c->document = document;
    c->parent = parent;
    if (parent && !document) parent->has_dirs = true;
    c->bucket = *bucket;
    *bucket = c;
    if (plan->last) plan->last->next = c;
    else plan->first = c;
    plan->last = c;
    ++plan->count;
    return c;
}

/* A NULL parent denotes /. Only the command-line base may contain redundant
 * separators or dot components. Never normalize away a parent traversal. */
static int plan_path(Plan *plan, const char *s, bool base, bool documents) {
    Component *parent = base ? NULL : plan->base;
    char path[PATH_CAP] = "";
    if (parent) strcpy(path, parent->path);
    size_t used = strlen(path);
    if (!base && (!*s || *s == '/')) return EINVAL;
    while (*s) {
        const char *end = s;
        while (*end && *end != '/') ++end;
        size_t len = end - s;
        bool last = !*end;
        if (!len || (len == 1 && *s == '.')) {
            if (!base) return EINVAL;
        } else {
            if (len == 2 && !strncmp(s, "..", 2)) return EINVAL;
            if (len >= NAME_CAP || used + 1 + len >= PATH_CAP) return ENAMETOOLONG;
            path[used++] = '/';
            memcpy(path + used, s, len);
            used += len;
            path[used] = 0;
            bool document = documents && last;
            Component *c = add_component(plan, parent, path, document);
            if (!c) return errno;
            if (base) c->anchor = true;
            if (!base && last) {
                Component *target = document ? parent : c;
                if (target) target->target = true;
            }
            parent = c;
        }
        if (last) break;
        s = end + 1;
        if (!base && !*s) return EINVAL;
    }
    if (base) plan->base = parent;
    return 0;
}

static int read_plan(Plan *plan, const char *file, bool documents) {
    bool stream = !strcmp(file, "-");
    int fd = stream ? STDIN_FILENO : open(file, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return errno;
    char buf[4096], record[PATH_CAP];
    size_t used = 0;
    int error = 0;
    while (!error) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { error = errno; break; }
        if (!n) {
            if (used) {
                fprintf(stderr, "mkdir: missing terminating NUL\n");
                error = EINVAL;
            }
            break;
        }
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i]) {
                if (used == sizeof(record) - 1) { error = ENAMETOOLONG; break; }
                record[used++] = buf[i];
                continue;
            }
            record[used] = 0;
            error = plan_path(plan, record, false, documents);
            if (error) break;
            ++plan->records;
            used = 0;
        }
    }
    if (!stream && close(fd) && !error) error = errno;
    return error;
}

static bool same_dir(const Component *c, const struct stat *st) {
    return S_ISDIR(st->st_mode) && c->dev == st->st_dev && c->ino == st->st_ino;
}

/* Reopen one component at a time. Keep the checked parent pinned through
 * mkdirat and fsync, with a constant descriptor budget even for deep trees. */
static int open_parent(Component *parent) {
    Component *chain[PATH_CAP / 2];
    size_t depth = 0;
    for (; parent; parent = parent->parent) chain[depth++] = parent;
    int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW;
    int fd = open("/", flags);
    while (fd >= 0 && depth) {
        Component *c = chain[--depth];
        int child = openat(fd, component_name(c), flags);
        struct stat st;
        int error = child < 0 || fstat(child, &st) ? errno : 0;
        close(fd);
        if (!error && !same_dir(c, &st)) error = EAGAIN;
        if (error) {
            if (child >= 0) close(child);
            errno = error;
            return -1;
        }
        fd = child;
    }
    return fd;
}

static int check_component(Plan *plan, Component *c, int fd, bool apply) {
    const char *name = component_name(c);
    struct stat st;
    bool found = !fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW);
    if (!found && errno != ENOENT) return errno;
    if (found && S_ISLNK(st.st_mode)) return ELOOP;
    if (c->document) {
        if (found && !S_ISREG(st.st_mode)) return S_ISDIR(st.st_mode) ? EISDIR : EEXIST;
        return 0;
    }
    if (found && !S_ISDIR(st.st_mode)) return ENOTDIR;
    if (apply) {
        if (c->exists) return found && same_dir(c, &st) ? 0 : EAGAIN;
        if (found) return EEXIST;
        if (mkdirat(fd, name, c->target ? final_mode : parent_mode)) return errno;
        c->created = true;
        ++plan->created;
        if (verbose) printf("mkdir: created directory '%s'\n", c->path);
        if (sync_parents) plan->status |= sync_parent(fd, c->path);
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) return errno;
        if (!S_ISDIR(st.st_mode)) return EAGAIN;
    } else if (!found) {
        ++plan->missing;
        return 0;
    } else if (!c->anchor || c == plan->base) {
        ++plan->existing;
    }
    c->exists = true;
    c->dev = st.st_dev;
    c->ino = st.st_ino;
    return 0;
}

static int walk_plan(Plan *plan, bool apply) {
    for (Component *c = plan->first; c; c = c->next) {
        /* No document could predate its newly created parent. In particular
         * don't require read access to an explicitly mode-000 leaf. */
        if (apply && c->document && c->parent && c->parent->created) continue;
        int error = 0;
        if (!apply && c->parent && !c->parent->exists) {
            if (!c->document) ++plan->missing;
        } else {
            int fd = open_parent(c->parent);
            if (fd < 0) error = errno;
            else {
                error = check_component(plan, c, fd, apply);
                close(fd);
            }
        }
        mode_t mode = c->target ? final_mode : parent_mode;
        if (!error && !apply && !c->exists && c->has_dirs && (mode & 0700) != 0700) {
            fprintf(stderr, "mkdir: mode %04o would prevent traversal or creation under '%s'\n",
                    (unsigned)mode, c->path);
            return FAILED;
        }
        if (error) {
            fprintf(stderr, "mkdir: %s '%s': %s (errno %d)\n",
                    c->document ? "document conflict at" : "cannot use directory", c->path, reason(error), error);
            return FAILED;
        }
    }
    return 0;
}

static int make_collection(const char *file, const char *base, bool documents, bool preview) {
    Plan *plan = calloc(1, sizeof(*plan));
    if (!plan) return fail(base, ENOMEM);
    char absolute[PATH_CAP];
    int error = 0;
    if (*base != '/') {
        if (!getcwd(absolute, sizeof(absolute))) error = errno;
        else {
            size_t n = strlen(absolute);
            if (!strcmp(base, ".")) base = absolute;
            else if (n + (n > 1) + strlen(base) >= sizeof(absolute)) error = ENAMETOOLONG;
            else {
                if (n > 1) absolute[n++] = '/';
                strcpy(absolute + n, base);
                base = absolute;
            }
        }
    }
    if (!error) error = plan_path(plan, base, true, false);
    if (error) plan->status = fail(base, error);
    else if ((error = read_plan(plan, file, documents))) {
        fprintf(stderr, "mkdir: manifest '%s', record %u: %s; nothing changed\n",
                file, plan->records + 1, reason(error));
        plan->status = FAILED;
    } else if (plan->records && walk_plan(plan, false)) {
        fprintf(stderr, "mkdir: preflight failed; nothing changed\n");
        plan->status = FAILED;
    } else if (preview) {
        for (Component *c = plan->first; plan->records && c; c = c->next)
            if (!c->document && !c->exists) printf("mkdir: would create directory '%s'\n", c->path);
        printf("mkdir: %u to create, %u existing\n", plan->missing, plan->existing);
    } else {
        if (plan->records && walk_plan(plan, true)) plan->status |= FAILED;
        if (verbose || plan->status)
            fprintf(plan->status ? stderr : stdout, "mkdir: %u created, %u existing, %u remaining%s\n",
                    plan->created, plan->existing, plan->missing - plan->created,
                    plan->status & FAILED ? "; fix the error and rerun the manifest" : "");
    }
    int status = plan->status;
    while (plan->first) {
        Component *next = plan->first->next;
        free(plan->first);
        plan->first = next;
    }
    free(plan);
    return status;
}

int main(int argc, char **argv) {
    const char *manifest = NULL, *base = NULL;
    bool preview = false, documents = false;
    mode_t mask = umask(0);
    final_mode = 0777 & ~mask;
    parent_mode = final_mode | 0300;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--")) { ++i; break; }
        const char *mode = NULL;
        if (!strcmp(arg, "--parents")) parents = true;
        else if (!strcmp(arg, "--verbose")) verbose = true;
        else if (!strcmp(arg, "--fsync")) sync_parents = true;
        else if (!strcmp(arg, "--dry-run")) preview = true;
        else if (!strcmp(arg, "--parents-only")) documents = true;
        else if (!strcmp(arg, "--files0-from") || !strncmp(arg, "--files0-from=", 14)) {
            if (manifest || (!arg[13] && ++i == argc)) goto usage;
            manifest = arg[13] ? arg + 14 : argv[i];
            if (!*manifest) goto usage;
        } else if (!strcmp(arg, "--base") || !strncmp(arg, "--base=", 7)) {
            if (base || (!arg[6] && ++i == argc)) goto usage;
            base = arg[6] ? arg + 7 : argv[i];
            if (!*base) goto usage;
        } else if (!strncmp(arg, "--mode=", 7)) mode = arg + 7;
        else {
            const char *s = arg + 1;
            if (!strcmp(arg, "--mode")) s = "m";
            while (*s) {
                char option = *s++;
                if (option == 'p') parents = true;
                else if (option == 'v') verbose = true;
                else if (option == 'm') {
                    if (!*s && ++i == argc) goto usage;
                    mode = *s ? s : argv[i];
                    break;
                } else goto usage;
            }
        }
        if (mode && !parse_mode(mode, mask)) {
            fprintf(stderr, "mkdir: invalid mode '%s'\n", mode);
            return FAILED;
        }
    }
    if (manifest) {
        if (!base && i + 1 == argc) base = argv[i++];
        if (i != argc) goto usage;
        return make_collection(manifest, base ? base : ".", documents, preview);
    }
    if (base || preview || documents || i == argc) goto usage;
    int status = 0;
    for (; i < argc; ++i) status |= make_path(argv[i]);
    return status;
usage:
    fprintf(stderr, "usage: mkdir [-pv] [-m mode] [--fsync] [--] directory...\n"
                    "       mkdir [-pv] [-m mode] [--fsync] [--dry-run] [--parents-only]\n"
                    "             --files0-from=FILE [--base=DIR | DIR]\n"
                    "  Read NUL-terminated relative paths (- for stdin) under DIR (default .).\n"
                    "  Create missing directories recursively; --parents-only skips document names.\n");
    return FAILED;
}
