/* (C) Copyright by Szpont Industries. All rights reserved. */
#ifndef TEE_RECOVERY_H
#define TEE_RECOVERY_H

/* One immutable receipt per leaf. The two possible locations of the exact
 * draft version encode the outcome, including a crash during rename. */
typedef struct {
    char magic[8];
    file_version_t parent, target, draft, receipt;
    unsigned long nonce;
    char leaf[NAME_MAX + 1];
    unsigned long checksum;
} Receipt;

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

static int transfer_receipt(int fd, Receipt *r, bool writing) {
    char *p = (char *)r;
    size_t left = sizeof(*r);
    while (left) {
        ssize_t n = writing ? write(fd, p, left) : read(fd, p, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? errno : EIO;
        p += n;
        left -= n;
    }
    return 0;
}

static void register_stage(Output *out) {
    Receipt r = {.magic = "SZTEE01", .parent = out->directory, .target = out->target,
                 .draft = out->draft, .nonce = out->nonce};
    strcpy(r.leaf, out->leaf);
    char *name = out->pending + (out->leaf - out->path);
    snprintf(name, 32, ".tee-log-%016lx", out->nonce);
    /* Persist the staging name before making any receipt discoverable. */
    int error = RETRY(fsync(out->dir)) ? errno : 0;
    if (!error) {
        int fd = RETRY(openat(out->dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
        if (fd < 0) error = errno;
        else {
            if (RETRY(fchmod(fd, 0600)) || RETRY(fversion(fd, &r.receipt))) error = errno;
            r.checksum = fingerprint(&r, offsetof(Receipt, checksum));
            if (!error) error = transfer_receipt(fd, &r, true);
            if (!error && RETRY(fsync(fd))) error = errno;
            if (RETRY(fversion(fd, &out->journal))) error = errno;
            if (close(fd) && !error) error = errno;
        }
    }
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

static int load_receipt(Output *out, int fd) {
    struct stat st;
    file_version_t before;
    if (RETRY(fversion(fd, &before)) || RETRY(fstat(fd, &st))) return errno;
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size != sizeof(Receipt) ||
        st.st_uid != geteuid() || (st.st_mode & 07777) != 0600) return EINVAL;
    Receipt r;
    int error = transfer_receipt(fd, &r, false);
    if (error) return error;
    if (RETRY(fversion(fd, &out->journal))) return errno;
    if (!exact(before, out->journal) || !identity(before, r.receipt) ||
        memcmp(r.magic, "SZTEE01", 8) || r.checksum != fingerprint(&r, offsetof(Receipt, checksum)) ||
        !identity(r.parent, out->directory) || memcmp(r.leaf, out->leaf, strlen(out->leaf) + 1) ||
        r.draft.filesystem != r.parent.filesystem || identity(r.draft, r.target) ||
        (r.target.filesystem && r.target.filesystem != r.parent.filesystem)) return EINVAL;
    snprintf(out->temp + (out->leaf - out->path), 32, ".tee-%016lx", r.nonce);
    if (!strcmp(out->temp, out->path)) return EINVAL;
    out->target = r.target;
    out->draft = r.draft;
    return 0;
}

static int lookup_version(const char *path, file_version_t *version) {
    if (!RETRY(szpont_lversion(path, version))) return 0;
    if (errno != ENOENT) return errno;
    *version = (file_version_t){0};
    return 0;
}

static void reconcile(Output *out, bool resume, bool report) {
    for (int attempt = 0; attempt < 8 && !interrupted; ++attempt) {
        unsigned long epoch = szpont_tree_epoch();
        file_version_t parent, record, draft, target;
        int error = RETRY(fversion(out->dir, &parent)) ? errno : 0;
        if (!error) error = lookup_version(out->record, &record);
        if (!error) error = lookup_version(out->temp, &draft);
        if (!error) error = lookup_version(out->path, &target);
        if (error) {
            fail(out, "cannot verify publication", error);
            return;
        }
        if (epoch != szpont_tree_epoch()) continue;
        if (!identity(parent, out->directory) || !exact(record, out->journal)) {
            fail(out, "conflict: recovery record changed", EAGAIN);
            return;
        }
        bool published = !draft.filesystem && exact(target, out->draft);
        if (!published) {
            if (!exact(draft, out->draft)) {
                fail(out, "conflict: staging file changed or missing", EAGAIN);
                return;
            }
            if (out->target.filesystem ? !exact(target, out->target) : target.filesystem != 0) {
                fail(out, "conflict: target changed", EAGAIN);
                return;
            }
        }
        if (!resume) {
            printf("%s: %s\n", out->path, published ? "published; sync pending" : "ready to resume");
            return;
        }
        if (!published) {
            const file_version_t *expected = out->target.filesystem ? &out->target : NULL;
            if (interrupted) return;
            if (szpont_publish_sibling(out->temp, out->path, &out->draft, expected, &parent, epoch)) {
                error = errno;
                if (error == EAGAIN && epoch != szpont_tree_epoch()) continue;
                fail(out, "publication unconfirmed; use --atomic --inspect", error);
                return;
            }
        }
        /* A receipt may disappear only after the rename is durable. */
        if (RETRY(fsync(out->dir))) {
            fail(out, "published; durability not confirmed", errno);
            return;
        }
        error = guarded(out, out->record, NULL, &out->journal);
        if (!error && RETRY(fsync(out->dir))) error = errno;
        if (error) fail(out, "published; recovery cleanup unconfirmed", error);
        else if (report) printf("%s: %s\n", out->path, published ? "already published" : "published");
        return;
    }
    fail(out, "publication pending", interrupted ? EINTR : EAGAIN);
}

static void recover(Output *out, bool resume) {
    const char *name = out->record + (out->leaf - out->path);
    int fd = RETRY(openat(out->dir, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW));
    if (fd < 0) {
        if (errno == ENOENT) printf("%s: no pending publication\n", out->path);
        else fail(out, "cannot open recovery record", errno);
        return;
    }
    int error = load_receipt(out, fd);
    if (close(fd) && !error) error = errno;
    if (error) fail(out, "invalid recovery record", error);
    /* The writer may have stopped just before syncing the receipt rename. */
    else if (resume && RETRY(fsync(out->dir))) fail(out, "cannot sync recovery record", errno);
    else reconcile(out, resume, true);
}

#endif
