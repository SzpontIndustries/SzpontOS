/* (C) Copyright by Szpont Industries. All rights reserved. */
/* SZTEE03 always lives beside the original draft. Only the work file and
 * its final name live on the destination filesystem. */
static const char *move_state(unsigned long phase) {
    if (phase == COPYING) return "copying";
    if (phase == PUBLISHING) return "publication pending";
    return "published; sync pending";
}

static int absolute_choice(const char *choice, char *path) {
    size_t prefix = 0;
    if (*choice != '/') {
        if (!getcwd(path, PATH_MAX)) return errno;
        prefix = strlen(path);
        if (prefix > 1) path[prefix++] = '/';
    }
    if (prefix + strlen(choice) >= PATH_MAX) return ENAMETOOLONG;
    strcpy(path + prefix, choice);
    return 0;
}

static int check_space(int dir, off_t size, off_t allocated) {
    struct statvfs fs;
    if (RETRY(fstatvfs(dir, &fs))) return errno;
    if (fs.f_flag & ST_RDONLY) return EROFS;
    unsigned long unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
    if (!unit) return EIO;
    unsigned long needed = size / unit + (size % unit != 0);
    unsigned long have = allocated / unit + (allocated % unit != 0);
    return needed > have && needed - have > fs.f_bavail ? ENOSPC : 0;
}

typedef struct {
    unsigned long epoch;
    file_version_t source, destination;
    bool published, removed;
} MoveView;

/* Bind both path lookups to the same epoch used for the next guarded
 * mutation. A rename can have succeeded before the phase was checkpointed. */
static int move_view(Output *out, Output *dest, const Relocation *m, MoveView *v) {
    for (int i = 0; i < 8 && !interrupted; ++i) {
        file_version_t log, draft, work, target;
        v->epoch = szpont_tree_epoch();
        if (RETRY(fversion(out->dir, &v->source)) || RETRY(fversion(dest->dir, &v->destination))) return errno;
        int error = lookup_version(out->record, &log);
        if (!error) error = lookup_version(out->temp, &draft);
        if (!error) error = lookup_version(dest->temp, &work);
        if (!error) error = lookup_version(dest->path, &target);
        if (error) return error;
        if (v->epoch != szpont_tree_epoch()) continue;
        if (!identity(v->source, out->directory) || !identity(v->destination, m->directory) ||
            !exact(log, out->journal)) return EAGAIN;
        v->removed = !draft.filesystem;
        if (v->removed ? m->phase != SYNC_PENDING : !exact(draft, out->draft)) return EAGAIN;
        v->published = !work.filesystem;
        if (v->published) return m->phase != COPYING && exact(target, m->work) ? 0 : EAGAIN;
        if (target.filesystem) return EEXIST;
        if (m->phase == SYNC_PENDING || !identity(work, m->work) ||
            (m->phase == PUBLISHING && !exact(work, m->work))) return EAGAIN;
        return 0;
    }
    return interrupted ? EINTR : EAGAIN;
}

static int checkpoint_move(Output *out, Output *dest, Relocation *m) {
    file_version_t next = {0};
    int error = write_record(out, NULL, m, &next);
    for (int i = 0; !error; ++i) {
        MoveView v;
        error = move_view(out, dest, m, &v);
        if (error) break;
        if (v.published != (m->phase == SYNC_PENDING) || v.removed) { error = EAGAIN; break; }
        if (!szpont_publish_sibling(out->pending, out->record, &next, &out->journal, &v.source, v.epoch)) {
            out->journal = next;
            return RETRY(fsync(out->dir)) ? errno : 0;
        }
        int cause = errno;
        if (cause != EAGAIN || i >= 7 || v.epoch == szpont_tree_epoch()) error = cause;
    }
    if (next.filesystem) discard(out, out->pending, &next);
    return error;
}

static int start_move(Output *out, Output *dest, Relocation *m) {
    if (!strncmp(dest->leaf, ".tee-", 5)) return EINVAL;
    file_version_t version;
    int error = lookup_version(dest->path, &version);
    if (error || version.filesystem) return error ? error : EEXIST;
    struct stat st;
    if (RETRY(lstat(out->temp, &st))) return errno;
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size < 0) return EINVAL;
    m->size = st.st_size;
    m->directory = dest->directory;
    m->phase = COPYING;
    error = check_space(dest->dir, m->size, 0);
    if (!error) error = stage(dest, dest, 1);
    if (error) return error;
    m->nonce = dest->nonce;
    if (RETRY(fchmod(dest->fd, 0600)) || RETRY(fsync(dest->fd))) error = errno;
    if (RETRY(fversion(dest->fd, &m->work))) error = errno;
    if (close(dest->fd) && !error) error = errno;
    if (!error && RETRY(fsync(dest->dir))) error = errno;
    file_version_t previous = out->journal;
    if (!error) error = checkpoint_move(out, dest, m);
    /* Never unwind a decision whose directory sync merely failed. */
    if (error && m->work.filesystem && !RETRY(szpont_lversion(out->record, &version)) &&
        exact(version, previous)) discard(dest, dest->temp, &m->work);
    return error;
}

