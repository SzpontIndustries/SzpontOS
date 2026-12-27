/* (C) Copyright by Szpont Industries. All rights reserved. */
#ifndef TEE_RECOVERY_H
#define TEE_RECOVERY_H

/* Preserve the original SZTEE01 layout for existing pending writes. */
typedef struct {
    char magic[8];
    file_version_t parent, target, draft, receipt;
    unsigned long nonce;
    char leaf[NAME_MAX + 1];
    unsigned long checksum;
} Receipt;

/* Replace the receipt atomically before moving or dropping the draft. A
 * missing draft is evidence of discard only with a durable discard decision. */
typedef struct {
    Receipt base;
    char name[NAME_MAX + 1]; /* empty for discard */
    unsigned long checksum;
} Decision;

static unsigned long fingerprint(const void *data, size_t size) {
    const unsigned char *p = data;
    unsigned long hash = 14695981039346656037UL;
    while (size--) hash = (hash ^ *p++) * 1099511628211UL;
    return hash;
}

static int recovery_path(Output *out) {
    int error = open_parent(out);
    if (error) return error;
    /* The hash only bounds the filename; always verify the full leaf. */
    snprintf(out->record + (out->leaf - out->path), 32, ".tee-ready-%016lx",
             fingerprint(out->leaf, strlen(out->leaf)));
    return 0;
}

static bool exact(file_version_t a, file_version_t b) {
    return identity(a, b) && a.changes == b.changes;
}

/* Other outputs can change the directory counter. Pin its incarnation and
 * pass the fresh full version and epoch to the same-directory kernel guard. */
static int guarded(Output *out, const char *from, const char *to, const file_version_t *source) {
    for (int i = 0; i < 8; ++i) {
        unsigned long epoch = szpont_tree_epoch();
        file_version_t parent;
        if (RETRY(fversion(out->dir, &parent))) return errno;
        if (!identity(parent, out->directory)) return EAGAIN;
        if (!szpont_publish_sibling(from, to, source, NULL, &parent, epoch)) return 0;
        int error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) return error;
    }
    return EAGAIN;
}

static void discard(Output *out, const char *path, const file_version_t *version) {
    int error = guarded(out, path, NULL, version);
    if (error && error != ENOENT) fail(out, "cannot safely remove temporary file", error);
}

