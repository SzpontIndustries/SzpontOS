/* (C) Copyright by Szpont Industries. All rights reserved. */
#ifndef LN_COLLECTION_H
#define LN_COLLECTION_H

/* The tree operations use vfs_path_t and vfs_entry_t, smaller than PATH_MAX. */
enum { LIST_LIMIT = 4096, BYTE_LIMIT = 256 * 1024, PATH_CAP = 256, NAME_CAP = 128 };

typedef struct {
    char *dest, *text;
    file_version_t source, alias, old;
    struct stat previous;
    bool duplicate;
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
        if (backup_name(path, saved)) return -1;
        if (strlen(saved) >= PATH_CAP || strlen(leaf(saved)) >= NAME_CAP) return path_error(ENAMETOOLONG);
        planned_backups[i] = strdup(saved);
        if (!planned_backups[i]) return path_error(ENOMEM);
    }
    return 0;
}

static int verify_source(int i, const LinkItem *item, const char *dir, file_version_t expected) {
    char resolved[PATH_MAX];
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
    if (!error && (verify_source(i, item, dir, symbolic ? item->source : staged) ||
                   (saved && check_version(saved, -1, copy)))) error = errno;
    if (error) discard(dir, *parent, tmp, staged);
    else if (publish(dir, *parent, tmp, staged, item->dest, old, epoch, fd)) error = errno;
    else {
        ++parent->changes;
        return 0;
    }

    epoch = szpont_tree_epoch();
    file_version_t now;
    if (old && !check_version(item->dest, -1, *old)) *state = "original intact";
    else if (!check_version(item->dest, -1, staged)) {
        *state = "published despite error";
        /* Only undo our own publication, never a subsequent user's edit. */
        if (saved && copy.filesystem && !szpont_lversion(dir, &now) && same(now, *parent) &&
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
    if (directory) {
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
    for (int i = 0; i < batch_count; ++i) {
        problem = batch[i];
        if (plan_link(items, i, dir, directory ? NULL : dest, parent, files != NULL)) goto fail;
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
    if (!preview && backup && batch_count) {
        fd = open(dir, O_RDONLY | O_DIRECTORY);
        if (fd < 0 || check_version(NULL, fd, parent)) goto fail;
    }
    for (int i = 0; i < batch_count; ++i) {
        LinkItem *item = &items[i];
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
        if (apply_link(i, item, dir, &parent, fd, &state)) {
            int error = errno;
            fprintf(stderr, "ln: record %d: ", i + 1);
            show_path(stderr, item->dest);
            fprintf(stderr, ": %s: %s; completed=%d duplicates=%d remaining=%d\n",
                    state, strerror(error), done, duplicates, batch_count - duplicates - done - 1);
            goto out;
        }
        ++done;
        /* Hard-link insertion and unlinking an old alias change its inode. */
        for (int j = i + 1; j < batch_count; ++j) {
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
        fprintf(stderr, ": %s\n", strerror(error));
    }
out:
    if (fd >= 0 && close(fd)) { perror("ln: close directory"); result = 1; }
    for (int i = 0; i < batch_count; ++i) {
        if (items) { free(items[i].text); free(items[i].dest); }
        if (planned_backups) free(planned_backups[i]);
    }
    free(items);
    free(planned_backups);
    if (files) free(batch);
    free(data);
    return result;
}
#endif
