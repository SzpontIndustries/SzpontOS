/*
 * SzpontOS - rm (Remove files or directories)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* VFS resolution and tree_op have narrower limits than libc PATH_MAX. */
enum { PATH_CAP = 256, NAME_CAP = 128, MAX_DEPTH = 64 };
static bool recursive, force, interactive, verbose, directories, durable, trash;

typedef struct entry {
    struct entry *parent, *next;
    file_version_t version;
    bool directory, linked, keep;
    char path[PATH_CAP];
} entry_t;

static int report(const char *action, const char *path, int error) {
    const char *reason;
    switch (error) {
    case EAGAIN: reason = "conflict: entry or parent changed"; break;
    case ENAMETOOLONG: reason = "path or component exceeds VFS limits"; break;
    case ELOOP: reason = "refusing to traverse a symbolic link"; break;
    case EOPNOTSUPP: reason = "filesystem does not support guarded removal"; break;
    default: reason = strerror(error); break;
    }
    fprintf(stderr, "rm: cannot %s '%s': %s\n", action, path, reason);
    return -1;
}

static bool same(const file_version_t *a, const file_version_t *b) {
    return a->filesystem && a->filesystem == b->filesystem && a->inode == b->inode &&
           a->generation == b->generation && a->changes == b->changes;
}

static int verify(const entry_t *e) {
    file_version_t now;
    if (szpont_lversion(e->path, &now)) return errno == ENOENT ? EAGAIN : errno;
    return same(&now, &e->version) ? 0 : EAGAIN;
}

static bool dot(const char *name) {
    return !strcmp(name, ".") || !strcmp(name, "..");
}

static bool fits(const char *path) {
    unsigned depth = 0;
    while (*path) {
        if (*path == '/') {
            ++path;
            continue;
        }
        const char *start = path;
        while (*path && *path != '/') ++path;
        if (path - start >= NAME_CAP || ++depth > MAX_DEPTH) return false;
    }
    return true;
}

/* lstat only protects the final component. Check search permission explicitly:
 * an inaccessible ancestor can otherwise look like a missing leaf to -f. */
static int check_prefixes(const char *path) {
    char prefix[PATH_CAP];
    strcpy(prefix, path);
    char *p = prefix + 1;
    for (;;) {
        while (*p == '/') ++p;
        while (*p && *p != '/') ++p;
        char saved = *p;
        *p = '\0';
        struct stat st;
        if (lstat(prefix, &st)) return errno;
        if (!S_ISDIR(st.st_mode)) return S_ISLNK(st.st_mode) ? ELOOP : ENOTDIR;
        if (access(prefix, X_OK)) return errno;
        if (!saved) return 0;
        *p++ = saved;
    }
}

static int confirm(const char *action, const char *path) {
    if (!interactive) return 1;
    if (fprintf(stderr, "rm: %s '%s'? [y/N] ", action, path) < 0 || fflush(stderr))
        return report("write prompt for", path, EIO);
    int first = fgetc(stdin), c = first;
    while (c != EOF && c != '\n') c = fgetc(stdin);
    if (ferror(stdin)) return report("read answer for", path, errno ? errno : EIO);
    return first == 'y' || first == 'Y';
}

static int inspect(entry_t *e, unsigned long inode) {
    struct stat st;
    if (szpont_lversion(e->path, &e->version)) return errno;
    if (lstat(e->path, &st)) return errno == ENOENT ? EAGAIN : errno;
    if (st.st_ino != e->version.inode || (inode && inode != st.st_ino)) return EAGAIN;
    if (e->version.filesystem != e->parent->version.filesystem) return EXDEV;
    e->directory = S_ISDIR(st.st_mode);
    e->linked = !e->directory && st.st_nlink > 1;
    return verify(e);
}

static int read_children(entry_t *e, entry_t **pending) {
    int fd = open(e->path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) return report("open directory", e->path, errno);
    DIR *dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        return report("open directory stream", e->path, ENOMEM);
    }
    file_version_t opened;
    int error = fversion(fd, &opened) ? errno : 0;
    if (!error && !same(&opened, &e->version)) error = EAGAIN;
    while (!error) {
        errno = 0;
        struct dirent *d = readdir(dir);
        if (!d) {
            if (errno == EINTR) continue;
            error = errno;
            break;
        }
        if (dot(d->d_name)) continue;
        if (!d->d_name[0] || strchr(d->d_name, '/')) {
            error = EIO;
            break;
        }
        entry_t *child = calloc(1, sizeof(*child));
        if (!child) {
            error = ENOMEM;
            break;
        }
        int n = snprintf(child->path, PATH_CAP, "%s/%s", e->path, d->d_name);
        if (n < 0 || n >= PATH_CAP || !fits(child->path)) {
            free(child);
            error = ENAMETOOLONG;
            break;
        }
        child->parent = e;
        child->next = *pending;
        *pending = child;
        error = inspect(child, d->d_ino);
        if (error) {
            closedir(dir);
            return report("inspect", child->path, error == ENOENT ? EAGAIN : error);
        }
    }
    if (closedir(dir) && !error) return report("close directory", e->path, errno);
    if (!error) error = verify(e);
    return error ? report("read directory", e->path, error) : 0;
}