static int transfer_receipt(int fd, void *data, size_t left, bool writing) {
    char *p = data;
    while (left) {
        ssize_t n = writing ? write(fd, p, left) : read(fd, p, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? errno : EIO;
        p += n;
        left -= n;
    }
    return 0;
}

static int write_record(Output *out, const char *choice, file_version_t *version) {
    Decision d = {.base = {.parent = out->directory, .target = out->target,
                           .draft = out->draft, .nonce = out->nonce}};
    memcpy(d.base.magic, choice ? "SZTEE02" : "SZTEE01", 8);
    strcpy(d.base.leaf, out->leaf);
    if (choice) strcpy(d.name, choice);
    unsigned long id = out->nonce;
    if (choice && RETRY(getentropy(&id, sizeof(id)))) return errno;
    char *name = out->pending + (out->leaf - out->path);
    snprintf(name, 32, ".tee-log-%016lx", id);
    int fd = RETRY(openat(out->dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
    if (fd < 0) return errno;
    int error = 0;
    if (RETRY(fchmod(fd, 0600)) || RETRY(fversion(fd, &d.base.receipt))) error = errno;
    d.base.checksum = fingerprint(&d.base, offsetof(Receipt, checksum));
    d.checksum = fingerprint(&d, offsetof(Decision, checksum));
    if (!error) error = transfer_receipt(fd, &d, choice ? sizeof(d) : sizeof(Receipt), true);
    if (!error && RETRY(fsync(fd))) error = errno;
    if (RETRY(fversion(fd, version))) error = errno;
    if (close(fd) && !error) error = errno;
    return error;
}

static void register_stage(Output *out) {
    /* Persist the staging name before making any receipt discoverable. */
    int error = RETRY(fsync(out->dir)) ? errno : 0;
    if (!error) error = write_record(out, NULL, &out->journal);
    if (error) {
        fail(out, "cannot prepare recovery record", error);
        if (out->journal.filesystem) discard(out, out->pending, &out->journal);
        discard(out, out->temp, &out->draft);
        return;
    }
    error = guarded(out, out->pending, out->record, &out->journal);
    if (error) {
        /* Only drop the draft if the receipt provably stayed private. */
        file_version_t now;
        if (!RETRY(szpont_lversion(out->pending, &now)) && exact(now, out->journal)) {
            discard(out, out->pending, &out->journal);
            discard(out, out->temp, &out->draft);
        }
        fail(out, "recovery registration failed; inspect before retrying", error);
    } else if (RETRY(fsync(out->dir))) fail(out, "recovery record durability unconfirmed", errno);
    else out->ready = true;
}

static int copy_path(Output *out, const char *name, char **path) {
    int error = check_leaf(name);
    if (error) return error;
    if (!strcmp(name, out->leaf) || !strncmp(name, ".tee-", 5)) return EINVAL;
    size_t prefix = out->leaf - out->path;
    *path = malloc(prefix + strlen(name) + 1);
    if (!*path) return ENOMEM;
    memcpy(*path, out->path, prefix);
    strcpy(*path + prefix, name);
    return 0;
}

static int load_receipt(Output *out, int fd) {
    struct stat st;
    file_version_t before;
    if (RETRY(fversion(fd, &before)) || RETRY(fstat(fd, &st))) return errno;
    bool decided = st.st_size == sizeof(Decision);
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || (!decided && st.st_size != sizeof(Receipt)) ||
        st.st_uid != geteuid() || (st.st_mode & 07777) != 0600) return EINVAL;
    Decision d;
    int error = transfer_receipt(fd, &d, st.st_size, false);
    if (error) return error;
    Receipt r = d.base;
    if (RETRY(fversion(fd, &out->journal))) return errno;
    if (!exact(before, out->journal) || !identity(before, r.receipt) ||
        memcmp(r.magic, decided ? "SZTEE02" : "SZTEE01", 8) ||
        r.checksum != fingerprint(&r, offsetof(Receipt, checksum)) ||
        !identity(r.parent, out->directory) || memcmp(r.leaf, out->leaf, strlen(out->leaf) + 1) ||
        r.draft.filesystem != r.parent.filesystem || identity(r.draft, r.target) ||
        (r.target.filesystem && r.target.filesystem != r.parent.filesystem)) return EINVAL;
    snprintf(out->temp + (out->leaf - out->path), 32, ".tee-%016lx", r.nonce);
    if (!strcmp(out->temp, out->path)) return EINVAL;
    out->target = r.target;
    out->draft = r.draft;
    out->nonce = r.nonce;
    if (decided) {
        if (d.checksum != fingerprint(&d, offsetof(Decision, checksum)) || d.name[NAME_MAX]) return EINVAL;
        if (*d.name) return copy_path(out, d.name, &out->copy);
        out->abandoning = true;
    }
    return 0;
}

static int lookup_version(const char *path, file_version_t *version) {
    if (!RETRY(szpont_lversion(path, version))) return 0;
    if (errno != ENOENT) return errno;
    *version = (file_version_t){0};
    return 0;
}

/* The original target may have changed. Only an intact, still private draft
 * authorizes a decision. Repeat the checks after writing the new receipt;
 * the epoch fences concurrent publication and the old receipt is a CAS guard. */
static int decide(Output *out, const char *choice, char *copy) {
    file_version_t next = {0};
    int error = EAGAIN;
    for (int attempt = 0; attempt < 8 && !interrupted; ++attempt) {
        unsigned long epoch = szpont_tree_epoch();
        file_version_t parent, draft, record, dest = {0};
        if (RETRY(fversion(out->dir, &parent))) { error = errno; break; }
        error = lookup_version(out->record, &record);
        if (!error) error = lookup_version(out->temp, &draft);
        if (!error && copy) error = lookup_version(copy, &dest);
        if (error) break;
        error = EAGAIN;
        if (epoch != szpont_tree_epoch()) continue;
        if (!identity(parent, out->directory) || !exact(record, out->journal) ||
            !exact(draft, out->draft)) break;
        if (dest.filesystem) { error = EEXIST; break; }
        if (!next.filesystem) {
            error = write_record(out, choice, &next);
            if (error) break;
            error = EAGAIN;
            continue;
        }
        if (interrupted) break;
        if (!szpont_publish_sibling(out->pending, out->record, &next, &out->journal, &parent, epoch)) {
            out->journal = next;
            free(out->copy);
            out->copy = copy;
            out->abandoning = !copy;
            return 0;
        }
        error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) break;
    }
    if (next.filesystem) discard(out, out->pending, &next);
    free(copy);
    return interrupted ? EINTR : error;
}

static int select_action(Output *out, const char *choice) {
    if (!*choice) return out->abandoning ? 0 : decide(out, choice, NULL);
    const char *slash = strrchr(choice, '/');
    if (slash) {
        size_t prefix = slash + 1 - choice;
        if (prefix != (size_t)(out->leaf - out->path) || memcmp(choice, out->path, prefix)) return EXDEV;
        choice += prefix;
    }
    if (out->copy && !strcmp(choice, out->copy + (out->leaf - out->path))) return 0;
    char *copy;
    int error = copy_path(out, choice, &copy);
    return error ? error : decide(out, choice, copy);
}

static void reconcile(Output *out, bool resume, bool report) {
    /* prepare() already synced this exact draft before registration. Moving
     * its name preserves that version, so only the directory needs flushing. */
    const char *dest = out->abandoning ? NULL : out->copy ? out->copy : out->path;
    const file_version_t *expected = dest && !out->copy && out->target.filesystem ? &out->target : NULL;
    for (int attempt = 0; attempt < 8 && !interrupted; ++attempt) {
        unsigned long epoch = szpont_tree_epoch();
        file_version_t parent, record, draft, target = {0};
        int error = RETRY(fversion(out->dir, &parent)) ? errno : 0;
        if (!error) error = lookup_version(out->record, &record);
        if (!error) error = lookup_version(out->temp, &draft);
        if (!error && dest) error = lookup_version(dest, &target);
        if (error) {
            fail(out, "cannot verify publication", error);
            return;
        }
        if (epoch != szpont_tree_epoch()) continue;
        if (!identity(parent, out->directory) || !exact(record, out->journal)) {
            fail(out, "conflict: recovery record changed", EAGAIN);
            return;
        }
        bool done = !draft.filesystem;
        if ((done && dest && !exact(target, out->draft)) || (!done && !exact(draft, out->draft))) {
            fail(out, "conflict: staging file changed or missing", EAGAIN);
            return;
        }
        if (!done && dest && (expected ? !exact(target, *expected) : target.filesystem != 0)) {
            fail(out, "conflict: target changed; use --atomic --save-as or --discard", EAGAIN);
            return;
        }
        if (!resume) {
            const char *state = done ? "sync pending" : "ready to resume";
            if (out->copy) printf("%s: save as %s; %s\n", out->path, dest, state);
            else if (out->abandoning) printf("%s: discard; %s\n", out->path, state);
            else printf("%s: %s\n", out->path, done ? "published; sync pending" : "ready to resume");
            return;
        }
        if (!done) {
            if (interrupted) return;
            if (szpont_publish_sibling(out->temp, dest, &out->draft, expected, &parent, epoch)) {
                error = errno;
                if (error == EAGAIN && epoch != szpont_tree_epoch()) continue;
                fail(out, "operation unconfirmed; use --atomic --inspect", error);
                return;
            }
        }
        /* A receipt may disappear only after the rename or unlink is durable. */
        if (RETRY(fsync(out->dir))) {
            fail(out, "durability not confirmed; use --atomic --resume", errno);
            return;
        }
        error = guarded(out, out->record, NULL, &out->journal);
        if (!error && RETRY(fsync(out->dir))) error = errno;
        if (error) fail(out, "cleanup unconfirmed; use --atomic --resume", error);
        else if (report && out->abandoning) printf("%s: discarded\n", out->path);
        else if (report && out->copy) printf("%s: saved as %s\n", out->path, dest);
        else if (report) printf("%s: %s\n", out->path, done ? "already published" : "published");
        return;
    }
    fail(out, "publication pending", interrupted ? EINTR : EAGAIN);
}

static void recover(Output *out, bool resume, const char *choice) {
    const char *name = out->record + (out->leaf - out->path);
    int fd = RETRY(openat(out->dir, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW));
    if (fd < 0) {
        /* Retrying after the last unlink must also retry its directory sync. */
        if (errno == ENOENT) {
            if (resume && RETRY(fsync(out->dir))) fail(out, "cannot sync recovery cleanup", errno);
            else if (choice) fail(out, "no pending publication", ENOENT);
            else printf("%s: no pending publication\n", out->path);
        }
        else fail(out, "cannot open recovery record", errno);
        return;
    }
    int error = load_receipt(out, fd);
    if (close(fd) && !error) error = errno;
    if (error) fail(out, "invalid recovery record", error);
    /* The writer may have stopped just before syncing the receipt rename. */
    else if (resume && RETRY(fsync(out->dir))) fail(out, "cannot sync recovery record", errno);
    else if (choice && (error = select_action(out, choice)))
        fail(out, "cannot resolve pending draft; use --atomic --inspect", error);
    else if (choice && RETRY(fsync(out->dir))) fail(out, "decision pending; use --atomic --resume", errno);
    else reconcile(out, resume, true);
}

#endif
