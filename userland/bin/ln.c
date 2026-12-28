/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <stdio.h>
#include <stdbool.h>
#include <fcntl.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define RETRY(call) ({ __typeof__(call) rc_; do { rc_ = (call); } while (rc_ < 0 && errno == EINTR); rc_; })
#include "sparse_ranges.h"

enum path_mode { EXISTING, MISSING, LEXICAL };

static int path_error(int error) {
    errno = error;
    return -1;
}

static int link_text(const char *path, const struct stat *st, char *out) {
    if (!S_ISLNK(st->st_mode)) return path_error(EINVAL);
    ssize_t n = readlink(path, out, PATH_MAX);
    if (n < 0) return -1;
    if (n >= PATH_MAX || n < st->st_size) return path_error(ENAMETOOLONG);
    if (!n) return path_error(ENOENT);
    out[n] = 0;
    return 0;
}

/* Expand a link before processing the next component, especially '..'.
 * Keep separators in the pending suffix so a final slash requires a directory. */
static int resolve_path(const char *path, enum path_mode mode, char out[PATH_MAX]) {
    struct stat st;
    if (!*path) return path_error(ENOENT);
    if (strlen(path) >= PATH_MAX) return path_error(ENAMETOOLONG);
    char pending[PATH_MAX], text[PATH_MAX];
    strcpy(pending, path);
    if (*path == '/') strcpy(out, "/");
    else if (!getcwd(out, PATH_MAX)) return -1;
    const char *p = pending;
    unsigned hops = 0;
    while (*p) {
        while (*p == '/') ++p;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') ++p;
        size_t n = p - start;
        if (n == 1 && *start == '.') continue;
        if (n == 2 && !memcmp(start, "..", 2)) {
            char *slash = strrchr(out, '/');
            if (!slash) return path_error(ENOENT);
            slash[slash == out] = 0;
            continue;
        }
        size_t parent = strlen(out), pos = parent + (parent > 1);
        if (n > NAME_MAX || pos + n >= PATH_MAX) return path_error(ENAMETOOLONG);
        if (parent > 1) out[parent] = '/';
        memcpy(out + pos, start, n);
        out[pos + n] = 0;
        if (mode == LEXICAL) continue;
        if (lstat(out, &st)) {
            if (mode == MISSING && (errno == ENOENT || errno == ENOTDIR)) continue;
            return -1;
        }
        if (S_ISLNK(st.st_mode)) {
            if (++hops > 40) return path_error(ELOOP);
            if (link_text(out, &st, text)) return -1;
            size_t len = strlen(text), tail = strlen(p);
            if (len + tail >= PATH_MAX) return path_error(ENAMETOOLONG);
            memmove(pending + len, p, tail + 1);
            memcpy(pending, text, len);
            out[*text == '/' ? 1 : parent] = 0;
            p = pending;
        } else if (*p && mode != MISSING && !S_ISDIR(st.st_mode)) return path_error(ENOTDIR);
    }
    return 0;
}

static bool symbolic, force, relative, no_deref, exact;
static bool repair;
static char old_root[PATH_MAX], old_physical[PATH_MAX], new_root[PATH_MAX];

static int join(char *out, const char *dir, const char *name, size_t n) {
    size_t len = strlen(dir);
    bool sep = len && dir[len - 1] != '/';
    if (len + sep + n >= PATH_MAX) return path_error(ENAMETOOLONG);
    memcpy(out, dir, len);
    if (sep) out[len++] = '/';
    memcpy(out + len, name, n);
    out[len + n] = 0;
    return 0;
}

static int relative_text(const char *source, const char *dir, char *out) {
    char absolute[PATH_MAX], parent[PATH_MAX];
    if (resolve_path(source, MISSING, absolute) || resolve_path(dir, EXISTING, parent)) return -1;
    const char *a = absolute + 1, *b = parent + 1;
    while (*a && *b) {
        size_t n = strcspn(a, "/");
        if (n != strcspn(b, "/") || memcmp(a, b, n)) break;
        a += n;
        b += n;
        if (*a) ++a;
        if (*b) ++b;
    }
    size_t used = 0;
    while (*b) {
        if (used + 3 >= PATH_MAX) return path_error(ENAMETOOLONG);
        memcpy(out + used, "../", 3);
        used += 3;
        b += strcspn(b, "/");
        if (*b) ++b;
    }
    if (!*a && used) --used;
    else if (!*a) a = ".";
    if (used + strlen(a) >= PATH_MAX) return path_error(ENAMETOOLONG);
    strcpy(out + used, a);
    return 0;
}

