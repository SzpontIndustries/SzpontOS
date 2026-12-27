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
#include <unistd.h>

typedef struct {
    uid_t uid;
    gid_t gid;
} Ownership;

static Ownership target = { (uid_t)-1, (gid_t)-1 };
static Ownership from = { (uid_t)-1, (gid_t)-1 };
static bool recursive, no_dereference, verbose, changes, dry_run;
static char traversal = 'P';
static int status;

static void report(const char *path, int error) {
    fprintf(stderr, "chown: %s: %s\n", path, strerror(error));
    status = 1;
}

/* Both IDs are unsigned 32-bit values. The all-ones value is reserved
 * for a field that the caller wants to leave unchanged. */
static bool parse_id(const char *text, uint32_t *id) {
    if (!*text) return false;
    uint32_t value = 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9') return false;
        unsigned digit = *text - '0';
        if (value > (UINT32_MAX - 1 - digit) / 10) return false;
        value = value * 10 + digit;
    }
    *id = value;
    return true;
}

static bool parse_owner(char *owner, Ownership *out) {
    uid_t uid = (uid_t)-1;
    gid_t gid = (gid_t)-1;
    char *group = strchr(owner, ':');
    if (group) *group++ = '\0';
    if ((!*owner && (!group || !*group)) || (group && strchr(group, ':'))) {
        fprintf(stderr, "chown: invalid ownership specification\n");
        return false;
    }

    if (*owner) {
        struct passwd *pw = getpwnam(owner);
        if (pw) uid = pw->pw_uid;
        if ((!pw && !parse_id(owner, &uid)) || uid == (uid_t)-1) {
            fprintf(stderr, "chown: invalid user: '%s'\n", owner);
            return false;
        }
        if (group && !*group) {
            if (!pw) pw = getpwuid(uid);
            if (!pw || pw->pw_gid == (gid_t)-1) {
                fprintf(stderr, "chown: no primary group for '%s'\n", owner);
                return false;
            }
            gid = pw->pw_gid;
        }
    }
    if (group && *group) {
        struct group *gr = getgrnam(group);
        if (gr) gid = gr->gr_gid;
        if ((!gr && !parse_id(group, &gid)) || gid == (gid_t)-1) {
            fprintf(stderr, "chown: invalid group: '%s'\n", group);
            return false;
        }
    }
    *out = (Ownership){ uid, gid };
    return true;
}

typedef struct ancestor {
    dev_t dev;
    ino_t ino;
    const struct ancestor *parent;
} Ancestor;

/* Only diagnostics use a concatenated path. All descendant lookups are
 * relative to the open directory containing the entry. */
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

typedef struct {
    int parent, flags;
    const char *name, *path;
    struct stat entry, expected;
} Object;

static bool same_object(const char *path, const struct stat *expected, const struct stat *st) {
    if (expected->st_dev == st->st_dev && expected->st_ino == st->st_ino &&
        !((expected->st_mode ^ st->st_mode) & S_IFMT)) return true;
    fprintf(stderr, "chown: %s: object changed during traversal\n", path);
    status = 1;
    return false;
}

static bool matches(const struct stat *st) {
    return (from.uid == (uid_t)-1 || from.uid == st->st_uid) &&
           (from.gid == (gid_t)-1 || from.gid == st->st_gid);
}

static void skipped(const char *path, const struct stat *st, const char *reason) {
    if (verbose || dry_run)
        printf("%s: skipped (%s), %u:%u\n", path, reason, st->st_uid, st->st_gid);
}

/* Recheck both the directory entry and any followed target after descent.
 * Read ownership last from the pinned object, not the traversal snapshot. */
