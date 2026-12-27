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

#include "mkdir_collection.h"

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