static bool same(file_version_t a, file_version_t b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

static bool backup, numbered;
static const char *suffix = "~";
static char **batch;
static int batch_count;
static char **planned_backups;

static const char *leaf(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static const char *source_name(const char *source, size_t *len) {
    const char *end = source + strlen(source);
    while (end > source && end[-1] == '/') --end;
    const char *base = end;
    while (base > source && base[-1] != '/') --base;
    *len = end - base;
    return base;
}

/* A later operand must never replace a backup made by this invocation. */
static bool reserved(const char *name) {
    for (int i = 0; i < batch_count; ++i) {
        size_t len;
        const char *base = source_name(batch[i], &len);
        if (strlen(name) == len && !memcmp(name, base, len)) return true;
        if (planned_backups && planned_backups[i] && !strcmp(name, leaf(planned_backups[i]))) return true;
    }
    return false;
}

static int backup_name(const char *dest, char *saved) {
    for (unsigned n = numbered ? 1 : 0;; ++n) {
        int len = n ? snprintf(saved, PATH_MAX, "%s.~%u~", dest, n)
                    : snprintf(saved, PATH_MAX, "%s%s", dest, suffix);
        if (len < 0 || len >= PATH_MAX || strlen(leaf(saved)) > NAME_MAX)
            return path_error(ENAMETOOLONG);
        struct stat st;
        if (!reserved(leaf(saved)) && lstat(saved, &st)) {
            if (errno == ENOENT) return 0;
            return -1;
        }
        if (n == UINT_MAX) return path_error(EEXIST);
    }
}

static int check_version(const char *path, int fd, file_version_t expected) {
    file_version_t now;
    if (fd >= 0 ? fversion(fd, &now) : szpont_lversion(path, &now)) return -1;
    return same(now, expected) && now.changes == expected.changes ? 0 : path_error(EAGAIN);
}

static int stage_link(const char *dir, const char *source, const char *saved, char *tmp,
                      file_version_t *staged) {
    for (unsigned i = 0; i < 64; ++i) {
        char name[64];
        snprintf(name, sizeof(name), ".ln-%ld-%u", (long)getpid(), i);
        if ((saved && !strcmp(name, leaf(saved))) || reserved(name)) continue;
        if (join(tmp, dir, name, strlen(name))) return -1;
        if (!(symbolic ? szpont_stage(tmp, source, staged) : link(source, tmp))) {
            if (!symbolic) ++staged->changes;
            return 0;
        }
        if (errno != EEXIST) return -1;
    }
    return path_error(EEXIST);
}

static void discard(const char *dir, file_version_t parent, const char *tmp, file_version_t staged) {
    file_version_t now;
    unsigned long epoch = szpont_tree_epoch();
    if (szpont_lversion(dir, &now) || !same(now, parent) ||
        szpont_publish_link(tmp, NULL, &staged, NULL, &now, epoch))
        fprintf(stderr, "ln: %s: cannot confirm staging cleanup\n", tmp);
}

enum publication { UNCONFIRMED, PUBLISHED, SYNC_FAILED };

/* Never retry a rename after a late error. A missing stage alone does not
 * establish publication; check the exact version at the intended name. */
static int publish(const char *dir, file_version_t parent, const char *tmp, file_version_t staged,
                   const char *dest, const file_version_t *old, unsigned long epoch, int fd,
                   enum publication *result) {
    int error = 0;
    if (szpont_publish_link(tmp, dest, &staged, old, &parent, epoch)) {
        error = errno;
        epoch = szpont_tree_epoch();
        file_version_t now;
        if (!szpont_lversion(dir, &now) && same(now, parent) &&
            !check_version(dest, -1, staged) && szpont_lversion(tmp, &now) && errno == ENOENT &&
            epoch == szpont_tree_epoch()) {
            fprintf(stderr, "ln: %s: published despite error: %s\n", dest, strerror(error));
        } else {
            discard(dir, parent, tmp, staged);
            return path_error(error);
        }
    }
    if (result) *result = PUBLISHED;
    if (fd >= 0 && RETRY(fsync(fd))) {
        int sync_error = errno;
        if (result) *result = SYNC_FAILED;
        fprintf(stderr, "ln: %s: published; cannot sync %s: %s\n", dest, dir, strerror(sync_error));
        return path_error(sync_error);
    }
    return error ? path_error(error) : 0;
}

/* Windows may include holes at either boundary. Probe at the smallest
 * Ext2 block size and batch adjacent data, also on sequential fallback. */
static int copy_ranges(int in, int out, off_t size, file_version_t *copy) {
    static const char zeros[1024];
    char buf[16384];
    SparseRange range = {.fd = in};
    off_t written = 0;
    for (off_t pos = 0; pos < size;) {
        size_t count;
        int error = sparse_window(&range, &pos, size, buf, sizeof(buf), &count);
        if (error) return error;
        if (!count) break;
        size_t start = 0;
        for (size_t i = 0; i < count;) {
            size_t n = count - i < sizeof(zeros) ? count - i : sizeof(zeros);
            bool hole = !memcmp(buf + i, zeros, n);
            i += n;
            if (!hole && i < count) continue;
            size_t end = hole ? i - n : i;
            while (start < end) {
                ssize_t w = RETRY(pwrite(out, buf + start, end - start, pos + (off_t)start));
                if (w <= 0) return w ? errno : EIO;
                ++copy->changes;
                start += w;
                written = pos + (off_t)start;
            }
            start = i;
        }
        pos += count;
    }
    if (written < size) {
        if (RETRY(ftruncate(out, size))) return errno;
        ++copy->changes;
    }
    return 0;
}

/* Copy to a private, independent inode: an open writer or another hard
 * link to the old document must not be able to change the backup later. */
static int copy_document(const char *dest, file_version_t old, off_t size, int out, file_version_t *copy) {
    int in = open(dest, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (in < 0) return -1;
    struct stat current;
    int error = 0;
    if (check_version(NULL, in, old) || RETRY(fstat(in, &current))) error = errno;
    else if (!S_ISREG(current.st_mode) || size < 0 || current.st_size != size) error = EAGAIN;
    else error = copy_ranges(in, out, size, copy);
    if (!error && (check_version(NULL, in, old) || RETRY(fsync(out)) ||
                   check_version(NULL, out, *copy))) error = errno;
    if (!error) error = sparse_compare(in, out, size);
    if (!error && (check_version(NULL, in, old) || check_version(NULL, out, *copy))) error = errno;
    if (close(in) && !error) error = errno;
    return error ? path_error(error) : 0;
}

static int save_backup(const char *dir, file_version_t *parent, int fd, const char *dest,
                       file_version_t old, const struct stat *st, const char *saved, file_version_t *copy) {
    char tmp[PATH_MAX], text[PATH_MAX];
    bool symlink = S_ISLNK(st->st_mode);
    if (check_version(NULL, fd, *parent) || check_version(dir, -1, *parent) ||
        check_version(dest, -1, old)) return -1;
    if (symlink && link_text(dest, st, text)) return -1;
    int out = -1;
    for (unsigned i = 0;; ++i) {
        if (i == 64) return path_error(EEXIST);
        char name[64];
        snprintf(name, sizeof(name), ".ln-backup-%ld-%u", (long)getpid(), i);
        if (!strcmp(name, leaf(saved)) || reserved(name)) continue;
        if (join(tmp, dir, name, strlen(name))) return -1;
        if (symlink) {
            if (!szpont_stage(tmp, text, copy)) break;
        } else {
            out = openat(fd, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
            if (out >= 0) break;
        }
        if (errno != EEXIST) return -1;
    }
    ++parent->changes;
    int error = 0;
    if (out >= 0) {
        struct stat initial;
        if (fversion(out, copy) || fstat(out, &initial)) error = errno;
        else if (copy->changes || initial.st_size || initial.st_nlink != 1) {
            *copy = (file_version_t){0};
            error = EAGAIN;
        } else if (copy_document(dest, old, st->st_size, out, copy)) error = errno;
        if (close(out) && !error) error = errno;
    }
    unsigned long epoch = szpont_tree_epoch();
    if (!error && (check_version(NULL, fd, *parent) || check_version(dir, -1, *parent) ||
                   check_version(dest, -1, old) || check_version(tmp, -1, *copy))) error = errno;
    if (!error && (!epoch || epoch != szpont_tree_epoch())) error = EAGAIN;
    if (error) {
        if (copy->filesystem) discard(dir, *parent, tmp, *copy);
        else fprintf(stderr, "ln: %s: cannot verify staging file\n", tmp);
        return path_error(error);
    }
    /* NULL destination version enforces no-replace even after the name scan. */
    if (publish(dir, *parent, tmp, *copy, saved, NULL, epoch, fd, NULL)) return -1;
    ++parent->changes;
    return check_version(NULL, fd, *parent);
}

static int backed_replace(const char *dir, file_version_t parent, const char *dest, file_version_t old,
                          const struct stat *st, const char *saved, const char *tmp, file_version_t staged) {
    file_version_t copy = {0};
    int fd = open(dir, O_RDONLY | O_DIRECTORY);
    int error = 0;
    if (fd < 0 || check_version(NULL, fd, parent) ||
        save_backup(dir, &parent, fd, dest, old, st, saved, &copy)) error = errno;

    /* Bind the durable backup to the epoch used for final publication. */
    unsigned long epoch = szpont_tree_epoch();
    if (!error && check_version(saved, -1, copy)) error = errno;
    if (error) discard(dir, parent, tmp, staged);
    else if (publish(dir, parent, tmp, staged, dest, &old, epoch, fd, NULL)) error = errno;
    if (fd >= 0 && close(fd) && !error) error = errno;
    if (!error) return 0;
    bool retained = copy.filesystem && !check_version(saved, -1, copy);
    fprintf(stderr, "ln: %s: backup %s: %s\n", saved, retained ? "retained" : "not confirmed", strerror(error));
    return path_error(error);
}

/* The tree operations use vfs_path_t and vfs_entry_t, smaller than PATH_MAX. */
enum { LIST_LIMIT = 4096, BYTE_LIMIT = 256 * 1024, PATH_CAP = 256, NAME_CAP = 128 };

typedef struct {
    char *dest, *text, *dir;
    file_version_t source, alias, old, parent;
    struct stat previous;
    bool duplicate, skip;
} LinkItem;

static void show_path(FILE *stream, const char *p) {
    for (; *p; ++p) {
        unsigned char c = *p;
        if (c < 32 || c == 127 || c == '\\') fprintf(stream, "\\%03o", (unsigned)c);
        else fputc(c, stream);
    }
}

static int read_sources(const char *file, char *data) {
    bool input = !strcmp(file, "-");
    int fd = input ? STDIN_FILENO : open(file, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t used = 0;
    int error = 0;
    while (used <= BYTE_LIMIT) {
        ssize_t n = read(fd, data + used, BYTE_LIMIT + 1 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) error = errno;
        if (n <= 0) break;
        used += n;
    }
    if (!input && close(fd) && !error) error = errno;
    if (error) return path_error(error);
    if (used > BYTE_LIMIT) return path_error(E2BIG);
    if (used && data[used - 1]) {
        fprintf(stderr, "ln: missing terminating NUL\n");
        return path_error(EINVAL);
    }
    for (size_t pos = 0; pos < used;) {
        size_t len = strlen(data + pos);
        if (!len) {
            fprintf(stderr, "ln: empty source at record %d\n", batch_count + 1);
            return path_error(EINVAL);
        }
        if (len >= PATH_CAP) return path_error(ENAMETOOLONG);
        if (batch_count == LIST_LIMIT) return path_error(E2BIG);
        batch[batch_count++] = data + pos;
        pos += len + 1;
    }
    return 0;
}

static int plan_backup(int i, const char *path) {
    char saved[PATH_MAX];
    if (backup_name(path, saved)) return -1;
    if (strlen(saved) >= PATH_CAP || strlen(leaf(saved)) >= NAME_CAP) return path_error(ENAMETOOLONG);
    planned_backups[i] = strdup(saved);
    return planned_backups[i] ? 0 : path_error(ENOMEM);
}

static bool within(const char *root, const char *path) {
    size_t n = strlen(root);
    return !strncmp(root, path, n) && (n == 1 || !path[n] || path[n] == '/');
}

/* Return 1 for an unrelated entry. Only rewrite the direct target, never
 * a dangling tail reached by following some other link outside the tree. */
static int repair_target(const LinkItem *item, char *target, char *text) {
    char raw[PATH_MAX], path[PATH_MAX], normalized[PATH_MAX], resolved[PATH_MAX];
    if (link_text(item->dest, &item->previous, raw)) return -1;
    if (!resolve_path(item->dest, EXISTING, resolved)) return 1;
    if (errno != ENOENT && errno != ENOTDIR && errno != ELOOP) return -1;
    if (join(path, *raw == '/' ? "" : item->dir, raw, strlen(raw)) ||
        resolve_path(path, LEXICAL, normalized)) return -1;
    if (!within(old_root, normalized)) return 1;
    if (resolve_path(path, MISSING, resolved)) return -1;
    if (!within(old_physical, resolved)) return 1;

    const char *tail = normalized + strlen(old_root);
    if (*tail == '/') ++tail;
    if (join(path, new_root, tail, strlen(tail))) return -1;
    struct stat st;
    if (resolve_path(path, EXISTING, target) || stat(target, &st)) {
        int error = errno;
        fputs("ln: unavailable replacement: ", stderr);
        show_path(stderr, path);
        fprintf(stderr, ": %s\n", strerror(error));
        return path_error(error);
    }
    if (!within(new_root, target)) {
        fputs("ln: replacement escapes new root: ", stderr);
        show_path(stderr, target);
        fputc('\n', stderr);
        return path_error(EXDEV);
    }
    if (access(target, S_ISDIR(st.st_mode) ? X_OK : R_OK)) return -1;
    if (!S_ISDIR(st.st_mode) && raw[strlen(raw) - 1] == '/') return path_error(ENOTDIR);
    if (strlen(target) >= PATH_CAP) return path_error(ENAMETOOLONG);
    if (relative || *raw != '/') return relative_text(target, item->dir, text);
    strcpy(text, target);
    return 0;
}

static int plan_repair(LinkItem *items, int i) {
    LinkItem *item = &items[i];
    const char *path = batch[i], *name = leaf(path);
    char dir[PATH_MAX], parent[PATH_MAX], dest[PATH_MAX], target[PATH_MAX], text[PATH_MAX];
    if (strlen(path) >= PATH_CAP || strlen(name) >= NAME_CAP) return path_error(ENAMETOOLONG);
    if (lstat(path, &item->previous)) return -1;
    if (!S_ISLNK(item->previous.st_mode)) { item->skip = true; return 0; }
    if (!*name) return path_error(EINVAL);
    if (join(dir, "", path, name - path) || resolve_path(*dir ? dir : ".", EXISTING, parent) ||
        join(dest, parent, name, strlen(name))) return -1;
    if (strlen(dest) >= PATH_CAP) return path_error(ENAMETOOLONG);
    item->dest = strdup(dest);
    item->dir = strdup(parent);
    if (!item->dest || !item->dir) return path_error(ENOMEM);
    if (szpont_lversion(path, &item->old) || check_version(dest, -1, item->old)) return -1;
    int rc = repair_target(item, target, text);
    if (rc < 0) return -1;
    if (rc) { item->skip = true; return 0; }
    if (strlen(text) >= PATH_CAP) return path_error(ENAMETOOLONG);
    if (access(parent, W_OK | X_OK) || szpont_lversion(parent, &item->parent) ||
        szpont_lversion(target, &item->source)) return -1;
    item->text = strdup(text);
    if (!item->text) return path_error(ENOMEM);
    for (int j = 0; j < i; ++j) {
        if (items[j].dest && !strcmp(items[j].dest, dest)) {
            item->duplicate = true;
            return 0;
        }
    }
    return backup ? plan_backup(i, dest) : 0;
}

static int plan_link(LinkItem *items, int i, const char *dir, const char *explicit_name,
                     file_version_t parent, bool manifest) {
    LinkItem *item = &items[i];
    const char *source = batch[i];
    char path[PATH_MAX], resolved[PATH_MAX], text[PATH_MAX];
    size_t len;
    const char *name = source_name(source, &len);
    if (explicit_name) {
        name = leaf(explicit_name);
        len = strlen(name);
    }
    if (!len || (len == 1 && *name == '.') || (len == 2 && !memcmp(name, "..", 2)))
        return path_error(EINVAL);
    if (join(path, dir, name, len)) return -1;
    if (len >= NAME_CAP || strlen(path) >= PATH_CAP) return path_error(ENAMETOOLONG);
    item->dest = strdup(path);
    if (!item->dest) return path_error(ENOMEM);

    /* A plain argv symlink may deliberately point at a missing file. Lists
     * instead name existing objects relative to the caller's working dir. */
    if (manifest || !symbolic) {
        struct stat st;
        if (resolve_path(source, EXISTING, resolved) || lstat(resolved, &st) ||
            szpont_lversion(resolved, &item->source)) return -1;
        if (strcmp(source, resolved) && szpont_lversion(source, &item->alias)) return -1;
        if (S_ISDIR(st.st_mode)) {
            if (!symbolic) return path_error(EPERM);
            char folder[PATH_MAX];
            if (resolve_path(dir, EXISTING, folder)) return -1;
            size_t n = strlen(resolved);
            if (!strncmp(folder, resolved, n) && (n == 1 || !folder[n] || folder[n] == '/'))
                return path_error(ELOOP);
        } else if (!S_ISREG(st.st_mode)) return path_error(EINVAL);
        if (!symbolic && parent.filesystem != item->source.filesystem) return path_error(EXDEV);
        source = resolved;
    }
    if (relative) {
        if (relative_text(source, dir, text)) return -1;
        source = text;
    }
    if (!*source) return path_error(ENOENT);
    if (strlen(source) >= PATH_CAP) return path_error(ENAMETOOLONG);
    item->text = strdup(source);
    if (!item->text) return path_error(ENOMEM);
    for (int j = 0; j < i; ++j) {
        if (strcmp(items[j].dest, path)) continue;
        bool duplicate = item->source.filesystem ? same(items[j].source, item->source)
                                                : !strcmp(items[j].text, source);
        if (!duplicate) {
            fprintf(stderr, "ln: destination name conflict with record %d: ", j + 1);
            show_path(stderr, path);
            fputc('\n', stderr);
            return path_error(EEXIST);
        }
        item->duplicate = true;
        return 0;
    }
    if (symbolic && !manifest) {
        char target[PATH_MAX], folder[PATH_MAX];
        if (*source != '/' && join(target, dir, source, strlen(source))) return -1;
        if (resolve_path(*source == '/' ? source : target, MISSING, resolved) ||
            resolve_path(dir, EXISTING, folder) || join(target, folder, name, len)) return -1;
        if (!strcmp(target, resolved)) return path_error(ELOOP);
    }
    if (lstat(path, &item->previous)) return errno == ENOENT ? 0 : -1;
    if (!force) return path_error(EEXIST);
    mode_t mode = item->previous.st_mode;
    if (S_ISDIR(mode)) return path_error(EISDIR);
    if (!S_ISREG(mode) && !S_ISLNK(mode)) return path_error(EINVAL);
    if (szpont_lversion(path, &item->old)) return -1;
    if (same(item->old, item->source)) return path_error(symbolic ? ELOOP : EINVAL);
    if (symbolic && !manifest && S_ISREG(mode)) {
        file_version_t ref;
        if (!szpont_lversion(resolved, &ref) && same(ref, item->old)) return path_error(ELOOP);
    }
    if (backup) {
        char saved[PATH_MAX];
        if (S_ISLNK(mode)) {
            if (link_text(path, &item->previous, saved)) return -1;
        } else if (access(path, R_OK)) return -1;
        return plan_backup(i, path);
    }
    return 0;
}

static int verify_source(int i, const LinkItem *item, const char *dir, file_version_t expected) {
    char resolved[PATH_MAX];
    if (repair) {
        char text[PATH_MAX];
        if (check_version(batch[i], -1, item->old) || check_version(item->dest, -1, item->old)) return -1;
        int rc = repair_target(item, resolved, text);
        if (rc < 0) return -1;
        if (rc || strcmp(text, item->text)) return path_error(EAGAIN);
        return check_version(resolved, -1, expected);
    }
    if (item->alias.filesystem && !same(item->alias, item->source) &&
        check_version(batch[i], -1, item->alias)) return -1;
    if (resolve_path(batch[i], EXISTING, resolved) || check_version(resolved, -1, expected)) return -1;
    if (relative) {
        char text[PATH_MAX];
        if (relative_text(resolved, dir, text)) return -1;
        if (strcmp(text, item->text)) return path_error(EAGAIN);
    } else if (strcmp(resolved, item->text)) return path_error(EAGAIN);
    return 0;
}

/* Return the actual state separately from the syscall result: an error can
 * arrive after rename, including while flushing the directory. */
static int apply_link(int i, LinkItem *item, const char *dir, file_version_t *parent,
                      int fd, const char **state) {
    char tmp[PATH_MAX];
    file_version_t staged = item->source, copy = {0};
    const char *saved = planned_backups[i];
    const file_version_t *old = item->old.filesystem ? &item->old : NULL;
    unsigned long epoch = szpont_tree_epoch();
    if (check_version(dir, -1, *parent) || verify_source(i, item, dir, staged) ||
        (old && check_version(item->dest, -1, *old))) return -1;
    if (!epoch || epoch != szpont_tree_epoch()) return path_error(EAGAIN);
    if (stage_link(dir, item->text, saved, tmp, &staged)) return -1;
    ++parent->changes;
    int error = 0;
    if (saved && save_backup(dir, parent, fd, item->dest, *old, &item->previous, saved, &copy))
        error = errno;
    epoch = szpont_tree_epoch();
    file_version_t expected = symbolic ? item->source : staged;
    /* Staging and backup publication advance a target that is itself the parent. */
    if (repair && same(expected, *parent)) expected = *parent;
    if (!error && (verify_source(i, item, dir, expected) ||
                   (saved && check_version(saved, -1, copy)))) error = errno;
    enum publication result = UNCONFIRMED;
    if (error) discard(dir, *parent, tmp, staged);
    else if (publish(dir, *parent, tmp, staged, item->dest, old, epoch, fd, &result)) error = errno;
    else {
        ++parent->changes;
        return 0;
    }

    epoch = szpont_tree_epoch();
    file_version_t now;
    if (result == SYNC_FAILED) *state = "published, directory sync failed";
    else if (old && !check_version(item->dest, -1, *old)) *state = "original intact";
    else if (!check_version(item->dest, -1, staged)) {
        *state = result == PUBLISHED ? "published despite error" : "destination unconfirmed";
        /* Only undo our own publication, never a subsequent user's edit. */
        if (result == PUBLISHED && saved && copy.filesystem && !szpont_lversion(dir, &now) && same(now, *parent) &&
            !szpont_publish_link(saved, item->dest, &copy, &staged, &now, epoch)) {
            *state = fsync(fd) ? "restored, sync failed" : "restored from backup";
            return path_error(error);
        }
    } else if (old || errno != ENOENT) *state = "destination unconfirmed";
    if (saved) {
        fprintf(stderr, "ln: backup %s: ", copy.filesystem && !check_version(saved, -1, copy) ?
                "retained" : "not confirmed");
        show_path(stderr, saved);
        fputc('\n', stderr);
    }
    return path_error(error);
}

static const char *collection_error(int error) {
    if (error == EAGAIN) return "entry or directory changed during operation";
    if (error == ELOOP) return "symbolic link loop";
    return strerror(error);
}

static int collection(const char *files, const char *directory, const char *dest,
                      char **args, int count, bool preview) {
    char *data = NULL, dir[PATH_MAX];
    LinkItem *items = NULL;
    int result = 1, fd = -1, duplicates = 0, done = 0;
    const char *problem = dest;
    if (files) {
        problem = files;
        data = malloc(BYTE_LIMIT + 1);
        batch = calloc(LIST_LIMIT, sizeof(*batch));
        if (!data || !batch) goto memory;
        if (read_sources(files, data)) goto fail;
    } else {
        batch = args;
        batch_count = count;
    }
    problem = dest;
    if (repair) strcpy(dir, new_root);
    else if (directory) {
        if (join(dir, directory, "", 0)) goto fail;
    } else {
        size_t n = leaf(dest) - dest;
        if (n >= sizeof(dir)) { errno = ENAMETOOLONG; goto fail; }
        memcpy(dir, dest, n);
        dir[n] = 0;
        if (!n) strcpy(dir, "./");
    }
    file_version_t parent;
    unsigned long epoch = szpont_tree_epoch();
    if (szpont_lversion(dir, &parent)) goto fail;
    items = calloc(batch_count + 1, sizeof(*items));
    planned_backups = calloc(batch_count + 1, sizeof(*planned_backups));
    if (!items || !planned_backups) goto memory;
    int skipped = 0;
    for (int i = 0; i < batch_count; ++i) {
        problem = batch[i];
        if (repair) {
            if (plan_repair(items, i)) goto fail;
            skipped += items[i].skip;
        } else if (plan_link(items, i, dir, directory ? NULL : dest, parent, files != NULL)) goto fail;
        duplicates += items[i].duplicate;
    }
    /* Reject a replacement that would invalidate another planned source. */
    for (int i = 0; i < batch_count; ++i) {
        if (!items[i].old.filesystem) continue;
        problem = items[i].dest;
        for (int j = 0; j < batch_count; ++j) {
            if (same(items[i].old, items[j].source) || same(items[i].old, items[j].alias)) {
                errno = ELOOP;
                goto fail;
            }
        }
    }
    problem = dir;
    if (!epoch || epoch != szpont_tree_epoch()) { errno = EAGAIN; goto fail; }
    if (!repair && !preview && backup && batch_count) {
        fd = open(dir, O_RDONLY | O_DIRECTORY);
        if (fd < 0 || check_version(NULL, fd, parent)) goto fail;
    }
    for (int i = 0; i < batch_count; ++i) {
        LinkItem *item = &items[i];
        if (item->skip) continue;
        if (preview || item->duplicate) {
            FILE *out = preview ? stdout : stderr;
            fprintf(out, "ln: %s ", item->duplicate ? "duplicate" : item->old.filesystem ? "replace" : "create");
            show_path(out, item->dest);
            fputs(symbolic ? " -> " : " => ", out);
            show_path(out, item->text);
            if (planned_backups[i]) { fputs(" backup: ", out); show_path(out, planned_backups[i]); }
            fputc('\n', out);
            continue;
        }
        const char *state = "not published";
        if (repair) {
            strcpy(dir, item->dir);
            parent = item->parent;
            if (backup) {
                problem = dir;
                fd = open(dir, O_RDONLY | O_DIRECTORY);
                if (fd < 0 || check_version(NULL, fd, parent)) goto fail;
            }
        }
        if (apply_link(i, item, dir, &parent, fd, &state)) {
            int error = errno;
            fprintf(stderr, "ln: record %d: ", i + 1);
            show_path(stderr, item->dest);
            fprintf(stderr, ": %s: %s; completed=%d duplicates=%d remaining=%d\n",
                    state, collection_error(error), done, duplicates, batch_count - skipped - duplicates - done - 1);
            goto out;
        }
        if (repair && fd >= 0) {
            int rc = close(fd);
            fd = -1;
            if (rc) goto fail;
        }
        ++done;
        /* Hard-link insertion and unlinking an old alias change its inode. */
        for (int j = i + 1; j < batch_count; ++j) {
            if (repair && same(parent, items[j].parent)) items[j].parent = parent;
            if (repair && same(parent, items[j].source)) items[j].source = parent;
            if (!symbolic && same(item->source, items[j].source)) ++items[j].source.changes;
            if (same(item->old, items[j].old)) ++items[j].old.changes;
        }
    }
    if (preview && (fflush(stdout) == EOF || ferror(stdout))) goto fail;
    result = 0;
    goto out;
memory:
    errno = ENOMEM;
fail: {
        int error = errno;
        fputs("ln: ", stderr);
        show_path(stderr, problem);
        fprintf(stderr, ": %s\n", collection_error(error));
    }
out:
    if (fd >= 0 && close(fd)) { perror("ln: close directory"); result = 1; }
    for (int i = 0; i < batch_count; ++i) {
        if (items) { free(items[i].text); free(items[i].dest); free(items[i].dir); }
        if (planned_backups) free(planned_backups[i]);
    }
    free(items);
    free(planned_backups);
    if (files) free(batch);
    free(data);
    return result;
}


/* The parent spelling includes its final slash, so even a directory symlink
 * is followed. Keep the original destination version through publication. */
static int replace(const char *source, const char *dest, const char *dir,
                   unsigned long epoch, const struct stat *st) {
    file_version_t parent, old, staged;
    if (szpont_lversion(dir, &parent) || szpont_lversion(dest, &old)) return -1;
    char resolved[PATH_MAX];
    if (!symbolic) {
        if (resolve_path(source, EXISTING, resolved) || szpont_lversion(resolved, &staged)) return -1;
        if (same(staged, old)) return path_error(EINVAL);
    } else if (S_ISREG(st->st_mode)) {
        /* Do not turn the document itself into a circular reference. */
        char path[PATH_MAX];
        file_version_t referent;
        if (!relative && !szpont_lversion(source, &referent) && same(referent, old)) return path_error(EINVAL);
        if (*source != '/' && join(path, dir, source, strlen(source))) return -1;
        if (resolve_path(*source == '/' ? source : path, MISSING, resolved)) return -1;
        if (!szpont_lversion(resolved, &referent) && same(referent, old)) return path_error(EINVAL);
    }
    char tmp[PATH_MAX], saved[PATH_MAX];
    if (backup && backup_name(dest, saved)) return -1;
    if (!epoch || epoch != szpont_tree_epoch()) return path_error(EAGAIN);
    if (stage_link(dir, symbolic ? source : resolved, backup ? saved : NULL, tmp, &staged)) return -1;

    /* Both filesystems advance the parent once for insertion, and the
     * source once for an increased link count. Never adopt a replacement
     * found by looking up the temporary name after creation. */
    ++parent.changes;
    if (backup) return backed_replace(dir, parent, dest, old, st, saved, tmp, staged);
    return publish(dir, parent, tmp, staged, dest, &old, szpont_tree_epoch(), -1, NULL);
}

static int make_link(const char *source, const char *dest, unsigned long epoch, file_version_t *folder) {
    if (!*source || !*dest) return path_error(ENOENT);
    if (strlen(source) >= PATH_MAX || strlen(dest) >= PATH_MAX) return path_error(ENAMETOOLONG);
    const char *slash = strrchr(dest, '/');
    char dir[PATH_MAX] = "./", text[PATH_MAX];
    if (slash) {
        if (!slash[1]) return path_error(EISDIR);
        size_t len = slash - dest + 1;
        memcpy(dir, dest, len);
        dir[len] = 0;
    }
    if (folder) {
        file_version_t now;
        if (szpont_lversion(dir, &now)) return -1;
        if (folder->filesystem && !same(now, *folder)) return path_error(EAGAIN);
        *folder = now;
    }
    if (relative) {
        if (relative_text(source, dir, text)) return -1;
        source = text;
    }
    if (force) {
        struct stat st;
        if (!lstat(dest, &st)) {
            if (S_ISDIR(st.st_mode)) return path_error(EISDIR);
            if (!S_ISLNK(st.st_mode) && !S_ISREG(st.st_mode)) return path_error(EINVAL);
            return replace(source, dest, dir, epoch, &st);
        }
        if (errno != ENOENT) return -1;
        if (epoch != szpont_tree_epoch()) return path_error(EAGAIN);
    }
    /* Creation is exclusive. Never reinterpret EEXIST as consent to replace. */
    return symbolic ? symlink(source, dest) : link(source, dest);
}

int main(int argc, char **argv) {
    int i = 1, failed = 0;
    const char *directory = NULL, *files = NULL;
    const char *from = NULL, *to = NULL;
    bool preview = false;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; ++i) {
        if (!strcmp(argv[i], "--")) { ++i; break; }
        if (!strcmp(argv[i], "--dry-run")) { preview = true; continue; }
        if (!strcmp(argv[i], "--repair")) { repair = true; continue; }
        if (!strncmp(argv[i], "--old-root=", 11)) {
            if (from || !argv[i][11]) goto usage;
            from = argv[i] + 11;
            continue;
        }
        if (!strncmp(argv[i], "--new-root=", 11)) {
            if (to || !argv[i][11]) goto usage;
            to = argv[i] + 11;
            continue;
        }
        if (!strncmp(argv[i], "--files0-from=", 14)) {
            if (files || !argv[i][14]) goto usage;
            files = argv[i] + 14;
            continue;
        }
        if (!strncmp(argv[i], "--target-directory=", 19)) {
            if (directory || !argv[i][19]) goto usage;
            directory = argv[i] + 19;
            continue;
        }
        if (!strcmp(argv[i], "--relative")) { relative = true; continue; }
        if (!strcmp(argv[i], "--backup") || !strcmp(argv[i], "--backup=simple") ||
            !strcmp(argv[i], "--backup=numbered")) {
            backup = true;
            numbered = !strcmp(argv[i], "--backup=numbered");
            continue;
        }
        if (!strcmp(argv[i], "--suffix")) {
            if (++i == argc) goto usage;
            suffix = argv[i];
            continue;
        }
        if (!strncmp(argv[i], "--suffix=", 9)) { suffix = argv[i] + 9; continue; }
        if (!strcmp(argv[i], "-t") || !strcmp(argv[i], "--target-directory")) {
            if (directory || ++i == argc) goto usage;
            directory = argv[i];
            continue;
        }
        for (const char *p = argv[i] + 1; *p; ++p) {
            if (*p == 's') symbolic = true;
            else if (*p == 'b') backup = true;
            else if (*p == 'f') force = true;
            else if (*p == 'n') no_deref = true;
            else if (*p == 'T') exact = true;
            else if (*p == 'r') relative = true;
            else goto usage;
        }
    }
    if (!*suffix || strchr(suffix, '/')) goto usage;
    if (repair) {
        if (!from || !to || directory || exact || (files ? i != argc : i == argc)) goto usage;
        symbolic = true;
        struct stat root;
        if (resolve_path(from, LEXICAL, old_root) || resolve_path(from, MISSING, old_physical)) {
            perror(from);
            return 1;
        }
        if (resolve_path(to, EXISTING, new_root) || stat(new_root, &root)) { perror(to); return 1; }
        if (!S_ISDIR(root.st_mode)) { fprintf(stderr, "ln: %s: not a directory\n", to); return 1; }
        return collection(files, NULL, new_root, argv + i, argc - i, preview);
    }
    if (from || to || (files ? (!directory || i != argc) : i == argc) || (relative && !symbolic) ||
        (exact && (directory || argc - i != 2))) goto usage;
    if (backup) force = true;
    if (!directory && argc - i == 1) directory = ".";
    const char *dest = directory ? directory : argv[--argc];
    unsigned long epoch = force ? szpont_tree_epoch() : 0;
    struct stat st;
    if (!exact) {
        int rc = (no_deref && !directory) ? lstat(dest, &st) : stat(dest, &st);
        if (!rc && S_ISDIR(st.st_mode)) directory = dest;
        else if (directory || argc - i > 1 || (rc && errno != ENOENT)) {
            fprintf(stderr, "ln: %s: %s\n", dest, strerror(rc ? errno : ENOTDIR));
            return 1;
        }
    }
    if (files || preview) return collection(files, directory, dest, argv + i, argc - i, preview);
    file_version_t folder = {0};
    if (backup && directory) {
        batch = argv + i;
        batch_count = argc - i;
    }
    for (; i < argc; ++i) {
        char path[PATH_MAX];
        const char *source = argv[i], *name = dest;
        int rc = 0;
        if (directory) {
            size_t len;
            const char *base = source_name(source, &len);
            if (!len) rc = path_error(EINVAL);
            else rc = join(path, directory, base, len);
            if (!rc) name = path;
        }
        if (rc || make_link(source, name, epoch, batch_count > 1 ? &folder : NULL)) {
            fprintf(stderr, "ln: %s -> %s: %s\n", name, source, strerror(errno));
            failed = 1;
        }
        if (force) epoch = szpont_tree_epoch();
    }
    return failed;
usage:
    fprintf(stderr, "usage: ln [-sfbnrT] [OPTIONS] [--] TARGET [LINK_NAME]\n"
                    "       ln [-sfbnr] [OPTIONS] [-t DIRECTORY] [--] TARGET... [DIRECTORY]\n"
                    "       ln [-sfbnr] [OPTIONS] --files0-from=FILE -t DIRECTORY\n"
                    "       ln --repair --old-root=OLD --new-root=NEW [OPTIONS] (--files0-from=FILE | LINK...)\n"
                    "  --repair  remap broken symlinks only; keep relative links relative (-r for all)\n"
                    "  --files0-from=FILE  NUL-terminated source paths (- for stdin); -s uses absolute paths\n"
                    "  -sr, -s --relative  make portable links relative to DIRECTORY\n"
                    "  --dry-run  validate and print the plan without creating links or backups\n"
                    "  -b, --backup[=simple|numbered]  save the previous entry before replacing it\n"
                    "  --suffix=TEXT  simple backup suffix (default ~); collisions use .~N~\n");
    return 2;
}