static int move_bytes(int src, int dst, off_t size, bool verify) {
    char buf[16384], copy[sizeof(buf)];
    while (size > 0) {
        if (interrupted) return EINTR;
        size_t n = size > (off_t)sizeof(buf) ? sizeof(buf) : (size_t)size;
        int error = transfer_receipt(src, buf, n, false);
        if (!error) error = transfer_receipt(dst, verify ? copy : buf, n, !verify);
        if (error) return error;
        if (verify && memcmp(buf, copy, n)) return EIO;
        size -= n;
    }
    return 0;
}

/* Replay from offset zero, never append to a potentially torn prefix. Hold
 * the work lock through the phase change so a stale resumer cannot write
 * through a descriptor that another process has already published. */
static int copy_move(Output *out, Output *dest, Relocation *m) {
    int src = RETRY(openat(out->dir, out->temp + (out->leaf - out->path), O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (src < 0) return errno;
    int dst = RETRY(openat(dest->dir, dest->temp + (dest->leaf - dest->path), O_RDWR | O_NOFOLLOW | O_NONBLOCK));
    int error = dst < 0 ? errno : 0;
    MoveView v;
    struct stat a, b;
    file_version_t draft, work;
    if (!error && RETRY(flock(dst, LOCK_EX | LOCK_NB))) error = errno;
    if (!error) error = move_view(out, dest, m, &v);
    if (!error && (RETRY(fversion(src, &draft)) || RETRY(fversion(dst, &work)) ||
                   RETRY(fstat(src, &a)) || RETRY(fstat(dst, &b)))) error = errno;
    if (!error && (!exact(draft, out->draft) || !identity(work, m->work) ||
                   !S_ISREG(a.st_mode) || !S_ISREG(b.st_mode) || a.st_nlink != 1 || b.st_nlink != 1 ||
                   b.st_uid != geteuid() || (b.st_mode & 07777) != 0600 || a.st_size != m->size ||
                   b.st_size < 0 || b.st_size > m->size)) error = EAGAIN;
    if (!error) error = check_space(dest->dir, m->size, b.st_size);
    if (!error) error = move_bytes(src, dst, m->size, false);
    if (!error && (RETRY(fsync(dst)) || RETRY(fversion(dst, &work)) || RETRY(fstat(dst, &b)) ||
                   RETRY(lseek(src, 0, SEEK_SET)) || RETRY(lseek(dst, 0, SEEK_SET)))) error = errno;
    if (!error && b.st_size != m->size) error = EIO;
    if (!error) error = move_bytes(src, dst, m->size, true);
    if (!error && (RETRY(fversion(dst, &m->work)) || RETRY(fversion(src, &draft)))) error = errno;
    if (!error && (!exact(work, m->work) || !exact(draft, out->draft))) error = EAGAIN;
    if (close(src) && !error) error = errno;
    if (!error) {
        m->phase = PUBLISHING;
        error = checkpoint_move(out, dest, m);
    }
    if (dst >= 0 && close(dst) && !error) error = errno;
    return error;
}

static int recover_move(Output *out, Output *dest, Relocation *m, bool resume) {
    snprintf(dest->temp + (dest->leaf - dest->path), 32, ".tee-%016lx", m->nonce);
    MoveView v;
    int error = move_view(out, dest, m, &v);
    if (error) return error;
    if (!resume) {
        printf("%s: save as %s; %s\n", out->path, dest->path, move_state(v.published ? SYNC_PENDING : m->phase));
        return 0;
    }
    if (m->phase == COPYING) {
        error = copy_move(out, dest, m);
        if (error) return error;
        error = move_view(out, dest, m, &v);
        if (error) return error;
    }
    if (interrupted) return EINTR;
    if (!v.published && szpont_publish_sibling(dest->temp, dest->path, &m->work, NULL,
                                               &v.destination, v.epoch)) return errno;
    bool checkpoint = m->phase != SYNC_PENDING;
    m->phase = SYNC_PENDING;
    /* A durable cleanup decision must never precede the destination rename. */
    if (RETRY(fsync(dest->dir))) return errno;
    if (checkpoint) {
        error = checkpoint_move(out, dest, m);
        if (error) return error;
    }
    error = move_view(out, dest, m, &v);
    if (error) return error;
    if (!v.removed && szpont_publish_sibling(out->temp, NULL, &out->draft, NULL, &v.source, v.epoch)) return errno;
    if (RETRY(fsync(out->dir))) return errno;
    error = guarded(out, out->record, NULL, &out->journal);
    if (!error && RETRY(fsync(out->dir))) error = errno;
    if (!error) printf("%s: saved as %s\n", out->path, dest->path);
    return error;
}