static int verify_chain(const entry_t *p) {
    for (; p; p = p->parent) {
        int error = p->parent ? 0 : check_prefixes(p->path);
        if (!error) error = verify(p);
        if (error) return error;
    }
    return 0;
}

/* Only retry an epoch mismatch, with the original snapshot and descriptor.
 * A transport or storage error may have happened after the unlink. */
static int guarded_remove(entry_t *e, int fd, bool *uncertain) {
    for (int attempt = 0; attempt < 8; ++attempt) {
        unsigned long epoch = szpont_tree_epoch();
        if (!epoch) return EOPNOTSUPP;
        int error = verify_chain(e);
        if (error) return error;
        if (fd >= 0) {
            file_version_t opened;
            if (fversion(fd, &opened)) return errno;
            if (!same(&opened, &e->parent->version)) return EAGAIN;
        }
        if (!szpont_publish_tree(e->path, NULL, &e->version, &e->parent->version, epoch)) return 0;
        error = errno;
        if (error == ENOENT) return EAGAIN;
        *uncertain = error == EIO || error == EINTR || error == ENOTRECOVERABLE;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) return error;
    }
    return EAGAIN;
}

/* ENOENT alone could mean a missing ancestor. Require the named parent and
 * the pinned directory to agree on exactly one change in a stable view. */
static int reconcile(const entry_t *e, int fd, bool *removed) {
    const entry_t *parent = e->parent;
    for (int attempt = 0; attempt < 8; ++attempt) {
        unsigned long epoch = szpont_tree_epoch();
        if (!epoch) return EOPNOTSUPP;
        file_version_t leaf, named, opened, expected = parent->version;
        int error = parent->parent ? verify_chain(parent->parent) : check_prefixes(parent->path);
        if (!error && szpont_lversion(parent->path, &named)) error = errno;
        if (!error && fd >= 0 && fversion(fd, &opened)) error = errno;
        if (!error && fd >= 0 && !same(&named, &opened)) error = EAGAIN;
        bool absent = false;
        if (!error) {
            if (szpont_lversion(e->path, &leaf)) {
                if (errno != ENOENT) error = errno;
                else {
                    absent = true;
                    ++expected.changes;
                }
            } else if (!same(&leaf, &e->version)) error = EAGAIN;
            if (!error && !same(&named, &expected)) error = EAGAIN;
        }
        if (epoch != szpont_tree_epoch()) continue;
        if ((error == EINTR || error == EIO) && attempt < 7) continue;
        if (error) return error == ENOENT ? EAGAIN : error;
        *removed = absent;
        return 0;
    }
    return EAGAIN;
}

