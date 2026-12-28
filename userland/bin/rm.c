/*
 * SzpontOS - rm (Remove files or directories)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

/* VFS resolution and tree_op have narrower limits than libc PATH_MAX. */
enum { PATH_CAP = 256, NAME_CAP = 128, MAX_DEPTH = 64 };
static bool recursive, force, interactive, verbose, directories, durable, trash;

typedef struct entry {
    struct entry *parent, *next;
    file_version_t version;
    const file_version_t *ancestors;
    size_t base_length;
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

static bool identity(file_version_t a, file_version_t b) {
    a.changes = b.changes;
    return same(&a, &b);
}

/* Project ancestors may gain or lose siblings during the batch. Check their
 * identities, leaving the stricter change counter check to the direct parent.
 * This also runs inside the epoch guarded by szpont_publish_tree. */
static int verify_ancestors(const entry_t *src) {
    char path[PATH_CAP];
    strcpy(path, src->path);
    const file_version_t *expected = src->ancestors;
    char *base = path + src->base_length;
    for (char *end = base; end;) {
        char saved = *end;
        *end = 0;
        if (end == base) {
            int error = check_prefixes(path);
            if (error) return error;
        }
        file_version_t v;
        if (szpont_lversion(path, &v)) return errno;
        if (!identity(v, *expected++)) return EAGAIN;
        *end = saved;
        end = strchr(end + 1, '/');
    }
    return 0;
}

static int verify_chain(const entry_t *p) {
    if (p->ancestors) {
        int error = verify_ancestors(p);
        if (error) return error;
    }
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

/* SzpontOS - private Szponter Trash support for rm */

typedef struct {
    char volume[PATH_CAP], shared[PATH_CAP];
    entry_t root, files, info;
} trash_t;

static void parent_path(char *path) {
    char *slash = strrchr(path, '/');
    if (slash == path) ++slash;
    *slash = '\0';
}

/* Szponter rejects empty and dot components when restoring. Only normalize
 * operands after rm has checked every original prefix without following links. */
static void normalize(char *path) {
    char input[PATH_CAP];
    strcpy(input, path);
    strcpy(path, "/");
    char *save = NULL;
    for (char *p = strtok_r(input, "/", &save); p; p = strtok_r(NULL, "/", &save)) {
        if (!strcmp(p, "..")) parent_path(path);
        else if (strcmp(p, ".")) {
            if (path[1]) strcat(path, "/");
            strcat(path, p);
        }
    }
}

static bool inside(const char *path, const char *root) {
    size_t n = strlen(root);
    return !strncmp(path, root, n) && (!path[n] || path[n] == '/');
}

static bool reserved(const char *path) {
    for (const char *p = path; (p = strstr(p, "/.Trash")); ) {
        p += 7;
        if (*p == '-' && p[1] >= '0' && p[1] <= '9') {
            ++p;
            while (*p >= '0' && *p <= '9') ++p;
        }
        if (!*p || *p == '/') return true;
    }
    return false;
}

static int join_path(char *out, const char *base, const char *name) {
    int n = snprintf(out, PATH_CAP, "%s/%s", base[1] ? base : "", name);
    return n < 0 || n >= PATH_CAP || !fits(out) ? ENAMETOOLONG : 0;
}

/* Probe the deepest existing ancestor of the data directory. During setup,
 * count our own mkdir in the source parent, never refresh its snapshot. */
static int walk_directory(entry_t *dir, const char *private_root, entry_t *source_parent) {
    char prefix[PATH_CAP] = "/";
    for (const char *p = dir->path + 1; *p;) {
        const char *end = strchr(p, '/');
        if (!end) end = p + strlen(p);
        size_t len = end - dir->path;
        memcpy(prefix, dir->path, len);
        prefix[len] = 0;
        struct stat st;
        if (lstat(prefix, &st)) {
            if (errno != ENOENT) return errno;
            if (!private_root) {
                parent_path(prefix);
                break;
            }
            if (!source_parent) return ENOENT;
            if (!mkdir(prefix, 0700)) {
                char parent[PATH_CAP];
                strcpy(parent, prefix);
                parent_path(parent);
                /* A batch can have several snapshots of this same parent. */
                for (entry_t *p = source_parent; p; p = p->next)
                    if (!strcmp(parent, p->path)) ++p->version.changes;
                int fd = open(parent, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
                if (fd < 0) return errno;
                int error = fsync(fd) ? errno : 0;
                if (close(fd) && !error) error = errno;
                if (error) return error;
            } else if (errno != EEXIST) return errno;
            if (lstat(prefix, &st)) return errno;
        }
        if (!S_ISDIR(st.st_mode)) return S_ISLNK(st.st_mode) ? ELOOP : ENOTDIR;
        if (private_root && inside(prefix, private_root) &&
            (st.st_uid != geteuid() || (st.st_mode & 0777) != 0700)) return EACCES;
        p = *end ? end + 1 : end;
    }
    file_version_t version;
    if (szpont_lversion(prefix, &version)) return errno;
    if (private_root && !source_parent) return same(&version, &dir->version) ? 0 : EAGAIN;
    dir->version = version;
    return 0;
}

static int check_shared(const trash_t *t, unsigned long fs) {
    if (!*t->shared) return 0;
    int error = check_prefixes(t->shared);
    if (error) return error;
    struct stat st;
    file_version_t version;
    if (lstat(t->shared, &st) || szpont_lversion(t->shared, &version)) return errno;
    if (version.filesystem != fs) return EXDEV;
    if (!S_ISDIR(st.st_mode) || !(st.st_mode & S_ISVTX) || (st.st_uid && st.st_uid != geteuid()))
        return EACCES;
    return 0;
}

static int open_trash(trash_t *t, entry_t *src) {
    int error = join_path(t->files.path, t->root.path, "files");
    if (!error) error = join_path(t->info.path, t->root.path, "info");
    if (!error) error = check_shared(t, src->version.filesystem);
    /* Snapshot root last: creation of files and info changes its version. */
    entry_t *dirs[] = {&t->files, &t->info, &t->root};
    for (int i = 0; !error && i < 3; ++i) {
        error = walk_directory(dirs[i], t->root.path, src->parent);
        if (!error && dirs[i]->version.filesystem != src->version.filesystem) error = EXDEV;
    }
    return error;
}

static int xdg_path(char *path, const char *variable, const char *fallback) {
    const char *base = getenv(variable);
    bool xdg = base && *base == '/';
    if (!xdg) {
        base = getenv("HOME");
        if (!base || *base != '/') {
            struct passwd *pw = getpwuid(getuid());
            base = pw && pw->pw_dir && *pw->pw_dir == '/' ? pw->pw_dir : "/";
        }
    }
    if (strlen(base) >= PATH_CAP) return ENAMETOOLONG;
    char home[PATH_CAP];
    strcpy(home, base);
    normalize(home);
    if (!xdg) return join_path(path, home, fallback);
    strcpy(path, home);
    return fits(path) ? 0 : ENAMETOOLONG;
}

static int select_trash(trash_t *t, entry_t *src) {
    entry_t data = {0};
    if (xdg_path(data.path, "XDG_DATA_HOME", ".local/share")) return ENAMETOOLONG;
    if (join_path(t->root.path, data.path, "Trash")) return ENAMETOOLONG;
    if (reserved(src->path) || inside(src->path, t->root.path) || inside(t->root.path, src->path))
        return EINVAL;
    unsigned long fs = src->version.filesystem;
    int error = walk_directory(&data, NULL, NULL);
    if (!error && data.version.filesystem == fs) return open_trash(t, src);
    if (error && error != ENOTSUP) return error;

    strcpy(t->volume, src->parent->path);
    while (t->volume[1]) {
        char parent[PATH_CAP];
        strcpy(parent, t->volume);
        parent_path(parent);
        file_version_t v;
        if (szpont_lversion(parent, &v)) {
            if (errno == ENOTSUP) break;
            return errno;
        }
        if (v.filesystem != fs) break;
        strcpy(t->volume, parent);
    }
    char name[32];
    snprintf(name, sizeof(name), "%u", (unsigned)geteuid());
    error = join_path(t->shared, t->volume, ".Trash");
    if (!error) error = join_path(t->root.path, t->shared, name);
    if (!error) error = open_trash(t, src);
    if (!error || error == EIO || error == EROFS || error == ENOSPC) return error;
    t->shared[0] = 0;
    snprintf(name, sizeof(name), ".Trash-%u", (unsigned)geteuid());
    error = join_path(t->root.path, t->volume, name);
    return error ? error : open_trash(t, src);
}

static int trash_record(const char *path, char *data, size_t cap) {
    time_t now = time(NULL);
    struct tm local;
    char date[32];
    if (now == (time_t)-1 || !localtime_r(&now, &local) ||
        strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", &local) != 19) return EIO;
    static const char hex[] = "0123456789ABCDEF";
    char encoded[PATH_CAP * 3], *out = encoded;
    while (*path) {
        unsigned char c = *path++;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || strchr("/-._~", c)) *out++ = c;
        else {
            *out++ = '%';
            *out++ = hex[c >> 4];
            *out++ = hex[c & 15];
        }
    }
    *out = 0;
    int n = snprintf(data, cap, "[Trash Info]\nPath=%s\nDeletionDate=%s\n", encoded, date);
    return n < 0 || (size_t)n >= cap ? EIO : 0;
}

static int reserve_candidate(trash_t *t, const char *name, char *dst, entry_t *record, unsigned *next) {
    const char ext[] = ".trashinfo";
    size_t room = PATH_CAP - strlen(t->info.path) - 1;
    if (room > NAME_CAP) room = NAME_CAP;
    if (room <= sizeof(ext)) return ENAMETOOLONG;
    room -= sizeof(ext);
    while (*next < 10000) {
        unsigned i = (*next)++;
        char leaf[NAME_CAP], suffix[16] = "";
        if (i) snprintf(suffix, sizeof(suffix), ".%u", i);
        if (strlen(suffix) >= room) break;
        size_t len = strlen(name);
        if (len > room - strlen(suffix)) len = room - strlen(suffix);
        while (len && (name[len] & 0xc0) == 0x80) --len;
        memcpy(leaf, name, len);
        strcpy(leaf + len, suffix);
        if (!*leaf || dot(leaf)) continue;
        int error = join_path(dst, t->files.path, leaf);
        strcat(leaf, ext);
        if (!error) error = join_path(record->path, t->info.path, leaf);
        if (error) return error;
        struct stat st;
        if (!lstat(dst, &st)) continue;
        if (errno != ENOENT) return errno;
        if (!lstat(record->path, &st)) continue;
        return errno == ENOENT ? 0 : errno;
    }
    return EEXIST;
}

static int reserve_info(trash_t *t, const char *name, char *dst, entry_t *record) {
    unsigned next = 0;
    return reserve_candidate(t, name, dst, record, &next);
}

static int write_info(int fd, entry_t *record, trash_t *t, const char *data) {
    struct stat st;
    file_version_t v;
    if (fversion(fd, &v) || fstat(fd, &st)) return errno;
    if (v.changes || v.filesystem != t->info.version.filesystem || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077)) return EAGAIN;
    record->version = v;
    if (!(st.st_mode & 0400)) return EACCES;
    int error = walk_directory(&t->info, t->root.path, NULL);
    if (!error) error = verify(record);
    if (error) return error;
    size_t left = strlen(data);
    while (left) {
        ssize_t n = write(fd, data, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? errno : EIO;
        ++record->version.changes;
        data += n;
        left -= n;
    }
    if (fsync(fd) || fversion(fd, &v)) return errno;
    return same(&v, &record->version) ? verify(record) : EAGAIN;
}

static int pin_directory(const entry_t *dir, int *fd) {
    *fd = open(dir->path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (*fd < 0) return errno;
    file_version_t v;
    if (fversion(*fd, &v)) return errno;
    return same(&v, &dir->version) ? 0 : EAGAIN;
}

static int publish_trash(entry_t *src, trash_t *t, entry_t *record, const char *dst) {
    for (int i = 0; i < 8; ++i) {
        unsigned long epoch = szpont_tree_epoch();
        if (!epoch) return EOPNOTSUPP;
        int error = verify_chain(src);
        if (!error) error = check_shared(t, src->version.filesystem);
        if (!error) error = walk_directory(&t->files, t->root.path, NULL);
        if (!error) error = walk_directory(&t->info, t->root.path, NULL);
        if (!error) error = verify(&t->root);
        if (!error) error = verify(record);
        if (error) return error;
        if (!szpont_publish_tree(src->path, dst, &src->version, &t->files.version, epoch)) return 0;
        error = errno;
        if (error == EAGAIN && epoch != szpont_tree_epoch()) continue;
        return error;
    }
    return EAGAIN;
}

/* Only release our own reservation while its payload is still absent. */
static int discard_info(entry_t *record, const char *dst, entry_t *src, trash_t *t) {
    for (int i = 0; i < 8; ++i) {
        unsigned long epoch = szpont_tree_epoch();
        struct stat st;
        int error = verify_chain(src);
        if (!error) error = walk_directory(&t->info, t->root.path, NULL);
        if (!error) error = walk_directory(&t->files, t->root.path, NULL);
        if (error) return error;
        if (!epoch || !lstat(dst, &st)) return EAGAIN;
        if (errno != ENOENT) return errno;
        if (!szpont_publish_sibling(record->path, NULL, &record->version, NULL, &t->info.version, epoch))
            return 0;
        error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) return error;
    }
    return EAGAIN;
}

/* Per-operand write-ahead records. Share Szponter's directory lock, but never
 * write its undo history. Only the final .trashinfo is visible to readers. */

enum recovery_action { LIST, RESUME, ROLLBACK };
typedef struct {
    entry_t dir;
    int fd;
} journal_t;

/* Fixed-size, pointer-free LP64 format. An empty metadata version means that
 * publication is forbidden, even if the reserved name happens to exist. */
enum { RESTORE_LIMIT = 100000 };
typedef struct {
    unsigned long format, cookie;
    file_version_t source, parent, root, files, info, metadata;
    char path[PATH_CAP], volume[PATH_CAP], leaf[NAME_CAP], id[17];
    unsigned char shared, directory;
    /* Format 2 previously zero-filled these padding bytes. Keep the original
     * pair ID and journal layout; path is always the exact approved target. */
    union {
        unsigned int restore_suffix;
        unsigned int base_length; /* Format 4: absolute project prefix length. */
    };
    unsigned long checksum;
} intent_t;

_Static_assert(offsetof(intent_t, checksum) == 872, "preserve existing Trash journal layout");

typedef struct {
    intent_t intent;
    trash_t trash;
    entry_t src, parent, log, record, stage;
    char id[17], dst[PATH_CAP], original[PATH_CAP];
} trash_move_t;

static int open_journal(journal_t *j, entry_t *src, bool create) {
    char state[PATH_CAP];
    int error = xdg_path(state, "XDG_STATE_HOME", ".local/state");
    if (!error) error = join_path(j->dir.path, state, "szponter");
    if (error) return error;
    if (src && (inside(j->dir.path, src->path) || inside(src->path, j->dir.path))) return EINVAL;
    if (!create) {
        error = check_prefixes(j->dir.path);
        if (error) return error;
        if (szpont_lversion(j->dir.path, &j->dir.version)) return errno;
    }
    entry_t unrelated = {0};
    error = walk_directory(&j->dir, j->dir.path, src ? src->parent : create ? &unrelated : NULL);
    if (!error) error = pin_directory(&j->dir, &j->fd);
    if (!error && flock(j->fd, LOCK_EX | LOCK_NB)) error = errno == EAGAIN ? EBUSY : errno;
    return error ? error : verify(&j->dir);
}

static int transfer_bytes(int fd, void *buffer, size_t length, bool writing) {
    char *p = buffer;
    while (length) {
        ssize_t n = writing ? write(fd, p, length) : read(fd, p, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? errno : EIO;
        p += n;
        length -= n;
    }
    return 0;
}

static int private_file(int fd, size_t size) {
    struct stat st;
    if (fstat(fd, &st)) return errno;
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077))
        return EACCES;
    return st.st_size == (off_t)size ? 0 : EINVAL;
}

/* Volatile inode generations can repeat after boot. Use the same tmpfs
 * session token as Szponter, including when state lives on persistent media. */
static int check_boot(intent_t *in, entry_t *parent) {
    if (in->source.filesystem >> 63) return 0;
    char path[64];
    snprintf(path, sizeof(path), "/tmp/.szponter-boot-%u", (unsigned)geteuid());
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    bool fresh = fd < 0 && errno == ENOENT && parent;
    if (fresh) fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return errno;
    if (fresh && !strcmp(parent->path, "/tmp")) ++parent->version.changes;
    struct statfs fs;
    unsigned long cookie = 0;
    int error = private_file(fd, fresh ? 0 : sizeof(cookie));
    if (!error && fstatfs(fd, &fs)) error = errno;
    if (!error && fs.f_type != 0x01021994) error = EAGAIN;
    if (!error && fresh && getentropy(&cookie, sizeof(cookie))) error = errno;
    if (!error) error = transfer_bytes(fd, &cookie, sizeof(cookie), fresh);
    if (close(fd) && !error) error = errno;
    if (error) return error;
    if (!cookie || (!parent && cookie != in->cookie)) return EAGAIN;
    in->cookie = cookie;
    return 0;
}

static unsigned long intent_checksum(const intent_t *in) {
    const unsigned char *p = (const unsigned char *)in;
    unsigned long hash = 14695981039346656037UL;
    for (size_t i = 0; i < offsetof(intent_t, checksum); ++i)
        hash = (hash ^ p[i]) * 1099511628211UL;
    return hash;
}

static int log_path(journal_t *j, trash_move_t *m) {
    char name[32];
    snprintf(name, sizeof(name), m->intent.format == 2 ? "restore-%s.intent" : "rm-%s.intent", m->id);
    return join_path(m->log.path, j->dir.path, name);
}

static int update_log(journal_t *j, trash_move_t *m, const entry_t *temp) {
    for (int i = 0; i < 8; ++i) {
        unsigned long epoch = szpont_tree_epoch();
        file_version_t dir;
        int error = check_prefixes(j->dir.path);
        if (error) return error;
        if (szpont_lversion(j->dir.path, &dir)) return errno;
        if (!epoch || !identity(dir, j->dir.version)) return EAGAIN;
        entry_t *log = &m->log;
        if (!szpont_publish_sibling(temp ? temp->path : log->path, temp ? log->path : NULL,
                temp ? &temp->version : &log->version,
                temp && log->version.filesystem ? &log->version : NULL, &dir, epoch)) {
            if (temp) log->version = temp->version;
            return fsync(j->fd) ? errno : 0;
        }
        error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) return error;
    }
    return EAGAIN;
}

static int save_intent(journal_t *j, trash_move_t *m) {
    entry_t temp = {0};
    unsigned long key;
    if (getentropy(&key, sizeof(key))) return errno;
    char name[32];
    snprintf(name, sizeof(name), ".rm-%016lx.tmp", key);
    int error = join_path(temp.path, j->dir.path, name);
    if (error) return error;
    int fd = open(temp.path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return errno;
    m->intent.checksum = intent_checksum(&m->intent);
    error = private_file(fd, 0);
    if (!error) error = transfer_bytes(fd, &m->intent, sizeof(m->intent), true);
    if (!error && fsync(fd)) error = errno;
    if (fversion(fd, &temp.version) && !error) error = errno;
    if (close(fd) && !error) error = errno;
    if (!error) error = update_log(j, m, &temp);
    if (error && temp.version.filesystem)
        szpont_publish_file(temp.path, NULL, 0, &temp.version, NULL);
    return error;
}

static int sync_directory(const entry_t *dir) {
    int fd = -1;
    int error = pin_directory(dir, &fd);
    if (!error && fsync(fd)) error = errno;
    if (fd >= 0 && close(fd) && !error) error = errno;
    return error;
}

static int stage_path(trash_move_t *m) {
    char name[32];
    snprintf(name, sizeof(name), ".rm-%s.part", m->id);
    return join_path(m->stage.path, m->trash.info.path, name);
}

static int stage_info(journal_t *j, trash_move_t *m) {
    trash_t *t = &m->trash;
    const char *original = m->src.path;
    if (*t->volume) original += t->volume[1] ? strlen(t->volume) + 1 : 1;
    char data[PATH_CAP * 3 + 80];
    int error = trash_record(original, data, sizeof(data));
    if (!error) error = verify_chain(&m->src);
    if (!error) error = walk_directory(&t->info, t->root.path, NULL);
    if (error) return error;
    int fd = open(m->stage.path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return errno;
    ++t->info.version.changes;
    error = write_info(fd, &m->stage, t, data);
    if (close(fd) && !error) error = errno;
    if (!error) error = sync_directory(&t->info);
    if (error) {
        if (m->stage.version.filesystem) discard_info(&m->stage, m->dst, &m->src, t);
        return error;
    }
    m->record.version = m->intent.metadata = m->stage.version;
    entry_t planned = m->log;
    error = save_intent(j, m);
    /* ENOSPC before replacement leaves the original plan retryable. Never
     * undo staging if the new revision might already be visible. */
    if (error && !verify(&planned)) discard_info(&m->stage, m->dst, &m->src, t);
    return error;
}

static int expose_info(trash_move_t *m) {
    trash_t *t = &m->trash;
    for (int i = 0; i < 8; ++i) {
        unsigned long epoch = szpont_tree_epoch();
        int error = verify_chain(&m->src);
        if (!error) error = walk_directory(&t->info, t->root.path, NULL);
        if (!error) error = walk_directory(&t->files, t->root.path, NULL);
        if (error) return error;
        struct stat st;
        if (!epoch || !lstat(m->dst, &st)) return EAGAIN;
        if (errno != ENOENT) return errno;
        if (!szpont_publish_sibling(m->stage.path, m->record.path, &m->record.version,
                                    NULL, &t->info.version, epoch)) {
            file_version_t v;
            if (szpont_lversion(t->info.path, &v)) return errno;
            if (!identity(v, t->info.version)) return EAGAIN;
            t->info.version = v;
            return 0;
        }
        error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) return error;
    }
    return EAGAIN;
}

/* The rename itself is the commit point. Both paths below use pinned
 * directories; a retry after publication performs only the barriers. */
static int finish_move(journal_t *j, trash_move_t *m, bool published) {
    int from = -1, to = -1;
    int error = sync_directory(&m->trash.info);
    if (!error) error = pin_directory(&m->parent, &from);
    if (!error) error = pin_directory(&m->trash.files, &to);
    if (!error && !published) error = publish_trash(&m->src, &m->trash, &m->record, m->dst);
    if (to >= 0 && fsync(to) && !error) error = errno;
    if (from >= 0 && fsync(from) && !error) error = errno;
    if (to >= 0 && close(to) && !error) error = errno;
    if (from >= 0 && close(from) && !error) error = errno;
    return error ? error : update_log(j, m, NULL);
}

static int start_move(journal_t *j, trash_move_t *m, entry_t *src) {
    trash_t *t = &m->trash;
    intent_t *in = &m->intent;
    in->format = 1;
    in->source = src->version;
    int error = check_boot(in, src->parent);
    if (!error) error = select_trash(t, src);
    if (!error) error = verify_chain(src);
    if (!error) error = reserve_info(t, strrchr(src->path, '/') + 1, m->dst, &m->record);
    if (error) return error;
    unsigned long key;
    if (getentropy(&key, sizeof(key))) return errno;
    snprintf(m->id, sizeof(m->id), "%016lx", key);
    strcpy(in->id, m->id);
    strcpy(in->path, src->path);
    strcpy(in->volume, t->volume);
    strcpy(in->leaf, strrchr(m->dst, '/') + 1);
    in->shared = !!*t->shared;
    in->directory = src->directory;
    in->parent = src->parent->version;
    in->root = t->root.version;
    in->info = t->info.version;
    in->files = t->files.version;
    m->parent = *src->parent;
    m->src = *src;
    m->src.parent = &m->parent;
    error = log_path(j, m);
    if (!error) error = stage_path(m);
    if (!error) error = save_intent(j, m);
    if (!error) error = stage_info(j, m);
    if (!error) error = expose_info(m);
    return error ? error : finish_move(j, m, false);
}

static bool canonical(const char *path) {
    if (!memchr(path, 0, PATH_CAP) || *path != '/' || !fits(path)) return false;
    char copy[PATH_CAP];
    strcpy(copy, path);
    normalize(copy);
    return !strcmp(path, copy);
}

static bool valid_id(const char *id) {
    return strlen(id) == 16 && strspn(id, "0123456789abcdef") == 16;
}

static int load_intent(journal_t *j, trash_move_t *m, const char *id, unsigned format) {
    if (!valid_id(id)) return EINVAL;
    m->intent.format = format;
    strcpy(m->id, id);
    int error = log_path(j, m);
    if (error) return error;
    intent_t *in = &m->intent;
    int fd = open(m->log.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno;
    error = private_file(fd, sizeof(*in));
    if (!error && fversion(fd, &m->log.version)) error = errno;
    if (!error) error = transfer_bytes(fd, in, sizeof(*in), false);
    if (close(fd) && !error) error = errno;
    if (!error) error = verify(&m->log);
    if (error) return error;
    if (in->format != format || in->checksum != intent_checksum(in) || memcmp(id, in->id, 17) ||
        (format == 2 && in->restore_suffix > RESTORE_LIMIT) ||
        !canonical(in->path) || !in->path[1] || reserved(in->path) ||
        inside(in->path, j->dir.path) || inside(j->dir.path, in->path) ||
        (*in->volume && !canonical(in->volume)) || in->shared > 1 || in->directory > 1 ||
        !memchr(in->leaf, 0, NAME_CAP) || !*in->leaf || dot(in->leaf) || strchr(in->leaf, '/') ||
        !in->source.filesystem || in->source.filesystem != in->parent.filesystem) return EINVAL;
    return 0;
}

/* Reconstruct the original location, never select a fallback or create
 * directories on the underlying mount point when a volume is offline. */
static int reopen_move(trash_move_t *m) {
    intent_t *in = &m->intent;
    trash_t *t = &m->trash;
    int error = check_boot(in, NULL);
    if (error) return error;
    m->src.parent = &m->parent;
    m->src.version = in->source;
    strcpy(m->src.path, in->path);
    strcpy(m->parent.path, in->path);
    parent_path(m->parent.path);
    strcpy(t->volume, in->volume);
    if (*t->volume) {
        if (t->volume[1] && !inside(m->parent.path, t->volume)) return EINVAL;
        char name[32];
        snprintf(name, sizeof(name), in->shared ? "%u" : ".Trash-%u", (unsigned)geteuid());
        if (in->shared) error = join_path(t->shared, t->volume, ".Trash");
        if (!error) error = join_path(t->root.path, in->shared ? t->shared : t->volume, name);
    } else {
        char data[PATH_CAP];
        error = xdg_path(data, "XDG_DATA_HOME", ".local/share");
        if (!error) error = join_path(t->root.path, data, "Trash");
    }
    if (error) return error;
    if (inside(in->path, t->root.path) || inside(t->root.path, in->path)) return EINVAL;
    error = check_prefixes(m->parent.path);
    if (!error && szpont_lversion(m->parent.path, &m->parent.version)) error = errno;
    if (!error && m->parent.version.filesystem != in->source.filesystem) error = ENODEV;
    if (!error && !identity(m->parent.version, in->parent)) error = EAGAIN;
    if (!error) error = check_shared(t, in->source.filesystem);
    if (!error) error = join_path(t->files.path, t->root.path, "files");
    if (!error) error = join_path(t->info.path, t->root.path, "info");
    entry_t *dirs[] = {&t->root, &t->files, &t->info};
    file_version_t saved[] = {in->root, in->files, in->info};
    for (int i = 0; !error && i < 3; ++i) {
        entry_t *dir = dirs[i];
        if (szpont_lversion(dir->path, &dir->version)) return errno;
        if (dir->version.filesystem != in->source.filesystem) return ENODEV;
        if (!identity(dir->version, saved[i])) return EAGAIN;
        error = walk_directory(dir, t->root.path, NULL);
    }
    if (!error) error = join_path(m->dst, t->files.path, in->leaf);
    char name[NAME_CAP + 12];
    snprintf(name, sizeof(name), "%s.trashinfo", in->leaf);
    if (!error) error = join_path(m->record.path, t->info.path, name);
    m->stage.version = m->record.version = in->metadata;
    return error || in->format == 2 ? error : stage_path(m);
}

static int slot(const char *path, const file_version_t *expected, bool *present) {
    file_version_t actual;
    *present = !szpont_lversion(path, &actual);
    if (!*present) return errno == ENOENT ? 0 : errno;
    return same(&actual, expected) ? 0 : EAGAIN;
}

enum move_state { PLANNED, STAGED, ORPHAN, MOVED, RESTORED, DELETED };

static int inspect_move(trash_move_t *m, enum move_state *state) {
    unsigned long epoch = szpont_tree_epoch();
    bool source, destination, record, stage;
    int error = reopen_move(m);
    if (!error) error = slot(m->record.path, &m->record.version, &record);
    if (!error) error = slot(m->stage.path, &m->stage.version, &stage);
    if (error) return error;
    /* Ext2 edits '..' once per cross-directory move. tmpfs preserves the
     * version. The two-change case is only valid for a completed restore. */
    file_version_t moved = m->src.version, restored = m->src.version;
    if (m->intent.directory && (moved.filesystem >> 63)) {
        ++moved.changes;
        restored.changes += 2;
    }
    error = slot(m->src.path, &m->src.version, &source);
    if (error == EAGAIN && !record && !stage && m->intent.metadata.filesystem)
        error = slot(m->src.path, &restored, &source);
    if (!error) error = slot(m->dst, &moved, &destination);
    if (error) return error;
    if (!epoch || epoch != szpont_tree_epoch() || (source && destination) || (record && stage))
        return EAGAIN;
    if (!m->intent.metadata.filesystem) {
        if (!source) return EAGAIN;
        *state = PLANNED;
    } else if (destination) {
        if (!record) return EAGAIN;
        *state = MOVED;
    } else if (!record && !stage) {
        /* Szponter has consumed the pair (or rollback unlinked the sidecar).
         * Absence is never permission to recreate a ready reservation. */
        *state = source ? RESTORED : DELETED;
    } else {
        if (!source) return EAGAIN;
        *state = stage ? STAGED : ORPHAN;
    }
    return 0;
}

static int recover_one(journal_t *j, const char *id, enum recovery_action action) {
    trash_move_t m = {0};
    enum move_state state;
    int error = load_intent(j, &m, id, 1);
    if (error) return report("read Trash intent", id, error);
    error = inspect_move(&m, &state);
    static const char *const labels[] = {"planned", "staged", "orphan .trashinfo", "moved; pending fsync",
                                         "resolved: restored or cancelled", "resolved: removed"};
    const char *label = error == ENODEV || error == ENOENT || error == EXDEV ? "volume or directory unavailable" :
                        error ? "conflict or unreadable" : labels[state];
    if (printf("%s  %s  '%s' -> '%s'\n", id, label, m.intent.path, m.intent.leaf) < 0) return -1;
    if (error) return report("inspect Trash intent", id, error);
    if (action == LIST) return 0;
    if (state >= MOVED) {
        /* Even rollback must not take back an already visible document. */
        error = finish_move(j, &m, true);
    } else if (action == ROLLBACK) {
        if (state != PLANNED) {
            error = discard_info(state == STAGED ? &m.stage : &m.record, m.dst, &m.src, &m.trash);
            if (!error) {
                ++m.trash.info.version.changes;
                error = sync_directory(&m.trash.info);
            }
        }
        if (!error) error = update_log(j, &m, NULL);
    } else {
        /* A prior intent replacement may have returned a directory fsync
         * error. Confirm it before making either name visible. */
        if (fsync(j->fd)) error = errno;
        if (!error && state == ORPHAN && !same(&m.parent.version, &m.intent.parent) &&
            !same(&m.trash.files.version, &m.intent.files)) {
            /* A restore may have moved the document back but not yet removed
             * its metadata. Do not silently undo that decision. */
            error = EAGAIN;
        }
        if (!error && state == PLANNED) error = stage_info(j, &m);
        if (!error && state != ORPHAN) error = expose_info(&m);
        if (!error) error = finish_move(j, &m, false);
    }
    return error ? report("resolve Trash intent", id, error) : 0;
}

static int recover_trash(enum recovery_action action, int count, char **ids) {
    journal_t j = {.fd = -1};
    int error = open_journal(&j, NULL, false);
    int status = 0;
    if (error) {
        if (action != LIST || error != ENOENT) status = report("open Trash journal", j.dir.path, error);
    } else if (action != LIST) {
        for (int i = 0; i < count; ++i)
            if (recover_one(&j, ids[i], action)) status = 1;
    } else {
        DIR *dir = fdopendir(j.fd);
        if (!dir) status = report("list Trash journal", j.dir.path, errno);
        else {
            for (;;) {
                errno = 0;
                struct dirent *d = readdir(dir);
                if (!d) {
                    if (errno == EINTR) continue;
                    if (errno) status = report("list Trash journal", j.dir.path, errno);
                    break;
                }
                const char *name = d->d_name;
                if (strlen(name) != 26 || strncmp(name, "rm-", 3) || strcmp(name + 19, ".intent")) continue;
                char id[17] = {0};
                memcpy(id, name + 3, 16);
                if (recover_one(&j, id, LIST)) status = 1;
            }
            if (closedir(dir)) status = 1;
            j.fd = -1;
        }
    }
    if (j.fd >= 0 && close(j.fd)) status = 1;
    return status || fflush(stdout) || ferror(stdout);
}
/* Completed Trash pairs. Format 2 uses the same path orientation as a move:
 * src is the live name (restore target), dst is the payload in files/. */

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int decode_original(const char *p, const char *volume, char *path) {
    size_t n = 0;
    if (*p != '/') {
        if (!*volume || !*p) return EINVAL;
        strcpy(path, volume);
        n = strlen(path);
        if (n > 1) path[n++] = '/';
    }
    while (*p) {
        unsigned char c = *p++;
        if (c == '%') {
            int hi = hex_digit(*p++);
            if (hi < 0) return EINVAL;
            int lo = hex_digit(*p++);
            if (lo < 0) return EINVAL;
            c = hi * 16 + lo;
            if (!c || c == '/') return EINVAL;
        } else if (c <= ' ' || c == 127 || c == '?' || c == '#') return EINVAL;
        if (n >= PATH_CAP - 1) return ENAMETOOLONG;
        path[n++] = c;
    }
    path[n] = 0;
    if (!canonical(path) || !path[1] || reserved(path)) return EINVAL;
    if (*volume && volume[1] && (!inside(path, volume) || !strcmp(path, volume))) return EXDEV;
    return 0;
}

static int read_original(entry_t *record, const char *volume, char *path) {
    char data[4096];
    struct stat st;
    if (lstat(record->path, &st)) return errno;
    if (!S_ISREG(st.st_mode)) return EINVAL;
    int fd = open(record->path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno;
    file_version_t opened;
    int error = fversion(fd, &opened) || fstat(fd, &st) ? errno : 0;
    if (!error && (!same(&opened, &record->version) || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0022))) error = EACCES;
    if (!error && (st.st_size <= 0 || st.st_size >= (off_t)sizeof(data))) error = EINVAL;
    if (!error) error = transfer_bytes(fd, data, st.st_size, false);
    if (close(fd) && !error) error = errno;
    if (!error) error = verify(record);
    if (error) return error;
    if (memchr(data, 0, st.st_size)) return EINVAL;
    data[st.st_size] = 0;
    bool dated = false;
    for (char *line = data; line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        size_t len = strlen(line);
        if (len && line[len - 1] == '\r') line[len - 1] = 0;
        if (line == data) {
            if (strcmp(line, "[Trash Info]")) return EINVAL;
        } else if (*line == '[') break;
        else if (!strncmp(line, "Path=", 5)) {
            if (*path) return EINVAL;
            error = decode_original(line + 5, volume, path);
            if (error) return error;
        } else if (!strncmp(line, "DeletionDate=", 13)) {
            const char *date = line + 13, *pattern = "0000-00-00T00:00:00";
            if (dated || strlen(date) != 19) return EINVAL;
            for (int i = 0; i < 19; ++i)
                if (pattern[i] == '0' ? date[i] < '0' || date[i] > '9' : date[i] != pattern[i]) return EINVAL;
            dated = true;
        }
        line = next;
    }
    return dated && *path ? 0 : EINVAL;
}

typedef struct {
    const char *wanted;
    unsigned matches;
    intent_t selected;
    intent_t *requests;
    unsigned *hits;
    size_t count;
    bool ids0;
    char home[PATH_CAP];
} restore_search_t;

/* Looking up an already issued ID must never create a new session token. */
static int existing_session(intent_t *in) {
    if (in->source.filesystem >> 63) return 0;
    char path[64];
    snprintf(path, sizeof(path), "/tmp/.szponter-boot-%u", (unsigned)geteuid());
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno;
    int error = private_file(fd, sizeof(in->cookie));
    if (!error) error = transfer_bytes(fd, &in->cookie, sizeof(in->cookie), false);
    if (close(fd) && !error) error = errno;
    return error ? error : check_boot(in, NULL);
}

/* Bind the printed ID to the pair and its containers, not to unrelated
 * insertions in those directories. Also bind the original parent if present. */
static int identify_pair(trash_t *t, const char *name, restore_search_t *search) {
    /* The checksum includes the on-disk padding. */
    intent_t in;
    memset(&in, 0, sizeof(in));
    in.format = 2;
    in.shared = !!*t->shared;
    size_t len = strlen(name);
    if (len <= 10 || strcmp(name + len - 10, ".trashinfo")) return 0;
    if (len >= NAME_CAP || strchr(name, '/')) return EINVAL;
    memcpy(in.leaf, name, len - 10);
    if (dot(in.leaf)) return EINVAL;
    entry_t record = {0}, payload = {.parent = &t->files};
    int error = join_path(record.path, t->info.path, name);
    if (!error) error = join_path(payload.path, t->files.path, in.leaf);
    if (!error) error = inspect(&payload, 0);
    if (error == ENOENT) return 0; /* reservation or pending restore */
    if (error) return error;
    struct stat st;
    if (lstat(payload.path, &st)) return errno;
    if (st.st_uid != geteuid()) return EACCES;
    if (szpont_lversion(record.path, &record.version)) return errno;
    if (record.version.filesystem != payload.version.filesystem) return EXDEV;
    error = read_original(&record, t->volume, in.path);
    if (error) return error;
    if (inside(in.path, search->home) || inside(search->home, in.path)) return EINVAL;
    strcpy(in.volume, t->volume);
    in.directory = payload.directory;
    in.source = payload.version;
    in.metadata = record.version;
    in.root = t->root.version;
    in.files = t->files.version;
    in.info = t->info.version;
    char parent[PATH_CAP];
    strcpy(parent, in.path);
    parent_path(parent);
    if (!check_prefixes(parent) && szpont_lversion(parent, &in.parent))
        memset(&in.parent, 0, sizeof(in.parent));
    entry_t unrelated = {0};
    error = search->requests || search->wanted ? existing_session(&in) : check_boot(&in, &unrelated);
    if (error) return error;
    intent_t key;
    memcpy(&key, &in, sizeof(key));
    key.root.changes = key.files.changes = key.info.changes = key.parent.changes = 0;
    snprintf(in.id, sizeof(in.id), "%016lx", intent_checksum(&key));
    if (search->requests) {
        for (size_t i = 0; i < search->count; ++i) {
            if (strcmp(in.id, search->requests[i].id)) continue;
            memcpy(&search->requests[i], &in, sizeof(in));
            ++search->hits[i];
        }
    } else if (search->ids0) {
        if (fwrite(in.id, 1, sizeof(in.id), stdout) != sizeof(in.id)) return EIO;
    } else if (search->wanted) {
        if (!strcmp(in.id, search->wanted)) {
            search->selected = in;
            ++search->matches;
        }
    } else {
        if (printf("%s  %s  ", in.id, in.directory ? "dir " : "file") < 0) return EIO;
        for (const unsigned char *p = (unsigned char *)in.path; *p; ++p) {
            if (*p < 32 || *p == 127 || *p == '%') printf("%%%02X", (unsigned)*p);
            else putchar(*p);
        }
        if (putchar('\n') == EOF) return EIO;
    }
    return 0;
}

static int scan_trash(restore_search_t *search, const char *volume, bool shared, unsigned long fs) {
    trash_t t = {0};
    int error = 0;
    if (!volume) strcpy(t.root.path, search->home);
    else {
        strcpy(t.volume, volume);
        char name[32];
        snprintf(name, sizeof(name), shared ? "%u" : ".Trash-%u", (unsigned)geteuid());
        if (shared) error = join_path(t.shared, volume, ".Trash");
        if (!error) error = join_path(t.root.path, shared ? t.shared : volume, name);
    }
    if (!error) error = check_prefixes(t.root.path);
    if (error == ENOENT) return 0;
    if (!error && szpont_lversion(t.root.path, &t.root.version)) error = errno;
    if (!error && fs && t.root.version.filesystem != fs) error = EXDEV;
    if (!error) error = check_shared(&t, fs);
    if (!error) error = join_path(t.info.path, t.root.path, "info");
    if (!error) error = join_path(t.files.path, t.root.path, "files");
    entry_t *dirs[] = {&t.root, &t.info, &t.files};
    for (int i = 0; !error && i < 3; ++i) {
        if (i && szpont_lversion(dirs[i]->path, &dirs[i]->version)) error = errno;
        if (!error && dirs[i]->version.filesystem != t.root.version.filesystem) error = EXDEV;
        if (!error) error = walk_directory(dirs[i], t.root.path, NULL);
    }
    int fd = -1;
    if (!error) error = pin_directory(&t.info, &fd);
    DIR *dir = error ? NULL : fdopendir(fd);
    if (!dir) {
        if (!error) error = errno;
        if (fd >= 0) close(fd);
        return error;
    }
    while (!error) {
        errno = 0;
        struct dirent *d = readdir(dir);
        if (!d) {
            if (errno == EINTR) continue;
            error = errno;
            break;
        }
        int problem = identify_pair(&t, d->d_name, search);
        if (problem && !search->wanted) report("inspect Trash entry", d->d_name, problem);
        if (problem == EIO || problem == ENOMEM) error = problem;
    }
    if (closedir(dir) && !error) error = errno;
    return error;
}

static int find_pairs(restore_search_t *search) {
    char data[PATH_CAP];
    int error = xdg_path(data, "XDG_DATA_HOME", ".local/share");
    if (!error) error = join_path(search->home, data, "Trash");
    if (error) return error;
    error = scan_trash(search, NULL, false, 0);
    if (error && !search->wanted) report("inspect Trash", search->home, error);
    FILE *mounts = fopen("/proc/mounts", "r");
    if (mounts) {
        /* procfs leaves spaces in mount names unescaped. */
        char line[1024];
        while (fgets(line, sizeof(line), mounts)) {
            char *volume = strstr(line, " /");
            if (!volume) continue;
            ++volume;
            char *end = NULL;
            for (int i = 0; i < 4; ++i) {
                end = strrchr(volume, ' ');
                if (!end) break;
                *end = 0;
            }
            file_version_t v;
            if (!end || !canonical(volume) || check_prefixes(volume) || szpont_lversion(volume, &v)) continue;
            for (int shared = 0; shared <= 1; ++shared) {
                int problem = scan_trash(search, volume, shared, v.filesystem);
                if (problem && !search->wanted) report("inspect volume Trash", volume, problem);
                if (problem == EIO || problem == ENOMEM) error = problem;
            }
        }
        if (ferror(mounts)) error = EIO;
        if (fclose(mounts) && !error) error = errno;
    }
    if (!search->wanted) return error;
    return search->matches == 1 ? 0 : search->matches ? EEXIST : ENOENT;
}

static int restore_folder(const char *arg, entry_t *dir) {
    char *folder = dir->path;
    if (!*arg || strlen(arg) >= PATH_CAP) return EINVAL;
    if (*arg == '/') strcpy(folder, arg);
    else {
        char cwd[PATH_CAP];
        if (!getcwd(cwd, sizeof(cwd))) return errno;
        int error = join_path(folder, cwd, arg);
        if (error) return error;
    }
    if (!fits(folder)) return ENAMETOOLONG;
    int error = check_prefixes(folder);
    if (error) return error;
    normalize(folder);
    return szpont_lversion(folder, &dir->version) ? errno : 0;
}

static int batch_line(const char *id, size_t index, const char *status, const char *path) {
    char quoted[PATH_CAP * 4 + 1], *out = quoted;
    static const char hex[] = "0123456789ABCDEF";
    while (*path) {
        unsigned char c = *path++;
        if (c < 32 || c == 127 || c == '\\' || c == '\'') {
            *out++ = '\\'; *out++ = 'x';
            *out++ = hex[c >> 4]; *out++ = hex[c & 15];
        } else *out++ = c;
    }
    *out = 0;
    return printf("%s  %zu  %s  '%s'\n", id, index + 1, status, quoted) < 0 ? EIO : 0;
}

static int batch_paths(const char *path, const char *journal, const char *home) {
    char token[64];
    snprintf(token, sizeof(token), "/tmp/.szponter-boot-%u", (unsigned)geteuid());
    if (!canonical(path) || !path[1] || reserved(path) || inside(token, path) ||
        inside(path, journal) || inside(journal, path) || inside(path, home) || inside(home, path))
        return EINVAL;
    return 0;
}

/* Also used to check the saved basename against .trashinfo on replay.
 * A leading dot alone is not an extension. Never split a UTF-8 character. */
static int restore_name(char *out, const char *parent, const char *name, bool directory,
                        unsigned suffix) {
    if (!suffix) return join_path(out, parent, name);
    if (suffix > RESTORE_LIMIT) return EEXIST;
    const char *ext = directory ? NULL : strrchr(name, '.');
    if (!ext || ext == name || !ext[1]) ext = name + strlen(name);
    char tag[24], leaf[NAME_CAP];
    snprintf(tag, sizeof(tag), " (%u)", suffix);
    size_t prefix = parent[1] ? strlen(parent) + 1 : 1;
    size_t room = PATH_CAP - prefix;
    if (room > NAME_CAP) room = NAME_CAP;
    size_t tail = strlen(tag) + strlen(ext) + 1;
    if (room <= tail) return ENAMETOOLONG;
    size_t stem = ext - name;
    if (stem > room - tail) {
        stem = room - tail;
        while (stem && ((unsigned char)name[stem] & 0xc0) == 0x80) --stem;
        if (!stem) return ENAMETOOLONG;
    }
    memcpy(leaf, name, stem);
    strcpy(leaf + stem, tag);
    strcat(leaf, ext);
    return join_path(out, parent, leaf);
}

static int plan_restore(journal_t *j, trash_move_t *m, const char *home, const entry_t *folder,
                        bool rename_conflicts, const intent_t *prior, size_t count,
                        const char originals[][PATH_CAP]) {
    intent_t *in = &m->intent;
    char original[PATH_CAP], parent[PATH_CAP];
    strcpy(original, in->path);
    const char *name = strrchr(original, '/') + 1;
    strcpy(parent, original);
    parent_path(parent);
    if (folder) {
        if (!strcmp(parent, folder->path) && !identity(in->parent, folder->version)) return EAGAIN;
        strcpy(parent, folder->path);
        in->parent = folder->version;
    }
    if (!in->parent.filesystem) return ENOENT;
    if (in->parent.filesystem != in->source.filesystem) return EXDEV;
    int error = restore_name(in->path, parent, name, in->directory, 0);
    if (!error) error = batch_paths(in->path, j->dir.path, home);
    if (!error) error = reopen_move(m);
    if (error || !rename_conflicts) return error;

    /* Continue an identical sequence rather than rescanning all its occupied
     * variants. Other documents may themselves be named e.g. 'notes (1)'. */
    unsigned first = 0;
    for (size_t k = count; k-- > 0;) {
        if (*originals[k] && identity(in->parent, prior[k].parent) &&
            in->directory == prior[k].directory &&
            !strcmp(name, strrchr(originals[k], '/') + 1)) {
            first = prior[k].restore_suffix + 1;
            break;
        }
    }
    for (unsigned n = first; ; ++n) {
        error = restore_name(in->path, parent, name, in->directory, n);
        if (error) return error;
        size_t k = 0;
        for (; k < count; ++k)
            if (*originals[k] && identity(in->parent, prior[k].parent) &&
                !strcmp(strrchr(in->path, '/'), strrchr(prior[k].path, '/'))) break;
        if (k < count) continue;
        struct stat st;
        if (!lstat(in->path, &st)) continue;
        if (errno != ENOENT) return errno;
        in->restore_suffix = n;
        break;
    }
    error = batch_paths(in->path, j->dir.path, home);
    if (error) return error;
    return reopen_move(m);
}

/* One no-replace rename for the entire tree, followed by a distinct guarded
 * unlink. On replay only the exact moved inode can authorize cleanup. */
enum restore_action { PROBE_NEW, PROBE_CURRENT, SAVE_RESTORE, MOVE_PAYLOAD, CLEAN_RECORD };
enum restore_state { PAYLOAD_PENDING, NAME_OCCUPIED, CLEANUP_PENDING, RECORD_REMOVED };

static int restore_step(journal_t *j, trash_move_t *m, enum restore_action action,
                        enum restore_state *state) {
    trash_t *t = &m->trash;
    file_version_t moved = m->intent.source;
    if (m->intent.directory && (moved.filesystem >> 63)) ++moved.changes;
    for (int attempt = 0; attempt < 8; ++attempt) {
        unsigned long epoch = szpont_tree_epoch();
        if (!epoch) return EOPNOTSUPP;
        int error = verify_chain(&m->parent);
        if (!error) error = check_shared(t, moved.filesystem);
        if (!error) error = verify(&t->root);
        if (!error) error = walk_directory(&t->files, t->root.path, NULL);
        if (!error) error = walk_directory(&t->info, t->root.path, NULL);
        if (!error && action >= MOVE_PAYLOAD) error = verify(&m->log);
        if (!error && j->fd >= 0) {
            file_version_t journal;
            error = check_prefixes(j->dir.path);
            if (!error && szpont_lversion(j->dir.path, &journal)) error = errno;
            if (!error && !identity(journal, j->dir.version)) error = EAGAIN;
        }
        bool payload, record, target;
        if (!error) error = slot(m->dst, &m->intent.source, &payload);
        if (!error) error = slot(m->record.path, &m->record.version, &record);
        if (!error) {
            error = slot(m->src.path, &moved, &target);
            /* A foreign target is a name conflict only while the verified
             * payload and sidecar are still in Trash. Never adopt it on replay. */
            if (payload && target && error == EAGAIN) error = 0;
        }
        if (!error && (payload || target)) {
            struct stat st;
            if (lstat(payload ? m->dst : m->src.path, &st)) error = errno;
            else if (st.st_uid != geteuid() || (bool)S_ISDIR(st.st_mode) != m->intent.directory) error = EACCES;
        }
        if (!error && record) {
            char original[PATH_CAP] = {0};
            error = read_original(&m->record, t->volume, original);
            char expected[PATH_CAP];
            if (!error) error = restore_name(expected, m->parent.path, strrchr(original, '/') + 1,
                                             m->intent.directory, m->intent.restore_suffix);
            if (!error && strcmp(expected, m->src.path)) error = EAGAIN;
            if (!error) strcpy(m->original, original);
        }
        if (error) return error;
        if (epoch != szpont_tree_epoch()) continue;
        if (payload && record && target) {
            if (state) *state = NAME_OCCUPIED;
            return EEXIST;
        }
        if (payload == target || (payload && !record)) return EAGAIN;
        if (state) *state = payload ? PAYLOAD_PENDING : record ? CLEANUP_PENDING : RECORD_REMOVED;
        if (action == CLEAN_RECORD) {
            if (!target) return EAGAIN;
            if (!record) return 0;
            if (!szpont_publish_sibling(m->record.path, NULL, &m->record.version, NULL,
                                        &t->info.version, epoch)) return 0;
        } else {
            if (target) return action == SAVE_RESTORE || action == PROBE_NEW ? EEXIST : 0;
            if (access(m->parent.path, W_OK | X_OK) || access(t->files.path, W_OK | X_OK) ||
                access(t->info.path, W_OK | X_OK)) return errno;
            if (action == PROBE_NEW || action == PROBE_CURRENT) return 0;
            if (action == SAVE_RESTORE) return save_intent(j, m);
            if (!szpont_publish_tree(m->dst, m->src.path, &m->intent.source,
                                     &m->parent.version, epoch)) return 0;
        }
        error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) return error;
    }
    return EAGAIN;
}

static int finish_restore(journal_t *j, trash_move_t *m, bool fresh, bool batch) {
    int files = -1, parent = -1, info = -1;
    int error = pin_directory(&m->trash.files, &files);
    if (!error) error = pin_directory(&m->parent, &parent);
    if (!error) error = pin_directory(&m->trash.info, &info);
    if (!error && fresh) error = restore_step(j, m, SAVE_RESTORE, NULL);
    if (!error && fsync(j->fd)) error = errno;
    if (!error) error = restore_step(j, m, MOVE_PAYLOAD, NULL);
    if (parent >= 0 && fsync(parent) && !error) error = errno;
    if (files >= 0 && fsync(files) && !error) error = errno;
    if (!error) error = reopen_move(m);
    if (!error) error = restore_step(j, m, CLEAN_RECORD, NULL);
    if (info >= 0 && fsync(info) && !error) error = errno;
    if (info >= 0 && close(info) && !error) error = errno;
    if (parent >= 0 && close(parent) && !error) error = errno;
    if (files >= 0 && close(files) && !error) error = errno;
    return error || batch ? error : update_log(j, m, NULL);
}

static int restore_report(const char *id, size_t index, const char *original,
                          const char *target, const char *status) {
    if (*original && strcmp(original, target) && batch_line(id, index, "original", original)) return EIO;
    return batch_line(id, index, status, target);
}

static int restore_single(journal_t *j, trash_move_t *m, bool fresh, bool preview) {
    enum restore_state state = PAYLOAD_PENDING;
    int error = preview ? restore_step(j, m, fresh ? PROBE_NEW : PROBE_CURRENT, &state)
                        : finish_restore(j, m, fresh, false);
    if (preview || verbose || m->intent.restore_suffix) {
        const char *status = error ? "restore conflict" : !preview ? "restored" :
                             state == CLEANUP_PENDING ? "metadata pending" :
                             state == RECORD_REMOVED ? "restored" : "restore";
        if (restore_report(m->intent.id, 0, m->original, m->intent.path, status)) return EIO;
    }
    return error;
}

static int trash_restore(const char *id, const char *destination, bool preview, bool rename_conflicts) {
    journal_t j = {.fd = -1};
    trash_move_t m = {0};
    entry_t folder = {0};
    int error = destination ? restore_folder(destination, &folder) : 0;
    if (!error) error = open_journal(&j, NULL, !preview);
    if (preview && error == ENOENT && j.fd < 0 && *j.dir.path) error = 0;
    if (!error) {
        error = load_intent(&j, &m, id, 2);
        bool fresh = error == ENOENT;
        if (fresh) {
            restore_search_t search = {.wanted = id};
            error = find_pairs(&search);
            if (!error) {
                m.intent = search.selected;
                strcpy(m.original, m.intent.path);
                error = plan_restore(&j, &m, search.home, destination ? &folder : NULL,
                                     rename_conflicts, NULL, 0, NULL);
            }
        }
        else if (!error) error = reopen_move(&m);
        if (!error && destination && (strcmp(folder.path, m.parent.path) ||
            !identity(folder.version, m.parent.version))) error = EAGAIN;
        if (!error) error = restore_single(&j, &m, fresh, preview);
    }
    if (j.fd >= 0 && close(j.fd) && !error) error = errno;
    if (error) {
        if (m.log.version.filesystem) fprintf(stderr, "rm: retry with rm --trash-resume %s\n", id);
        report("restore Trash entry", id, error);
    }
    return error || fflush(stdout) || ferror(stdout);
}

static int trash_contents(bool ids0) {
    journal_t j = {.fd = -1};
    int error = open_journal(&j, NULL, true);
    if (!error) {
        restore_search_t search = {.ids0 = ids0};
        error = find_pairs(&search);
    }
    if (!error && !ids0) {
        DIR *dir = fdopendir(j.fd);
        if (!dir) error = errno;
        else {
            for (;;) {
                errno = 0;
                struct dirent *d = readdir(dir);
                if (!d) {
                    if (errno == EINTR) continue;
                    if (errno) error = errno;
                    break;
                }
                const char *name = d->d_name;
                if (strlen(name) != 31 || strncmp(name, "restore-", 8) || strcmp(name + 24, ".intent")) continue;
                char id[17] = {0};
                memcpy(id, name + 8, 16);
                if (valid_id(id)) printf("%s  pending restore; retry --trash-restore %s\n", id, id);
            }
            if (closedir(dir) && !error) error = errno;
            j.fd = -1;
        }
    }
    if (j.fd >= 0 && close(j.fd) && !error) error = errno;
    if (error) report("list Trash", j.dir.path, error);
    return error || fflush(stdout) || ferror(stdout);
}

static int trash_operand(entry_t *src) {
    normalize(src->path);
    normalize(src->parent->path);
    int error = verify_chain(src);
    if (error) return report("inspect", src->path, error);
    int answer = confirm("move to Trash", src->path);
    if (answer <= 0) return answer;

    journal_t journal = {.fd = -1};
    trash_move_t move = {0};
    error = open_journal(&journal, src, true);
    if (!error) error = start_move(&journal, &move, src);
    if (journal.fd >= 0 && close(journal.fd) && !error) error = errno;
    if (error) {
        if (move.log.version.filesystem)
            fprintf(stderr, "rm: check operation %s with rm --trash-list\n", move.id);
        return report("move to Trash", src->path, error);
    }
    if (verbose && printf("moved '%s' to Trash: '%s'\n", src->path, move.dst) < 0)
        return report("write result for", src->path, EIO);
    return 0;
}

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

/* SzpontOS - bounded, restartable NUL collections for rm --trash.
 * The immutable plan and a single replaceable intent share the Trash lock.
 * Advancing the intent commits the preceding prefix, after both barriers. */

enum { BATCH_MAX = 4096, BATCH_BYTES = 512 * 1024, BATCH_FORMAT = 3, PROJECT_FORMAT = 4 };

typedef struct {
    unsigned long count, checksum;
    char id[17];
    intent_t items[];
} batch_t;

/* Format 4 appends one packed sequence of directory versions to the immutable
 * plan, in record order, from the base through each immediate parent. The
 * cursor stays the same size as older journals. */
typedef struct {
    entry_t base;
    int fd;
    file_version_t *dirs;
    size_t count, capacity;
} project_t;

static size_t project_depth(const intent_t *in) {
    if (in->format != PROJECT_FORMAT) return 0;
    size_t depth = 1;
    const char *p = in->path + in->base_length;
    if (*p == '/') ++p;
    for (; *p; ++p) if (*p == '/') ++depth;
    return depth;
}

static const file_version_t *project_dirs(const batch_t *b) {
    return (const file_version_t *)(b->items + b->count);
}

static unsigned long project_checksum(unsigned long sum, const file_version_t *dirs, size_t count) {
    const unsigned char *data = (const unsigned char *)dirs;
    for (size_t i = 0; i < count * sizeof(*dirs); ++i)
        sum = (sum ^ data[i]) * 1099511628211UL;
    return sum;
}

static int open_project(project_t *project, const char *arg) {
    unsigned long epoch = szpont_tree_epoch();
    int error = restore_folder(arg, &project->base);
    if (!error) error = pin_directory(&project->base, &project->fd);
    if (!error && (!epoch || epoch != szpont_tree_epoch())) error = EAGAIN;
    return error;
}

static int inspect_project(project_t *project, const char *arg, entry_t *src, entry_t *parent) {
    /* Accept find's leading ./, but never collapse an ambiguous component. */
    if (!strncmp(arg, "./", 2)) arg += 2;
    if (!*arg || *arg == '/' || strstr(arg, "//") || arg[strlen(arg) - 1] == '/') return EINVAL;
    int error = join_path(src->path, project->base.path, arg);
    if (error) return error;
    if (!canonical(src->path)) return EINVAL;
    strcpy(parent->path, src->path);
    parent_path(parent->path);
    src->parent = parent;
    src->base_length = strlen(project->base.path);
    if (project->count + MAX_DEPTH > project->capacity) {
        size_t cap = project->capacity ? project->capacity * 2 : MAX_DEPTH;
        file_version_t *dirs = realloc(project->dirs, cap * sizeof(*dirs));
        if (!dirs) return ENOMEM;
        project->dirs = dirs;
        project->capacity = cap;
    }
    src->ancestors = project->dirs + project->count;
    unsigned long epoch = szpont_tree_epoch();
    int fd = project->fd;
    char relative[PATH_CAP];
    strcpy(relative, arg);
    char *leaf = relative;
    for (;;) {
        if (fversion(fd, &parent->version)) { error = errno; break; }
        if (fd == project->fd && !identity(parent->version, project->base.version)) {
            error = EAGAIN;
            break;
        }
        project->dirs[project->count++] = parent->version;
        char *slash = strchr(leaf, '/');
        if (!slash) break;
        *slash = 0;
        int next = openat(fd, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (next < 0) { error = errno; break; }
        if (fd != project->fd && close(fd)) error = errno;
        fd = next;
        if (error) break;
        leaf = slash + 1;
    }
    struct stat st;
    if (!error && fstatat(fd, leaf, &st, AT_SYMLINK_NOFOLLOW)) error = errno;
    if (!error && S_ISLNK(st.st_mode)) error = ELOOP;
    if (!error && !S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) error = EINVAL;
    if (!error) error = verify_ancestors(src);
    if (!error) error = inspect(src, st.st_ino);
    if (!error && (!epoch || epoch != szpont_tree_epoch())) error = EAGAIN;
    if (fd != project->fd && close(fd) && !error) error = errno;
    return error;
}

static int batch_home(char *home) {
    char data[PATH_CAP];
    int error = xdg_path(data, "XDG_DATA_HOME", ".local/share");
    return error ? error : join_path(home, data, "Trash");
}

static int add_document(batch_t *b, entry_t *parents, project_t *project, const char *arg,
                        const char *journal, const char *home) {
    if (b->count == BATCH_MAX) return E2BIG;
    if (!*arg || !strncmp(arg, "../", 3) || strstr(arg, "/../")) return EINVAL;
    entry_t src = {0}, *parent = &parents[b->count];
    if (project) {
        int error = inspect_project(project, arg, &src, parent);
        if (error) return error;
    } else if (inspect_operand(arg, &src, parent)) return EINVAL;
    normalize(src.path);
    normalize(parent->path);
    int error = batch_paths(src.path, journal, home);
    if (!error && src.directory) {
        char cwd[PATH_CAP];
        if (!getcwd(cwd, sizeof(cwd))) return errno;
        if (inside(cwd, src.path)) return EINVAL;
    }
    if (!error) error = verify_chain(&src);
    if (!error && access(parent->path, W_OK | X_OK)) error = errno;
    if (error) return error;
    for (size_t i = 0; i < b->count; ++i) {
        const char *other = b->items[i].path;
        if (inside(other, src.path) || inside(src.path, other)) return EINVAL;
        if (project && identity(src.version, b->items[i].source)) return EINVAL;
    }
    intent_t *in = &b->items[b->count++];
    in->format = project ? PROJECT_FORMAT : BATCH_FORMAT;
    in->base_length = src.base_length;
    strcpy(in->path, src.path);
    in->source = src.version;
    in->directory = src.directory;
    return 0;
}

static int read_batch(batch_t *b, entry_t *parents, const char *file, project_t *project) {
    char state[PATH_CAP], journal[PATH_CAP], home[PATH_CAP];
    int error = xdg_path(state, "XDG_STATE_HOME", ".local/state");
    if (!error) error = join_path(journal, state, "szponter");
    if (!error) error = batch_home(home);
    if (error) return error;
    bool pipe = !strcmp(file, "-");
    int fd = pipe ? STDIN_FILENO : open(file, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return errno;
    file_version_t before, after;
    struct stat st;
    if (fstat(fd, &st)) error = errno;
    bool regular = !error && S_ISREG(st.st_mode);
    if (regular && fversion(fd, &before)) error = errno;
    char buf[4096], path[PATH_CAP];
    size_t len = 0, total = 0;
    while (!error) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (n < 0) error = errno;
            else if (len && !parents && b->count < BATCH_MAX) {
                /* An unterminated final ID is invalid even if all 16 digits arrived. */
                ++b->count;
            } else if (len) error = EINVAL;
            break;
        }
        for (ssize_t i = 0; i < n && !error; ++i) {
            if (++total > BATCH_BYTES) error = E2BIG;
            else if (!buf[i]) {
                path[len] = 0;
                if (parents) error = add_document(b, parents, project, path, journal, home);
                else if (b->count == BATCH_MAX) error = E2BIG;
                else {
                    /* Keep malformed slots so preview can diagnose later records too. */
                    if (valid_id(path)) strcpy(b->items[b->count].id, path);
                    ++b->count;
                }
                len = 0;
            } else if (len == PATH_CAP - 1) {
                /* Oversized IDs are invalid; drain through NUL for further diagnostics. */
                if (parents) error = ENAMETOOLONG;
            }
            else path[len++] = buf[i];
        }
    }
    if (!error && regular && fversion(fd, &after)) error = errno;
    if (!error && regular && !same(&before, &after)) error = EAGAIN;
    if (!pipe && close(fd) && !error) error = errno;
    if (error) fprintf(stderr, "rm: invalid NUL list at record %lu\n", b->count + 1);
    return error;
}

static int verify_batch(batch_t *b, entry_t *parents) {
    const file_version_t *dirs = project_dirs(b);
    for (size_t i = 0; i < b->count; ++i) {
        entry_t src = {.version = b->items[i].source, .parent = &parents[i]};
        if (b->items[i].format == PROJECT_FORMAT) {
            src.ancestors = dirs;
            src.base_length = b->items[i].base_length;
            dirs += project_depth(&b->items[i]);
        }
        strcpy(src.path, b->items[i].path);
        int error = verify_chain(&src);
        if (error) return error;
    }
    return 0;
}

static int plan_batch(batch_t *b, entry_t *parents, journal_t *j) {
    for (size_t i = 1; i < b->count; ++i) parents[i - 1].next = &parents[i];
    entry_t src = {.parent = parents};
    strcpy(src.path, b->items[0].path);
    int error = open_journal(j, &src, true);
    if (error) return error;
    entry_t tmp = {0};
    strcpy(tmp.path, "/tmp");
    unsigned suffix[BATCH_MAX];
    for (size_t i = 0; i < b->count; ++i) {
        intent_t *in = &b->items[i];
        error = check_boot(in, &tmp);
        if (error) return error;
        trash_t t = {0};
        src.version = in->source;
        strcpy(src.path, in->path);
        /* select_trash starts volume lookup at this document's parent;
         * include every parent when accounting for mkdir during setup. */
        entry_t head = parents[i];
        head.next = parents;
        src.parent = &head;
        error = select_trash(&t, &src);
        if (error) return error;
        in->root = t.root.version;
        in->files = t.files.version;
        in->info = t.info.version;
        in->shared = !!*t.shared;
        strcpy(in->volume, t.volume);
        const char *name = strrchr(src.path, '/') + 1;
        unsigned next = 0;
        /* Collections from several folders often repeat the same basename.
         * Skip candidates already probed for that name on this volume. */
        for (size_t k = i; k; --k) {
            intent_t *prev = &b->items[k - 1];
            if (identity(prev->files, in->files) && !strcmp(strrchr(prev->path, '/') + 1, name)) {
                next = suffix[k - 1];
                break;
            }
        }
        for (;;) {
            entry_t record = {0};
            char dst[PATH_CAP];
            error = reserve_candidate(&t, name, dst, &record, &next);
            if (error) return error;
            strcpy(in->leaf, strrchr(dst, '/') + 1);
            size_t k = 0;
            for (; k < i; ++k)
                if (identity(b->items[k].files, in->files) && !strcmp(b->items[k].leaf, in->leaf)) break;
            if (k == i) break;
        }
        suffix[i] = next;
    }
    for (size_t i = 0; i < b->count; ++i) {
        if (!strcmp(parents[i].path, tmp.path)) parents[i].version.changes += tmp.version.changes;
        intent_t *in = &b->items[i];
        in->parent = parents[i].version;
        /* Each preceding cross-directory rename increments the old parent once. */
        for (size_t k = 0; k < i; ++k)
            if (identity(in->parent, b->items[k].parent)) ++in->parent.changes;
        strcpy(in->id, b->id);
        in->checksum = intent_checksum(in);
        b->checksum = (b->checksum ^ in->checksum) * 1099511628211UL;
    }
    return verify_batch(b, parents);
}

static int batch_names(journal_t *j, const char *id, trash_move_t *plan, trash_move_t *step) {
    char name[40];
    snprintf(name, sizeof(name), "batch-%s.plan", id);
    int error = join_path(plan->log.path, j->dir.path, name);
    snprintf(name, sizeof(name), "batch-%s.step", id);
    return error ? error : join_path(step->log.path, j->dir.path, name);
}

static int save_batch(journal_t *j, trash_move_t *plan, batch_t *b) {
    entry_t temp = {0};
    char name[40];
    snprintf(name, sizeof(name), ".batch-%s.tmp", b->id);
    int error = join_path(temp.path, j->dir.path, name);
    if (error) return error;
    int fd = open(temp.path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return errno;
    error = private_file(fd, 0);
    size_t bytes = sizeof(*b) + b->count * sizeof(intent_t);
    for (size_t i = 0; i < b->count; ++i) bytes += project_depth(&b->items[i]) * sizeof(file_version_t);
    if (!error) error = transfer_bytes(fd, b, bytes, true);
    if (!error && fsync(fd)) error = errno;
    if (fversion(fd, &temp.version) && !error) error = errno;
    if (close(fd) && !error) error = errno;
    if (!error) error = update_log(j, plan, &temp);
    if (error && temp.version.filesystem) szpont_publish_file(temp.path, NULL, 0, &temp.version, NULL);
    return error;
}

static int read_private(entry_t *log, void *out, size_t size) {
    int fd = open(log->path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno;
    int error = private_file(fd, size);
    if (!error && fversion(fd, &log->version)) error = errno;
    if (!error) error = transfer_bytes(fd, out, size, false);
    if (close(fd) && !error) error = errno;
    return error ? error : verify(log);
}

static bool restore_collision(const intent_t *a, const intent_t *b) {
    return !strcmp(a->id, b->id) || inside(a->path, b->path) || inside(b->path, a->path) ||
           (identity(a->parent, b->parent) && !strcmp(strrchr(a->path, '/'), strrchr(b->path, '/'))) ||
           (identity(a->files, b->files) && !strcmp(a->leaf, b->leaf));
}

static int load_batch(journal_t *j, const char *id, trash_move_t *plan, trash_move_t *step,
                      batch_t **result, size_t *index) {
    int error = batch_names(j, id, plan, step);
    if (error) return error;
    struct stat st;
    if (lstat(plan->log.path, &st)) return errno;
    if (!S_ISREG(st.st_mode) || st.st_size < (off_t)sizeof(batch_t) ||
        st.st_size > (off_t)(sizeof(batch_t) + BATCH_MAX *
                             (sizeof(intent_t) + MAX_DEPTH * sizeof(file_version_t)))) return EINVAL;
    batch_t *b = *result = malloc(st.st_size);
    if (!b) return ENOMEM;
    error = read_private(&plan->log, b, st.st_size);
    if (error) return error;
    if (!b->count || b->count > BATCH_MAX || memcmp(id, b->id, 17) ||
        sizeof(*b) + b->count * sizeof(intent_t) > (size_t)st.st_size) return EINVAL;
    size_t extra = st.st_size - sizeof(*b) - b->count * sizeof(intent_t);
    size_t ndirs = 0;
    char home[PATH_CAP];
    error = batch_home(home);
    if (error) return error;
    unsigned long format = b->items[0].format;
    bool restore = format == 2;
    if (!restore && format != BATCH_FORMAT && format != PROJECT_FORMAT) return EINVAL;
    unsigned long sum = restore ? strtoul(id, NULL, 16) : 0;
    for (size_t i = 0; i < b->count; ++i) {
        intent_t *in = &b->items[i];
        if (in->format != format || in->checksum != intent_checksum(in) ||
            (restore && in->restore_suffix > RESTORE_LIMIT) ||
            (restore ? in->id[16] || !valid_id(in->id) : memcmp(in->id, id, 17)) ||
            batch_paths(in->path, j->dir.path, home) || (*in->volume && !canonical(in->volume)) ||
            !memchr(in->leaf, 0, NAME_CAP) || !*in->leaf || dot(in->leaf) || strchr(in->leaf, '/') ||
            (restore ? in->metadata.filesystem != in->source.filesystem : !!in->metadata.filesystem) ||
            !in->source.filesystem || in->source.filesystem != in->parent.filesystem ||
            in->directory > 1 || in->shared > 1) return EINVAL;
        if (format == PROJECT_FORMAT) {
            size_t len = in->base_length;
            if (!len || len >= strlen(in->path) || (len > 1 && in->path[len] != '/') ||
                len != b->items[0].base_length || memcmp(in->path, b->items[0].path, len)) return EINVAL;
            ndirs += project_depth(in);
        }
        if (restore)
            for (size_t k = 0; k < i; ++k)
                if (restore_collision(in, &b->items[k])) return EINVAL;
        sum = (sum ^ in->checksum) * 1099511628211UL;
    }
    if (extra != ndirs * sizeof(file_version_t)) return EINVAL;
    if (project_checksum(sum, project_dirs(b), ndirs) != b->checksum) return EINVAL;
    intent_t *cursor = &step->intent;
    error = read_private(&step->log, cursor, sizeof(*cursor));
    if (error) return error;
    if (cursor->checksum != intent_checksum(cursor) || cursor->id[16] || !valid_id(cursor->id)) return EINVAL;
    /* Staging adds a private temporary name and the metadata version. */
    intent_t original;
    memcpy(&original, cursor, sizeof(original));
    if (!restore) {
        strcpy(original.id, id);
        original.metadata = (file_version_t){0};
        original.checksum = intent_checksum(&original);
    }
    for (*index = 0; *index < b->count; ++*index)
        if (!memcmp(&original, &b->items[*index], sizeof(original))) return 0;
    return EINVAL;
}

/* Keep the cursor until the next intent is durable. Unlike finish_move,
 * completing a document must not unlink the only progress record. */
static int commit_document(trash_move_t *m, bool published) {
    int from = -1, to = -1;
    int error = sync_directory(&m->trash.info);
    if (!error) error = pin_directory(&m->parent, &from);
    if (!error) error = pin_directory(&m->trash.files, &to);
    if (!error && !published) error = publish_trash(&m->src, &m->trash, &m->record, m->dst);
    if (to >= 0 && fsync(to) && !error) error = errno;
    if (from >= 0 && fsync(from) && !error) error = errno;
    if (to >= 0 && close(to) && !error) error = errno;
    if (from >= 0 && close(from) && !error) error = errno;
    return error;
}

/* A source replacement blocks publication, but need not strand our private
 * reservation. Only release an exactly matching sidecar with no payload. */
static int cancel_document(trash_move_t *m) {
    if (!m->intent.metadata.filesystem) return 0;
    int error = reopen_move(m);
    if (error) return error;
    bool record, stage;
    error = slot(m->record.path, &m->record.version, &record);
    if (!error) error = slot(m->stage.path, &m->stage.version, &stage);
    if (error) return error;
    if (record && stage) return EAGAIN;
    if (record || stage) {
        /* Guard the source directory, not the changed document. discard_info
         * independently checks the payload slot under the publication epoch. */
        error = discard_info(stage ? &m->stage : &m->record, m->dst, &m->parent, &m->trash);
        if (error) return error;
        ++m->trash.info.version.changes;
    }
    return sync_directory(&m->trash.info);
}

static int run_batch(journal_t *j, batch_t *b, trash_move_t *plan, trash_move_t *step,
                     size_t index, enum recovery_action action) {
    static const char *const labels[] = {"planned", "staged", "reserved", "moved", "restored", "removed"};
    int error = 0;
    if (action != LIST && fsync(j->fd)) return errno;
    const file_version_t *dirs = project_dirs(b);
    for (size_t i = 0; i < b->count; ++i) {
        const file_version_t *chain = dirs;
        if (b->items[i].format == PROJECT_FORMAT) dirs += project_depth(&b->items[i]);
        if (i < index || (action == LIST && i > index)) {
            if (action == LIST && batch_line(b->id, i, i < index ? "completed" : "pending", b->items[i].path))
                return EIO;
            continue;
        }
        if (i > index) {
            entry_t log = step->log;
            memset(step, 0, sizeof(*step));
            step->log = log;
            memcpy(&step->intent, &b->items[i], sizeof(step->intent));
            error = save_intent(j, step);
            if (error) return error;
        }
        /* A crash before stage_info saved its version can leave an unowned
         * .part. Never adopt or remove it, even if the contents match. */
        if (!step->intent.metadata.filesystem && action == RESUME) {
            unsigned long key;
            if (getentropy(&key, sizeof(key))) return errno;
            snprintf(step->intent.id, sizeof(step->intent.id), "%016lx", key);
        }
        strcpy(step->id, step->intent.id);
        enum move_state state = PLANNED;
        error = verify(&plan->log);
        if (!error) error = verify(&step->log);
        if (error) return error;
        error = inspect_move(step, &state);
        if (!error && step->intent.format == PROJECT_FORMAT && state < MOVED && action != ROLLBACK) {
            step->src.ancestors = chain;
            step->src.base_length = step->intent.base_length;
            error = verify_ancestors(&step->src);
        }
        if (!error && action != ROLLBACK && state < MOVED &&
            !same(&step->parent.version, &step->intent.parent)) error = EAGAIN;
        if (action == LIST || error) {
            if (batch_line(b->id, i, error ? "conflict" : labels[state], step->intent.path)) return EIO;
            if (action == LIST) continue;
        }
        if (action == ROLLBACK && (error || state < MOVED)) {
            error = cancel_document(step);
            if (error) return error;
            break;
        }
        if (error) return error;
        if (state == PLANNED) error = stage_info(j, step);
        if (!error && state <= STAGED) error = expose_info(step);
        if (!error) error = commit_document(step, state >= MOVED);
        if (error) return error;
        if (action == ROLLBACK) break;
        if (verbose && batch_line(b->id, i, state >= RESTORED ? labels[state] : "moved", step->intent.path))
            return EIO;
    }
    if (action == LIST) return error;
    error = update_log(j, plan, NULL);
    return error ? error : update_log(j, step, NULL);
}

static int publish_batch(journal_t *j, batch_t *b, trash_move_t *plan, trash_move_t *step) {
    int error = batch_names(j, b->id, plan, step);
    if (error) return error;
    memcpy(&step->intent, &b->items[0], sizeof(step->intent));
    error = save_intent(j, step);
    if (!error) error = save_batch(j, plan, b);
    if (error && !plan->log.version.filesystem && step->log.version.filesystem)
        update_log(j, step, NULL);
    return error;
}

/* A restore plan keeps the pair IDs, including when the live paths are
 * redirected. The exact intent in .step divides the durable prefix from
 * the untouched suffix. Only this one entry may be between rename and unlink. */

static int probe_restore(journal_t *j, trash_move_t *m, bool current, enum restore_state *state) {
    /* A single-entry recovery must be resolved with its original target. */
    strcpy(m->id, m->intent.id);
    int error = log_path(j, m);
    if (error) return error;
    struct stat st;
    if (!lstat(m->log.path, &st)) return EBUSY;
    if (errno != ENOENT) return errno;
    entry_t *dirs[] = {&m->parent, &m->trash.files, &m->trash.info};
    for (size_t i = 0; i < 3; ++i) {
        int fd = -1;
        error = pin_directory(dirs[i], &fd);
        if (fd >= 0 && close(fd) && !error) error = errno;
        if (error) return error;
    }
    return restore_step(j, m, current ? PROBE_CURRENT : PROBE_NEW, state);
}

static int plan_restores(journal_t *j, batch_t *b, const char *destination, bool preview,
                         bool skip_conflicts, bool rename_conflicts) {
    unsigned *hits = calloc(b->count, sizeof(*hits));
    if (!hits) return ENOMEM;
    char (*originals)[PATH_CAP] = calloc(b->count, sizeof(*originals));
    if (!originals) { free(hits); return ENOMEM; }
    restore_search_t search = {.requests = b->items, .count = b->count, .hits = hits};
    int error = find_pairs(&search);
    enum { READY, SKIP, INVALID } status[BATCH_MAX] = {0};
    entry_t folder = {0};
    int folder_error = destination ? restore_folder(destination, &folder) : 0;
    if (folder_error) report("inspect restore directory", destination, folder_error);
    for (size_t i = 0; i < b->count; ++i) {
        intent_t *in = &b->items[i];
        int problem = 0;
        const char *reason = NULL;
        enum restore_state state = PAYLOAD_PENDING;
        if (!*in->id) {
            problem = EINVAL;
            reason = "invalid ID";
        } else if (hits[i] != 1) {
            problem = hits[i] ? EEXIST : ENOENT;
            reason = hits[i] ? "ambiguous ID" : "missing or changed pair";
        } else if (folder_error) problem = folder_error;
        else {
            trash_move_t m = {0};
            memcpy(&m.intent, in, sizeof(*in));
            strcpy(originals[i], in->path);
            problem = plan_restore(j, &m, search.home, destination ? &folder : NULL,
                                   rename_conflicts, b->items, i, originals);
            memcpy(in, &m.intent, sizeof(*in));
            if (!problem) problem = probe_restore(j, &m, false, &state);
            if (state == NAME_OCCUPIED) reason = "target exists";
            if (problem == ENOENT && !in->parent.filesystem) reason = "original directory unavailable";
            if (problem == EBUSY) reason = "pending single restore";
        }
        if (problem) {
            status[i] = skip_conflicts && state == NAME_OCCUPIED ? SKIP : INVALID;
            fprintf(stderr, "rm: restore record %zu (%s): %s: %s\n", i + 1, in->id,
                    status[i] == SKIP ? "skipping" : "conflict",
                    reason ? reason : strerror(problem));
            if (!error && status[i] == INVALID) error = problem;
        }
    }
    /* Check the entire selection before filtering. Even a skipped name may
     * be an ancestor of another target, or hide a repeated approval. */
    for (size_t i = 0; i < b->count; ++i) {
        intent_t *in = &b->items[i];
        if (!*in->id) continue;
        unsigned reported = 0;
        for (size_t k = 0; k < i; ++k) {
            intent_t *prev = &b->items[k];
            bool duplicate = !strcmp(in->id, prev->id);
            if (!duplicate && (hits[i] != 1 || hits[k] != 1 || !restore_collision(in, prev))) continue;
            bool alias = identity(in->files, prev->files) && !strcmp(in->leaf, prev->leaf);
            bool nested = strcmp(in->path, prev->path) &&
                          (inside(in->path, prev->path) || inside(prev->path, in->path));
            bool skippable = skip_conflicts && !duplicate && !alias && !nested;
            /* Bound diagnostics even for thousands of identical records. */
            unsigned kind = duplicate ? 1 : alias ? 2 : nested ? 4 : 8;
            if (!(reported & kind)) {
                fprintf(stderr, "rm: restore records %zu and %zu: %s%s\n", k + 1, i + 1,
                        duplicate ? "duplicate ID" : alias ? "same Trash payload" :
                        nested ? "unsupported directory dependency" : "same target name",
                        skippable ? "; skipping both" : "");
                reported |= kind;
            }
            if (!skippable) {
                status[i] = status[k] = INVALID;
                if (!error) error = nested ? EINVAL : EEXIST;
            } else {
                if (status[i] == READY) status[i] = SKIP;
                if (status[k] == READY) status[k] = SKIP;
            }
        }
    }
    /* Only approved, independent entries belong to the durable plan. Replay
     * must never reconsider a skipped name if it subsequently becomes free. */
    size_t kept = 0;
    for (size_t i = 0; i < b->count; ++i) {
        intent_t *in = &b->items[i];
        if ((preview || status[i] != READY) && restore_report(*in->id ? in->id : "invalid", i,
                originals[i], in->path,
                status[i] == INVALID ? "conflict" : status[i] == SKIP ? "skipped" : "restore")) error = EIO;
        if (status[i] != READY) continue;
        if (kept != i) memcpy(&b->items[kept], in, sizeof(*in));
        ++kept;
    }
    b->count = kept;
    free(originals);
    free(hits);
    return error;
}

static int run_restore_batch(journal_t *j, batch_t *b, trash_move_t *plan, trash_move_t *step,
                             size_t index, enum recovery_action action) {
    if (action == ROLLBACK) {
        fprintf(stderr, "rm: restore operation %s can only be resumed\n", b->id);
        return EINVAL;
    }
    /* Recheck the entire uncommitted suffix before advancing even one step.
     * Earlier targets may already have been edited or moved by their owner. */
    int error = 0;
    for (size_t i = 0; i < b->count; ++i) {
        intent_t *in = &b->items[i];
        int problem = 0;
        enum restore_state observed = PAYLOAD_PENDING;
        char original[PATH_CAP] = {0};
        if (i >= index) {
            trash_move_t m = {0};
            memcpy(&m.intent, in, sizeof(*in));
            problem = reopen_move(&m);
            if (!problem) problem = probe_restore(j, &m, i == index, &observed);
            strcpy(original, m.original);
        }
        if (problem) {
            report("resume Trash restore", in->id, problem);
            error = problem;
        }
        if (action == LIST || problem) {
            const char *state = problem ? "restore conflict" :
                                i < index || observed == RECORD_REMOVED ? "restored" :
                                observed == CLEANUP_PENDING ? "restored; metadata pending" :
                                i == index ? "restoring" : "restore pending";
            if (restore_report(b->id, i, original, in->path, state)) return EIO;
        }
    }
    if (error || action == LIST) return error;
    for (size_t i = index; i < b->count; ++i) {
        step->original[0] = 0;
        error = verify(&plan->log);
        if (!error) error = verify(&step->log);
        if (!error && i > index) {
            entry_t log = step->log;
            memset(step, 0, sizeof(*step));
            step->log = log;
            memcpy(&step->intent, &b->items[i], sizeof(step->intent));
            error = save_intent(j, step);
        }
        if (!error) error = reopen_move(step);
        if (!error) error = finish_restore(j, step, false, true);
        if (error) {
            report("restore Trash entry", b->items[i].id, error);
            restore_report(b->id, i, step->original, b->items[i].path, "restore interrupted");
            return error;
        }
        if ((verbose || step->intent.restore_suffix) &&
            restore_report(b->id, i, step->original, step->intent.path, "restored")) return EIO;
    }
    error = update_log(j, plan, NULL);
    return error ? error : update_log(j, step, NULL);
}

static int trash_restore_batch(const char *file, const char *destination, bool preview,
                               bool skip_conflicts, bool rename_conflicts) {
    batch_t *b = calloc(1, sizeof(*b) + BATCH_MAX * sizeof(intent_t));
    journal_t j = {.fd = -1};
    trash_move_t plan = {0}, step = {0};
    int error = b ? read_batch(b, NULL, file, NULL) : ENOMEM;
    if (!error && b->count) {
        error = open_journal(&j, NULL, false);
        if (error == ENOENT && j.fd < 0) error = 0;
        if (!error) error = plan_restores(&j, b, destination, preview, skip_conflicts, rename_conflicts);
    }
    if (!error && b->count && !preview) {
        if (j.fd < 0) error = open_journal(&j, NULL, true);
        unsigned long key;
        if (!error && getentropy(&key, sizeof(key))) error = errno;
        if (!error) {
            snprintf(b->id, sizeof(b->id), "%016lx", key);
            b->checksum = strtoul(b->id, NULL, 16);
            for (size_t i = 0; i < b->count; ++i) {
                intent_t *in = &b->items[i];
                in->checksum = intent_checksum(in);
                b->checksum = (b->checksum ^ in->checksum) * 1099511628211UL;
            }
            error = publish_batch(&j, b, &plan, &step);
        }
        if (!error) {
            fprintf(stderr, "rm: Trash restore %s (%lu entries)\n", b->id, b->count);
            error = run_restore_batch(&j, b, &plan, &step, 0, RESUME);
        }
        if (error && plan.log.version.filesystem)
            fprintf(stderr, "rm: retry with rm --trash-resume %s\n", b->id);
    }
    if (j.fd >= 0 && close(j.fd) && !error) error = errno;
    free(b);
    if (error) report("process Trash restore list", file, error);
    return error || fflush(stdout) || ferror(stdout);
}

static int trash_batch(const char *file, bool preview, const char *base) {
    batch_t *b = calloc(1, sizeof(*b) + BATCH_MAX * sizeof(intent_t));
    entry_t *parents = calloc(BATCH_MAX, sizeof(*parents));
    journal_t j = {.fd = -1};
    trash_move_t plan = {0}, step = {0};
    project_t project = {.fd = -1};
    int error = b && parents ? 0 : ENOMEM;
    if (!error && base) {
        error = open_project(&project, base);
        if (error) report("pin project directory", base, error);
    }
    if (!error) error = read_batch(b, parents, file, base ? &project : NULL);
    if (!error && project.count) {
        size_t expected = 0;
        for (size_t i = 0; i < b->count; ++i) expected += project_depth(&b->items[i]);
        if (expected != project.count) error = EINVAL;
    }
    if (!error && project.count) {
        size_t bytes = project.count * sizeof(file_version_t);
        batch_t *packed = realloc(b, sizeof(*b) + b->count * sizeof(intent_t) + bytes);
        if (!packed) error = ENOMEM;
        else {
            b = packed;
            memcpy(b->items + b->count, project.dirs, bytes);
        }
    }
    free(project.dirs);
    if (!error) error = verify_batch(b, parents);
    if (!error && preview) {
        for (size_t i = 0; !error && i < b->count; ++i)
            error = batch_line("preview", i, "move to Trash", b->items[i].path);
    } else if (!error && b->count) {
        unsigned long key;
        if (getentropy(&key, sizeof(key))) error = errno;
        if (!error) {
            snprintf(b->id, sizeof(b->id), "%016lx", key);
            error = plan_batch(b, parents, &j);
            if (!error && base) b->checksum = project_checksum(b->checksum, project_dirs(b), project.count);
        }
        if (!error) error = publish_batch(&j, b, &plan, &step);
        if (!error) {
            fprintf(stderr, "rm: Trash operation %s (%lu entries)\n", b->id, b->count);
            error = run_batch(&j, b, &plan, &step, 0, RESUME);
        }
        if (error && plan.log.version.filesystem)
            fprintf(stderr, "rm: --trash-resume %s or --trash-rollback %s\n", b->id, b->id);
    }
    if (j.fd >= 0 && close(j.fd) && !error) error = errno;
    if (project.fd >= 0 && close(project.fd) && !error) error = errno;
    free(parents);
    free(b);
    if (error) report("process Trash list", file, error);
    return error || fflush(stdout) || ferror(stdout);
}

static int recover_batch(journal_t *j, const char *id, enum recovery_action action) {
    trash_move_t plan = {0}, step = {0};
    batch_t *b = NULL;
    size_t index = 0;
    int error = load_batch(j, id, &plan, &step, &b, &index);
    if (error == ENOENT && !b && action != LIST) {
        if (action == RESUME) {
            error = load_intent(j, &step, id, 2);
            if (error != ENOENT) {
                if (!error) error = reopen_move(&step);
                if (!error) error = restore_single(j, &step, false, false);
                return error ? report("resume Trash restore", id, error) : 0;
            }
        }
        return recover_one(j, id, action);
    }
    if (!error && b->items[0].format == 2)
        error = run_restore_batch(j, b, &plan, &step, index, action);
    else if (!error) error = run_batch(j, b, &plan, &step, index, action);
    free(b);
    return error ? report("resolve Trash batch", id, error) : 0;
}

static int recover_operations(enum recovery_action action, int count, char **ids) {
    int status = action == LIST ? recover_trash(LIST, 0, NULL) : 0;
    journal_t j = {.fd = -1};
    int error = open_journal(&j, NULL, false);
    if (error) {
        if (action != LIST || error != ENOENT) status = report("open Trash journal", j.dir.path, error);
    } else if (action != LIST) {
        for (int i = 0; i < count; ++i)
            if (recover_batch(&j, ids[i], action)) status = 1;
    } else {
        DIR *dir = fdopendir(j.fd);
        if (!dir) status = report("list Trash journal", j.dir.path, errno);
        else {
            for (;;) {
                errno = 0;
                struct dirent *d = readdir(dir);
                if (!d) {
                    if (errno == EINTR) continue;
                    if (errno) status = report("list Trash journal", j.dir.path, errno);
                    break;
                }
                const char *name = d->d_name;
                if (strlen(name) != 27 || strncmp(name, "batch-", 6) || strcmp(name + 22, ".plan")) continue;
                char id[17] = {0};
                memcpy(id, name + 6, 16);
                if (!valid_id(id) || recover_batch(&j, id, LIST)) status = 1;
            }
            if (closedir(dir)) status = 1;
            j.fd = -1;
        }
    }
    if (j.fd >= 0 && close(j.fd)) status = 1;
    return status || fflush(stdout) || ferror(stdout);
}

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
                    "       rm --trash [--dry-run] [-v] [--base-directory=DIR] --files0-from=FILE\n"
                    "       With DIR, use relative project paths only (no '..' or symbolic links).\n"
                    "       FILE: NUL-terminated paths (- for stdin), up to 4096 paths / 512 KiB\n"
                    "       rm --trash-list\n"
                    "       rm --trash-contents [--ids0]\n"
                    "       rm --trash-restore [--dry-run] [--rename-conflicts] [-v] ID [DIRECTORY]\n"
                    "       rm --trash-restore [--dry-run] [--skip-conflicts|--rename-conflicts] [-v] --ids0-from=FILE [DIRECTORY]\n"
                    "       --ids0 writes NUL-terminated IDs; use FILE=- for stdin (up to 4096 IDs).\n"
                    "       --skip-conflicts leaves occupied and competing names in Trash.\n"
                    "       --rename-conflicts chooses free names such as 'report (1).pdf'.\n"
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
        const char *file = NULL, *args[2] = {0};
        int nargs = 0;
        bool preview = false, skip_conflicts = false, rename_conflicts = false, options = true;
        for (int i = 2; i < argc; ++i) {
            const char *arg = argv[i];
            if (options && !strcmp(arg, "--")) options = false;
            else if (options && !strcmp(arg, "--dry-run")) preview = true;
            else if (options && !strcmp(arg, "--skip-conflicts")) skip_conflicts = true;
            else if (options && !strcmp(arg, "--rename-conflicts")) rename_conflicts = true;
            else if (options && (!strcmp(arg, "-v") || !strcmp(arg, "--verbose"))) verbose = true;
            else if (options && !strncmp(arg, "--ids0-from=", 12)) {
                if (file || !arg[12]) return usage();
                file = arg + 12;
            } else if (nargs < 2 && (!options || *arg != '-')) args[nargs++] = arg;
            else return usage();
        }
        if (skip_conflicts && rename_conflicts) return usage();
        if (rename_conflicts) verbose = true;
        if (file && nargs <= 1)
            return trash_restore_batch(file, args[0], preview, skip_conflicts, rename_conflicts);
        if (!file && nargs && valid_id(args[0]) && !skip_conflicts)
            return trash_restore(args[0], args[1], preview, rename_conflicts);
        return usage();
    }
    if (argc > 1 && (!strcmp(argv[1], "--trash-resume") || !strcmp(argv[1], "--trash-rollback"))) {
        if (argc < 3) return usage();
        for (int i = 2; i < argc; ++i) if (!valid_id(argv[i])) return usage();
        return recover_operations(!strcmp(argv[1], "--trash-resume") ? RESUME : ROLLBACK, argc - 2, argv + 2);
    }
    int count = 0, status = 0;
    bool options = true, preview = false;
    const char *list = NULL, *base = NULL;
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
        if (!strncmp(arg, "--base-directory=", 17)) {
            if (base || !arg[17]) return usage();
            base = arg + 17;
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
    if (list || preview || base) {
        if (!list || !trash || count || interactive || force || recursive || directories) return usage();
        return trash_batch(list, preview, base);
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
