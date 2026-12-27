/* (C) Copyright by Szpont Industries. All rights reserved. */
#ifndef LN_BACKUP_H
#define LN_BACKUP_H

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

/* Never retry a rename after a late error. A missing stage alone does not
 * establish publication; check the exact version at the intended name. */
static int publish(const char *dir, file_version_t parent, const char *tmp, file_version_t staged,
                   const char *dest, const file_version_t *old, unsigned long epoch, int fd) {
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
    if (fd >= 0 && fsync(fd)) {
        int sync_error = errno;
        fprintf(stderr, "ln: %s: published; cannot sync %s: %s\n", dest, dir, strerror(sync_error));
        return path_error(sync_error);
    }
    return error ? path_error(error) : 0;
}

/* Copy to a private, independent inode: an open writer or another hard
 * link to the old document must not be able to change the backup later. */
static int copy_document(const char *dest, file_version_t old, off_t size, int out, file_version_t *copy) {
    int in = open(dest, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (in < 0) return -1;
    int error = check_version(NULL, in, old) ? errno : 0;
    char buf[16384];
    while (!error && size > 0) {
        size_t count = size < (off_t)sizeof(buf) ? (size_t)size : sizeof(buf);
        ssize_t n = read(in, buf, count);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { error = n ? errno : EIO; break; }
        size -= n;
        for (ssize_t done = 0; done < n;) {
            ssize_t w = write(out, buf + done, n - done);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { error = w ? errno : EIO; break; }
            done += w;
            ++copy->changes;
        }
    }
    if (!error && (check_version(NULL, in, old) || fsync(out) || check_version(NULL, out, *copy)))
        error = errno;
    if (close(in) && !error) error = errno;
    return error ? path_error(error) : 0;
}

static int save_backup(const char *dir, file_version_t *parent, int fd, const char *dest,
                       file_version_t old, const struct stat *st, const char *saved, file_version_t *copy) {
    char tmp[PATH_MAX], text[PATH_MAX];
    bool symlink = S_ISLNK(st->st_mode);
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
            out = openat(fd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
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
    if (!error && check_version(dest, -1, old)) error = errno;
    if (error) {
        if (copy->filesystem) discard(dir, *parent, tmp, *copy);
        else fprintf(stderr, "ln: %s: cannot verify staging file\n", tmp);
        return path_error(error);
    }
    /* NULL destination version enforces no-replace even after the name scan. */
    if (publish(dir, *parent, tmp, *copy, saved, NULL, epoch, fd)) return -1;
    ++parent->changes;
    return 0;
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
    else if (publish(dir, parent, tmp, staged, dest, &old, epoch, fd)) error = errno;
    if (fd >= 0 && close(fd) && !error) error = errno;
    if (!error) return 0;
    bool retained = copy.filesystem && !check_version(saved, -1, copy);
    fprintf(stderr, "ln: %s: backup %s: %s\n", saved, retained ? "retained" : "not confirmed", strerror(error));
    return path_error(error);
}
#endif
