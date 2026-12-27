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

static uid_t uid = (uid_t)-1;
static gid_t gid = (gid_t)-1;
static bool recursive, no_dereference, verbose;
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

static bool parse_owner(char *owner) {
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

static void changed(const char *path, const struct stat *st, int result) {
    if (result < 0) report(path, errno);
    else if (verbose)
        printf("%s: %u:%u -> %u:%u\n", path, st->st_uid, st->st_gid,
               uid == (uid_t)-1 ? st->st_uid : uid,
               gid == (gid_t)-1 ? st->st_gid : gid);
}

static void visit(int parent, const char *name, const char *path, const Ancestor *chain) {
    bool follow = !no_dereference && (!recursive || traversal == 'L' ||
                                      (traversal == 'H' && !chain));
    int flags = follow ? 0 : AT_SYMLINK_NOFOLLOW;
    struct stat st;
    if (fstatat(parent, name, &st, flags) < 0) {
        report(path, errno);
        return;
    }
    if (!recursive || !S_ISDIR(st.st_mode)) {
        changed(path, &st, fchownat(parent, name, uid, gid, flags));
        return;
    }

    /* Check only active ancestors: a second operand or another branch
     * reaching the same directory is not a cycle. */
    for (const Ancestor *a = chain; a; a = a->parent) {
        if (a->dev == st.st_dev && a->ino == st.st_ino) {
            fprintf(stderr, "chown: %s: directory cycle\n", path);
            status = 1;
            return;
        }
    }
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | (follow ? 0 : O_NOFOLLOW));
    if (fd < 0) {
        int error = errno;
        report(path, error);
        if (error == EACCES) changed(path, &st, fchownat(parent, name, uid, gid, flags));
        return;
    }
    struct stat actual;
    if (fstat(fd, &actual) < 0) {
        report(path, errno);
        close(fd);
        return;
    }
    if (!S_ISDIR(actual.st_mode) || actual.st_dev != st.st_dev || actual.st_ino != st.st_ino) {
        fprintf(stderr, "chown: %s: directory changed during traversal\n", path);
        status = 1;
        close(fd);
        return;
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
        visit(fd, child, display, &here);
        free(display);
    }
    /* Keep access until all children are processed and change the pinned
     * directory even if its original name has since been replaced. */
    changed(path, &actual, fchown(fd, uid, gid));
    if ((dir ? closedir(dir) : close(fd)) < 0) report(path, errno);
}

int main(int argc, char **argv) {
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        const char *opt = argv[i++] + 1;
        if (!strcmp(opt, "-")) break;
        for (; *opt; ++opt) {
            switch (*opt) {
            case 'R': recursive = true; break;
            case 'h': no_dereference = true; break;
            case 'H': case 'L': case 'P': traversal = *opt; break;
            case 'v': verbose = true; break;
            default:
                fprintf(stderr, "chown: invalid option: -%c\n", *opt);
                return 1;
            }
        }
    }
    if (argc - i < 2) {
        fprintf(stderr, "Usage: chown [-Rhv] [-H|-L|-P] [--] OWNER[:[GROUP]]|:GROUP FILE...\n");
        return 1;
    }
    if (!parse_owner(argv[i++])) return 1;
    for (; i < argc; ++i) visit(AT_FDCWD, argv[i], argv[i], NULL);
    return status;
}