static void apply(const Object *obj, int fd) {
    struct stat st;
    if (fstatat(obj->parent, obj->name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
        report(obj->path, errno);
        return;
    }
    if (!same_object(obj->path, &obj->entry, &st)) return;
    if (!obj->flags && fstatat(obj->parent, obj->name, &st, 0) < 0) {
        report(obj->path, errno);
        return;
    }
    if (!same_object(obj->path, &obj->expected, &st)) return;
    if (fd >= 0) {
        if (fstat(fd, &st) < 0) {
            report(obj->path, errno);
            return;
        }
        if (!same_object(obj->path, &obj->expected, &st)) return;
    }
    if (!matches(&obj->expected) || !matches(&st)) {
        skipped(obj->path, &st, "--from mismatch");
        return;
    }
    uid_t uid = target.uid == (uid_t)-1 ? st.st_uid : target.uid;
    gid_t gid = target.gid == (gid_t)-1 ? st.st_gid : target.gid;
    bool different = uid != st.st_uid || gid != st.st_gid;
    if (!dry_run) {
        int rc = fd >= 0 ? fchown(fd, target.uid, target.gid) :
            fchownat(obj->parent, obj->name, target.uid, target.gid, obj->flags);
        if (rc < 0) {
            report(obj->path, errno);
            return;
        }
    }
    if (!different) {
        if (dry_run || verbose) printf("%s: unchanged %u:%u\n", obj->path, uid, gid);
    } else if (dry_run || verbose || changes) {
        printf("%s: %s %u:%u -> %u:%u\n", obj->path, dry_run ? "would change" : "changed",
               st.st_uid, st.st_gid, uid, gid);
    }
}

static void visit(int parent, const char *name, const char *path, ino_t ino, const Ancestor *chain) {
    bool follow = !no_dereference && (!recursive || traversal == 'L' ||
                                      (traversal == 'H' && !chain));
    Object obj = { .parent = parent, .name = name, .path = path, .flags = AT_SYMLINK_NOFOLLOW };
    if (fstatat(parent, name, &obj.entry, AT_SYMLINK_NOFOLLOW) < 0) {
        report(path, errno);
        return;
    }
    /* A mount point can legitimately differ from its parent filesystem's dirent. */
    if (chain && chain->dev == obj.entry.st_dev && ino && ino != obj.entry.st_ino) {
        fprintf(stderr, "chown: %s: object changed during lookup\n", path);
        status = 1;
        return;
    }
    obj.expected = obj.entry;
    if (follow && S_ISLNK(obj.entry.st_mode)) {
        obj.flags = 0;
        if (fstatat(parent, name, &obj.expected, 0) < 0) {
            report(path, errno);
            return;
        }
    }
    bool directory = S_ISDIR(obj.expected.st_mode);
    if (!(recursive && directory) && !matches(&obj.expected)) {
        skipped(path, &obj.expected, "--from mismatch");
        return;
    }
    /* SzpontOS cannot open a symlink itself; opening devices may have side effects. */
    if (!directory && !S_ISREG(obj.expected.st_mode)) {
        apply(&obj, -1);
        return;
    }
    int flags = O_NONBLOCK | O_NOCTTY | O_CLOEXEC;
    if (obj.flags) flags |= O_NOFOLLOW;
    if (directory) flags |= O_DIRECTORY;
    int fd = openat(parent, name, O_RDONLY | flags);
    if (fd < 0 && errno == EACCES && !directory && !dry_run)
        fd = openat(parent, name, O_WRONLY | flags);
    if (fd < 0) {
        report(path, errno);
        return;
    }
    if (!recursive || !directory) {
        apply(&obj, fd);
        if (close(fd) < 0) report(path, errno);
        return;
    }
    struct stat actual;
    if (fstat(fd, &actual) < 0) {
        report(path, errno);
        close(fd);
        return;
    }
    if (!same_object(path, &obj.expected, &actual)) {
        close(fd);
        return;
    }
    for (const Ancestor *a = chain; a; a = a->parent) {
        if (a->dev == actual.st_dev && a->ino == actual.st_ino) {
            fprintf(stderr, "chown: %s: directory cycle\n", path);
            status = 1;
            close(fd);
            return;
        }
    }

    Ancestor here = { actual.st_dev, actual.st_ino, chain };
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
        visit(fd, child, display, entry->d_ino, &here);
        free(display);
    }
    apply(&obj, fd);
    if ((dir ? closedir(dir) : close(fd)) < 0) report(path, errno);
}

int main(int argc, char **argv) {
    int i = 1;
    const char *reference = NULL;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        char *opt = argv[i++] + 1;
        if (!strcmp(opt, "-")) break;
        if (*opt == '-') {
            if (!strncmp(opt, "-reference=", 11)) reference = opt + 11;
            else if (!strncmp(opt, "-from=", 6)) {
                if (!parse_owner(opt + 6, &from)) return 1;
            } else if (!strcmp(opt, "-dry-run")) dry_run = true;
            else if (!strcmp(opt, "-changes")) { changes = true; verbose = false; }
            else {
                fprintf(stderr, "chown: invalid option: -%s\n", opt);
                return 1;
            }
            continue;
        }
        for (; *opt; ++opt) {
            switch (*opt) {
            case 'R': recursive = true; break;
            case 'h': no_dereference = true; break;
            case 'H': case 'L': case 'P': traversal = *opt; break;
            case 'v': verbose = true; changes = false; break;
            case 'c': changes = true; verbose = false; break;
            default:
                fprintf(stderr, "chown: invalid option: -%c\n", *opt);
                return 1;
            }
        }
    }
    if (argc - i < (reference ? 1 : 2)) {
        fprintf(stderr, "Usage: chown [-Rhv] [-H|-L|-P] [-c|--changes] [--dry-run] "
                        "[--from=OWNER[:GROUP]|--from=:GROUP] "
                        "{--reference=FILE | [--] OWNER[:[GROUP]]|:GROUP} FILE...\n");
        return 1;
    }
    if (reference) {
        struct stat st;
        if (!*reference || stat(reference, &st) < 0) {
            fprintf(stderr, "chown: reference '%s': %s\n", reference, strerror(*reference ? errno : ENOENT));
            return 1;
        }
        if (st.st_uid == (uid_t)-1 || st.st_gid == (gid_t)-1) {
            fprintf(stderr, "chown: invalid ownership on reference '%s'\n", reference);
            return 1;
        }
        target = (Ownership){ st.st_uid, st.st_gid };
    } else if (!parse_owner(argv[i++], &target)) return 1;
    for (; i < argc; ++i) visit(AT_FDCWD, argv[i], argv[i], 0, NULL);
    return status;
}