static int erase(entry_t *e) {
    int fd = -1;
    if (durable) {
        fd = open(e->parent->path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (fd < 0) {
            int error = errno;
            if (error == ENOENT || error == ENOTDIR || error == ELOOP) error = EAGAIN;
            return report("open parent of", e->path, error);
        }
    }

    bool uncertain = false;
    int error = guarded_remove(e, fd, &uncertain);
    bool removed = !error;
    int check = uncertain ? reconcile(e, fd, &removed) : 0;
    int sync_error = 0;
    if (fd >= 0) {
        /* Flush even if inspection failed after a possible mutation. Never
         * reopen by name: a replacement must not receive this barrier. */
        if (removed || check) {
            if (fsync(fd)) sync_error = errno;
            else if (!check) {
                bool absent = false;
                check = reconcile(e, fd, &absent);
                if (!check && !absent) check = EAGAIN;
            }
        }
        if (close(fd) && !sync_error) sync_error = errno;
    }
    if (removed) {
        ++e->parent->version.changes;
        /* Unlink also advances the inode shared by remaining hard links. */
        if (e->linked)
            for (entry_t *p = e->next; p; p = p->next)
                if (same(&p->version, &e->version)) ++p->version.changes;
        if (sync_error)
            fprintf(stderr, "rm: removed '%s', but durability unconfirmed (fsync parent '%s'): %s\n",
                    e->path, e->parent->path, strerror(sync_error));
    }
    if (check) return report("confirm removal of", e->path, check);
    if (!removed) return report(e->directory ? "remove directory" : "remove", e->path, error);
    return sync_error ? -1 : 0;
}

static int remove_tree(entry_t *root) {
    /* Snapshot before mutating: getdents indexes shift on every removal.
     * Reversing preorder also keeps each parent alive until its last child. */
    entry_t *pending = root, *order = NULL;
    int status = 0;
    while (pending) {
        entry_t *e = pending;
        pending = e->next;
        e->next = order;
        order = e;
        if (status || !recursive || !e->directory) continue;
        int answer = confirm("descend into directory", e->path);
        if (answer < 0) status = -1;
        else if (!answer) e->keep = true;
        else status = read_children(e, &pending);
    }
    bool complete = !status;
    while (order) {
        entry_t *e = order;
        order = e->next;
        if (complete && !e->keep) {
            int answer = confirm(e->directory ? "remove directory" : "remove", e->path);
            if (answer <= 0) {
                e->keep = true;
                if (answer < 0) status = -1;
            } else {
                if (erase(e)) {
                    status = -1;
                    e->keep = true;
                } else if (verbose && printf("removed %s'%s'\n", e->directory ? "directory " : "", e->path) < 0)
                    status = report("write result for", e->path, EIO);
            }
        }
        if (e->keep) e->parent->keep = true;
        if (e != root) free(e);
    }
    return status;
}

#include "rm_trash.h"

static int inspect_operand(const char *arg, entry_t *out, entry_t *dir) {
    entry_t parent = {0}, root = {.parent = &parent};
    if (!*arg) return force ? 0 : report("remove", arg, ENOENT);
    char cwd[PATH_CAP] = "";
    if (*arg != '/') {
        if (!getcwd(cwd, sizeof(cwd))) return report("resolve", arg, errno);
        if (cwd[0] != '/') return report("resolve", arg, EIO);
    }
    int n = snprintf(root.path, PATH_CAP, "%s%s%s", cwd, *cwd && strcmp(cwd, "/") ? "/" : "", arg);
    if (n <= 0 || n >= PATH_CAP || !fits(root.path)) return report("remove", arg, ENAMETOOLONG);
    bool trailing = root.path[n - 1] == '/';
    while (n > 1 && root.path[n - 1] == '/') root.path[--n] = '\0';
    char *slash = strrchr(root.path, '/');
    if (!slash || !slash[1] || dot(slash + 1)) {
        fprintf(stderr, "rm: refusing to remove '%s'\n", arg);
        return -1;
    }
    memcpy(parent.path, root.path, slash == root.path ? 1 : (size_t)(slash - root.path));
    /* A trailing slash would force traversal before O_NOFOLLOW applies. */
    size_t len = strlen(parent.path);
    while (len > 1 && parent.path[len - 1] == '/') parent.path[--len] = '\0';
    int error = check_prefixes(parent.path);
    if (!error && szpont_lversion(parent.path, &parent.version)) error = errno;
    if (!error) error = inspect(&root, 0);
    if (error == ENOENT && force) return 0;
    if (!error) error = verify(&parent);
    if (error) return report("inspect", arg, error);
    if (trailing && !root.directory) return report("remove", arg, ENOTDIR);
    *dir = parent;
    root.parent = dir;
    *out = root;
    return 0;
}

#include "rm_trash_batch.h"

static int remove_operand(const char *arg) {
    entry_t parent, root = {0};
    if (inspect_operand(arg, &root, &parent)) return -1;
    if (!root.parent) return 0;
    if (trash) return trash_operand(&root);
    if (root.directory && !recursive && !directories) return report("remove", arg, EISDIR);
    return remove_tree(&root);
}

static int usage(void) {
    fprintf(stderr, "Usage: rm [-fiRrdv] [--fsync] [--trash] [--] file...\n"
                    "       rm --trash [--dry-run] [-v] --files0-from=FILE\n"
                    "       FILE: NUL-terminated paths (- for stdin), up to 4096 paths / 512 KiB\n"
                    "       rm --trash-list\n"
                    "       rm --trash-contents [--ids0]\n"
                    "       rm --trash-restore ID [DIRECTORY]\n"
                    "       rm --trash-restore [--dry-run] [--skip-conflicts] [-v] --ids0-from=FILE [DIRECTORY]\n"
                    "       --ids0 writes NUL-terminated IDs; use FILE=- for stdin (up to 4096 IDs).\n"
                    "       --skip-conflicts leaves occupied and competing names in Trash.\n"
                    "       Nested targets require separate restores, parent first.\n"
                    "       rm --trash-resume ID... | rm --trash-rollback ID...\n"
                    "Rollback cancels reservations; published moves are only synced.\n");
    return 1;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--trash-list"))
        return argc == 2 ? recover_operations(LIST, 0, NULL) : usage();
    if (argc > 1 && !strcmp(argv[1], "--trash-contents")) {
        if (argc == 2) return trash_contents(false);
        if (argc == 3 && !strcmp(argv[2], "--ids0")) return trash_contents(true);
        return usage();
    }
    if (argc > 1 && !strcmp(argv[1], "--trash-restore")) {
        if ((argc == 3 || argc == 4) && valid_id(argv[2]))
            return trash_restore(argv[2], argc == 4 ? argv[3] : NULL);
        const char *file = NULL, *destination = NULL;
        bool preview = false, skip_conflicts = false, options = true;
        for (int i = 2; i < argc; ++i) {
            const char *arg = argv[i];
            if (options && !strcmp(arg, "--")) options = false;
            else if (options && !strcmp(arg, "--dry-run")) preview = true;
            else if (options && !strcmp(arg, "--skip-conflicts")) skip_conflicts = true;
            else if (options && (!strcmp(arg, "-v") || !strcmp(arg, "--verbose"))) verbose = true;
            else if (options && !strncmp(arg, "--ids0-from=", 12)) {
                if (file || !arg[12]) return usage();
                file = arg + 12;
            } else if (!destination && (!options || *arg != '-')) destination = arg;
            else return usage();
        }
        return file ? trash_restore_batch(file, destination, preview, skip_conflicts) : usage();
    }
    if (argc > 1 && (!strcmp(argv[1], "--trash-resume") || !strcmp(argv[1], "--trash-rollback"))) {
        if (argc < 3) return usage();
        for (int i = 2; i < argc; ++i) if (!valid_id(argv[i])) return usage();
        return recover_operations(!strcmp(argv[1], "--trash-resume") ? RESUME : ROLLBACK, argc - 2, argv + 2);
    }
    int count = 0, status = 0;
    bool options = true, preview = false;
    const char *list = NULL;
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!options || arg[0] != '-' || !arg[1]) {
            argv[count++] = argv[i];
            continue;
        }
        if (!strcmp(arg, "--")) {
            options = false;
            continue;
        }
        if (!strcmp(arg, "--fsync")) {
            durable = true;
            continue;
        }
        if (!strcmp(arg, "--trash")) {
            trash = true;
            continue;
        }
        if (!strcmp(arg, "--dry-run") || !strcmp(arg, "--trash-preview") || !strcmp(arg, "--preview")) {
            preview = true;
            continue;
        }
        if (!strncmp(arg, "--files0-from=", 14)) {
            if (list || !arg[14]) return usage();
            list = arg + 14;
            continue;
        }
        const char *flags = arg + 1;
        if (!strcmp(arg, "--recursive")) flags = "r";
        else if (!strcmp(arg, "--force")) flags = "f";
        else if (!strcmp(arg, "--interactive")) flags = "i";
        else if (!strcmp(arg, "--verbose")) flags = "v";
        else if (!strcmp(arg, "--dir")) flags = "d";
        for (; *flags; ++flags) {
            switch (*flags) {
            case 'r': case 'R': recursive = true; break;
            case 'd': directories = true; break;
            case 'v': verbose = true; break;
            case 'f': force = true; interactive = false; break;
            case 'i': interactive = true; force = false; break;
            default:
                fprintf(stderr, "rm: invalid option '%s'\n", arg);
                return usage();
            }
        }
    }
    if (list || preview) {
        if (!list || !trash || count || interactive || force || recursive || directories) return usage();
        return trash_batch(list, preview);
    }
    if (!count && !force) {
        fprintf(stderr, "rm: missing operand\n");
        return 1;
    }
    for (int i = 0; i < count; ++i)
        if (remove_operand(argv[i])) status = 1;
    if (verbose && (fflush(stdout) || ferror(stdout))) {
        fprintf(stderr, "rm: cannot write standard output\n");
        status = 1;
    }
    return status;
}
