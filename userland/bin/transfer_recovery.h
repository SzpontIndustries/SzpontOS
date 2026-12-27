/* Private implementation included by file_transfer.c. The immutable preorder
 * plan is followed by a checksummed chain of transitions. Never serialize an
 * Entry: its pointers, descriptors and planning indexes are process-local. */
#include <pwd.h>
#include <sys/file.h>

typedef struct {
    uint64_t magic, id, count;
    uint32_t format, record_size, uid, mask;
} MoveHeader;

typedef struct {
    Path src, dst, tmp;
    struct stat st;
    Version original, folder, source_folder, dest, saved_backup;
    uint32_t parent, root, backup, skip;
} MoveRecord;

enum MoveStep {
    CREATED, READY, PUBLISHING, COMMITTED, UNLINKING, UNLINKED,
    DISCARDING, DISCARDED, ABORTING, CANCELLED, CHECKED,
    OWNER_INTENT, MODE_INTENT, TIMES_INTENT
};
typedef struct {
    Version version;
    uint32_t index, step;
    uint64_t checksum;
} MoveEvent;

typedef struct {
    Entry e;
    unsigned root, end, parent, metadata;
    bool ready, keep;
} MoveNode;

typedef struct {
    Path dir, path;
    char id[24];
    int lock, fd;
    MoveNode *nodes;
    unsigned count, current;
    uint64_t checksum;
    Version manifest;
    MoveEvent intent;
    bool pending, aborting, irreversible;
} Journal;

#define MOVE_MAGIC 0x535a504d4f564531ULL
#define MOVE_LIMIT 1000000U
static Journal *writing;

static uint64_t digest(uint64_t hash, const void *bytes, size_t length) {
    const unsigned char *p = bytes;
    while (length--) hash = (hash ^ *p++) * 1099511628211ULL;
    return hash;
}

static int journal_io(int fd, void *data, size_t length, bool save) {
    char *p = data;
    while (length) {
        ssize_t n = RETRY(save ? write(fd, p, length) : read(fd, p, length));
        if (n <= 0) return n ? errno : EIO;
        p += n;
        length -= n;
    }
    return 0;
}

static int journal_close(Journal *j, int error) {
    free(j->nodes);
    if (j->fd >= 0) error = finish(j->fd, error);
    return j->lock < 0 ? error : finish(j->lock, error);
}

static int recovery_path(Path dir) {
    if (opt.journal) {
        const char *state = getenv("XDG_STATE_HOME");
        if (state && state[0] == '/') {
            int error = absolute(dir, state);
            return error ? error : append(dir, ".szpont-cp");
        }
    }
    struct passwd *pw = getpwuid(geteuid());
    if (!pw || !pw->pw_dir || pw->pw_dir[0] != '/') return EACCES;
    int error = absolute(dir, pw->pw_dir);
    return error ? error : append(dir, opt.journal ? ".szpont-cp" : ".szpont-mv");
}

/* Lock the stable directory inode, not a PID file that survives a crash. */
static int journal_directory(Journal *j, bool create_dir) {
    *j = (Journal){.fd = -1, .lock = -1};
    int error = recovery_path(j->dir);
    if (error) return error;
    if (opt.journal) {
        Path home;
        strcpy(home, j->dir);
        parent_path(home);
        error = plain_directories(home);
        if (error) return error;
    }
    if (create_dir) {
        mode_t mask = umask(0077);
        error = mkdir(j->dir, 0700) ? errno : 0;
        umask(mask);
        if (error && error != EEXIST) return error;
    }
    j->lock = RETRY(open(j->dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (j->lock < 0) return errno;
    struct stat st;
    if (fstat(j->lock, &st)) return errno;
    if (st.st_uid != geteuid() || (st.st_mode & 0777) != 0700) return EACCES;
    if (RETRY(flock(j->lock, LOCK_EX | LOCK_NB))) return errno == EAGAIN ? EBUSY : errno;
    if (create_dir) {
        Version home;
        Path parent;
        strcpy(parent, j->dir);
        parent_path(parent);
        error = directory_version(parent, &home);
        if (!error) error = sync_parent(j->dir, home);
    }
    return error;
}

static bool valid_id(const char *id) {
    return strlen(id) == 16 && strspn(id, "0123456789abcdef") == 16;
}

static int journal_path(Journal *j, const char *id) {
    if (!valid_id(id)) return EINVAL;
    strcpy(j->path, j->dir);
    return append(j->path, id);
}

static unsigned node_count(Entry *e) {
    unsigned n = 1 + !!e->backup;
    for (Entry *c = e->child; c && n <= MOVE_LIMIT; c = c->next) n += node_count(c);
    return n;
}

/* Backups precede their replacement and have their own publication point.
 * Descendants of a new directory all share its single guarded rename. */
static int save_plan(Journal *j, Entry *e, unsigned parent, unsigned root, bool skip) {
    int error = 0;
    if (e->backup) error = save_plan(j, e->backup, parent, UINT32_MAX, false);
    if (error) return error;
    unsigned i = j->current++;
    if (root == UINT32_MAX) root = i;
    MoveRecord r = {.st = e->st, .original = e->original, .folder = e->folder,
                    .source_folder = e->source_folder, .dest = e->dest, .parent = parent,
                    .root = root, .backup = e->is_backup, .skip = skip || e->skip};
    strcpy(r.src, e->src);
    strcpy(r.dst, e->dst);
    if (e->is_backup && e->publication == PUBLISHED) r.saved_backup = e->copy;
    if (!r.skip && !merging(e) && !r.saved_backup.filesystem) {
        if (root == i) {
            char name[48];
            snprintf(name, sizeof(name), ".szp-%s-%u", j->id, i);
            strcpy(r.tmp, e->dst);
            parent_path(r.tmp);
            error = append(r.tmp, name);
            if (!error) error = absent(r.tmp);
        } else {
            strcpy(r.tmp, e->parent->tmp);
            error = append(r.tmp, leaf(e->src));
        }
        if (error) return error;
        strcpy(e->tmp, r.tmp);
    }
    j->checksum = digest(j->checksum, &r, sizeof(r));
    error = journal_io(j->fd, &r, sizeof(r), true);
    for (Entry *c = e->child; !error && c; c = c->next)
        error = save_plan(j, c, i, merging(e) ? UINT32_MAX : root, r.skip);
    return error;
}

static int journal_draft(Journal *j, uint64_t *id, Path draft) {
    if (RETRY(getrandom(id, sizeof(*id), 0)) != sizeof(*id)) return EIO;
    snprintf(j->id, sizeof(j->id), "%016lx", (unsigned long)*id);
    int error = journal_path(j, j->id);
    if (error) return error;
    /* A failed initial write must not expose a half-plan as recoverable. */
    strcpy(draft, j->dir);
    char name[32];
    snprintf(name, sizeof(name), ".%s.new", j->id);
    if ((error = append(draft, name))) return error;
    mode_t mask = umask(0077);
    j->fd = RETRY(open(draft, O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW, 0600));
    error = j->fd < 0 ? errno : 0;
    umask(mask);
    return error;
}

static int publish_draft(Journal *j, const char *draft, int error) {
    if (!error && RETRY(fsync(j->fd))) error = errno;
    Version dir, file;
    unsigned long epoch = szpont_tree_epoch();
    if (fversion(j->fd, &file) || fversion(j->lock, &dir)) return error ? error : errno;
    if (error) {
        szpont_publish_tree(draft, NULL, &file, &dir, epoch);
        return error;
    }
    if (szpont_publish_tree(draft, j->path, &file, &dir, epoch)) return errno;
    return RETRY(fsync(j->lock)) ? errno : 0;
}

static int start_plan(Journal *j, Entry *root) {
    MoveHeader h = {.magic = MOVE_MAGIC, .format = opt.guarded ? 2 : 1, .record_size = sizeof(MoveRecord),
                    .uid = geteuid(), .count = node_count(root), .mask = opt.mask};
    if (h.count > MOVE_LIMIT) return E2BIG;
    Path draft;
    int error = journal_draft(j, &h.id, draft);
    if (error) return error;
    j->checksum = digest(MOVE_MAGIC, &h, sizeof(h));
    error = journal_io(j->fd, &h, sizeof(h), true);
    if (!error) error = save_plan(j, root, UINT32_MAX, UINT32_MAX, false);
    if (!error) error = journal_io(j->fd, &j->checksum, sizeof(j->checksum), true);
    return publish_draft(j, draft, error);
}

static bool safe_path(const char *p) {
    Path normalized;
    return memchr(p, 0, sizeof(Path)) && p[0] == '/' && p[1] &&
           !absolute(normalized, p) && !strcmp(normalized, p);
}

static int restore_node(Journal *j, unsigned i, MoveRecord *r) {
    if (!safe_path(r->src) || !safe_path(r->dst) || (r->tmp[0] && !safe_path(r->tmp)) ||
        r->root > i || (r->parent != UINT32_MAX && r->parent >= i) ||
        !r->original.filesystem || r->backup > 1 || r->skip > 1 ||
        (r->backup && i + 1 == j->count)) return EINVAL;
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e;
    n->root = r->root;
    n->parent = r->parent;
    n->end = i + 1;
    j->nodes[n->root].end = i + 1;
    e->owner = e;
    e->st = r->st;
    e->original = r->original;
    e->source_folder = r->source_folder;
    e->folder = r->folder;
    e->dest = r->dest;
    e->is_backup = r->backup;
    e->skip = n->keep = r->skip;
    strcpy(e->src, r->src);
    strcpy(e->dst, r->dst);
    strcpy(e->tmp, r->tmp);
    if (r->parent != UINT32_MAX) {
        e->parent = &j->nodes[r->parent].e;
        if (!S_ISDIR(e->parent->st.st_mode)) return EINVAL;
    }
    if (i && j->nodes[i-1].e.is_backup) e->backup = &j->nodes[i-1].e;
    if (i != n->root) {
        if (!e->parent || j->nodes[n->root].root != n->root) return EINVAL;
        e->previous = &j->nodes[i-1].e;
    }
    if (r->saved_backup.filesystem) {
        if (!e->is_backup) return EINVAL;
        e->copy = r->saved_backup;
        e->publication = PUBLISHED;
        e->durability = DURABLE;
        n->ready = true;
    }
    return 0;
}

static Version *output_parent(MoveNode *n, unsigned i) {
    Entry *p = n->e.parent;
    if (!p) return NULL;
    return n->root == i ? &p->dest : &p->copy;
}

/* The same reducer runs after a barrier and during replay. In particular,
 * unlinking one hard link advances the version of every surviving name. */
static int apply_event(Journal *j, MoveEvent ev) {
    unsigned i = ev.index;
    if (i >= j->count) return EINVAL;
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e;
    Version *parent = output_parent(n, i);
    switch (ev.step) {
    case CREATED:
        e->copy = ev.version;
        if (parent) ++parent->changes;
        break;
    case READY:
        if (!e->copy.filesystem && parent) ++parent->changes;
        if (S_ISREG(e->st.st_mode) && e->st.st_nlink > 1)
            for (Entry *p = e->previous; p; p = p->previous)
                if (identical(p->owner->copy, ev.version)) { e->owner = p->owner; break; }
        e->owner->copy = ev.version;
        n->ready = true;
        n->metadata = 0;
        break;
    case PUBLISHING:
    case UNLINKING:
    case DISCARDING:
        if (j->pending) return EINVAL;
        j->pending = true;
        j->intent = ev;
        break;
    case COMMITTED:
        if (!j->pending || j->intent.step != PUBLISHING || j->intent.index != i) return EINVAL;
        if (parent) *parent = ev.version;
        e->publication = PUBLISHED;
        e->durability = DURABLE;
        if (!e->is_backup) j->irreversible = true;
        j->pending = false;
        break;
    case UNLINKED:
        if (!j->pending || j->intent.step != UNLINKING || j->intent.index != i) return EINVAL;
        e->removal = REMOVAL_SYNCED;
        if (e->parent) ++e->parent->original.changes;
        if (S_ISREG(e->st.st_mode) && e->st.st_nlink > 1)
            for (unsigned k = 0; k < i; ++k)
                if (identical(j->nodes[k].e.original, e->original)) ++j->nodes[k].e.original.changes;
        j->irreversible = true;
        j->pending = false;
        break;
    case DISCARDED:
        if (!j->pending || j->intent.step != DISCARDING || j->intent.index != i) return EINVAL;
        if (parent) ++parent->changes;
        if (e->owner != e) ++e->owner->copy.changes;
        e->owner = e;
        e->copy = (Version){0};
        e->publication = UNPUBLISHED;
        n->ready = j->pending = false;
        n->metadata = 0;
        break;
    case ABORTING:
        j->aborting = true;
        break;
    case CANCELLED:
        if (!j->pending || j->intent.index != i) return EINVAL;
        j->pending = false;
        break;
    case OWNER_INTENT:
    case MODE_INTENT:
    case TIMES_INTENT:
    case CHECKED:
        if (!identical(ev.version, e->copy)) return EINVAL;
        e->copy = ev.version;
        n->metadata = ev.step;
        break;
    default: return EINVAL;
    }
    return 0;
}

static int log_step(Journal *j, unsigned i, enum MoveStep step, Version v) {
    MoveEvent ev = {.index = i, .step = step, .version = v};
    ev.checksum = digest(j->checksum, &ev, sizeof(ev));
    int error = verify(j->path, -1, j->manifest);
    if (error) return error;
    ssize_t written = RETRY(write(j->fd, &ev, sizeof(ev)));
    if (written != sizeof(ev)) return written < 0 ? errno : EIO;
    ++j->manifest.changes;
    if (RETRY(fsync(j->fd))) return errno;
    if ((error = verify(j->path, -1, j->manifest))) return error;
    j->checksum = ev.checksum;
    return apply_event(j, ev);
}

static int copy_creation(Entry *e);
static int copy_metadata(Entry *e, enum MetadataStep step);

static int record_creation(Entry *e) {
    if (opt.journal) return copy_creation(e);
    if (!writing) return 0;
    return log_step(writing, writing->current, CREATED, e->copy);
}

static int record_metadata(Entry *e, enum MetadataStep step) {
    if (opt.journal) return copy_metadata(e, step);
    if (!writing) return 0;
    enum MoveStep intent = step == SET_OWNER ? OWNER_INTENT : step == SET_MODE ? MODE_INTENT : TIMES_INTENT;
    return log_step(writing, writing->current, intent, e->copy);
}

static int load_plan(Journal *j) {
    struct stat st;
    if (fversion(j->fd, &j->manifest) || fstat(j->fd, &st)) return errno;
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) || st.st_nlink != 1)
        return EACCES;
    if (RETRY(lseek(j->fd, 0, SEEK_SET)) < 0) return errno;
    MoveHeader h;
    int error = journal_io(j->fd, &h, sizeof(h), false);
    if (error) return error;
    snprintf(j->id, sizeof(j->id), "%016lx", (unsigned long)h.id);
    if (h.magic != MOVE_MAGIC || (h.format != 1 && h.format != 2) || h.record_size != sizeof(MoveRecord) ||
        h.uid != geteuid() || !h.count || h.count > MOVE_LIMIT || strcmp(j->id, leaf(j->path)))
        return EINVAL;
    uint64_t size = sizeof(h) + h.count * sizeof(MoveRecord) + sizeof(uint64_t);
    if (st.st_size < 0 || (uint64_t)st.st_size < size) return EINVAL;
    j->count = h.count;
    j->nodes = calloc(j->count, sizeof(*j->nodes));
    if (!j->nodes) return ENOMEM;
    j->checksum = digest(MOVE_MAGIC, &h, sizeof(h));
    opt.mask = h.mask;
    for (unsigned i = 0; i < j->count; ++i) {
        MoveRecord r;
        error = journal_io(j->fd, &r, sizeof(r), false);
        if (error) return error;
        j->checksum = digest(j->checksum, &r, sizeof(r));
        if ((error = restore_node(j, i, &r))) return error;
        if (r.skip)
            for (unsigned k = r.parent; k != UINT32_MAX; k = j->nodes[k].parent) j->nodes[k].keep = true;
    }
    for (unsigned i = j->count; i-- > 0;) {
        MoveNode *n = &j->nodes[i];
        if (n->root != i && j->nodes[n->parent].end < n->end) j->nodes[n->parent].end = n->end;
    }
    uint64_t checksum;
    error = journal_io(j->fd, &checksum, sizeof(checksum), false);
    if (error || checksum != j->checksum) return EIO;
    /* Format 2 retains list-mode route checks on resume. The first record
     * (possibly a backup) always lives directly under the selected base. */
    if (h.format == 2) {
        Entry *first = &j->nodes[0].e;
        if (!first->folder.filesystem || first->parent) return EINVAL;
        if (opt.guarded && !identical(opt.base, first->folder)) return EAGAIN;
        opt.base = first->folder;
        strcpy(opt.base_path, first->dst);
        parent_path(opt.base_path);
    }
    opt.guarded = h.format == 2;
    while (size < (uint64_t)st.st_size) {
        MoveEvent ev;
        error = journal_io(j->fd, &ev, sizeof(ev), false);
        if (error) return error;
        checksum = ev.checksum;
        ev.checksum = 0;
        if (checksum != digest(j->checksum, &ev, sizeof(ev))) return EIO;
        j->checksum = checksum;
        if ((error = apply_event(j, ev))) return error;
        size += sizeof(ev);
    }
    return verify(j->path, -1, j->manifest);
}

static const char *discard_path(Entry *e) {
    return e->is_backup && e->publication == PUBLISHED ? e->dst : e->tmp;
}

/* A durable intent spans exactly one namespace operation. Resolve its two
 * possible outcomes before making any new change. A missing name alone is
 * never evidence that this process removed or published it. */
static int settle(Journal *j) {
    if (!j->pending) return 0;
    unsigned i = j->intent.index;
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e;
    Version parent = j->intent.version, now;
    bool rename = j->intent.step == PUBLISHING;
    bool source = j->intent.step == UNLINKING;
    const char *path = source ? e->src : rename ? e->tmp : discard_path(e);
    unsigned long epoch = szpont_tree_epoch();
    int error = bound_parent(path, parent, &now);
    if (error) return error;
    bool unchanged = now.changes == parent.changes;
    Entry *last = &j->nodes[n->end-1].e;
    if (rename) {
        error = check_names(e, last, true);
        unchanged = error != 0;
        if (unchanged) error = check_names(e, last, false);
        /* A replacement on initramfs accounts separately for detaching
         * the previous entry. Never absorb unrelated merge edits. */
        if (e->parent && now.changes != parent.changes + !unchanged &&
            (unchanged || !e->dest.filesystem || now.changes != parent.changes + 2)) return EAGAIN;
    } else if (unchanged) error = verify(path, -1, source ? e->original : e->owner->copy);
    else if (now.changes != parent.changes + 1) return EAGAIN;
    else error = absent(path);
    if (error || epoch != szpont_tree_epoch()) return error ? error : EAGAIN;
    if (unchanged) return log_step(j, i, CANCELLED, parent);
    error = sync_parent(path, parent);
    if (error) return error;
    return log_step(j, i, rename ? COMMITTED : source ? UNLINKED : DISCARDED, now);
}

/* Only the single recorded metadata operation may advance this counter. */
static int recover_metadata(Entry *e, unsigned step, Version *version) {
    Version now;
    struct stat st;
    if (szpont_lversion(e->tmp, &now) || lstat(e->tmp, &st)) return errno;
    if (!identical(now, e->copy)) return EAGAIN;
    *version = now;
    if (now.changes == e->copy.changes) return 0;
    if (now.changes != e->copy.changes + 1) return EAGAIN;
    switch (step) {
    case OWNER_INTENT:
        if (st.st_uid != e->st.st_uid || st.st_gid != e->st.st_gid) return EAGAIN;
        break;
    case MODE_INTENT: {
        bool preserve = opt.preserve && !e->is_backup;
        mode_t mode = e->is_backup ? 0600 : e->st.st_mode & (preserve ? 07777 : (0777 & ~opt.mask));
        if (preserve && geteuid() && (st.st_uid != e->st.st_uid || st.st_gid != e->st.st_gid)) mode &= ~(S_ISUID | S_ISGID);
        if ((st.st_mode & 07777) != mode) return EAGAIN;
        break;
    }
    case TIMES_INTENT:
        if (st.st_mtime != e->st.st_mtime || (st.st_mtim.tv_nsec && st.st_mtim.tv_nsec != e->st.st_mtim.tv_nsec))
            return EAGAIN;
        break;
    default: return EAGAIN;
    }
    return 0;
}

/* Only an exclusive, journaled inode may be retried. Compare a killed
 * writer's prefix and replay its sparse write count before cleanup. */
static int recover_prefix(Entry *e, bool metadata, Version *version) {
    int in = RETRY(open(e->src, O_RDONLY | O_NOFOLLOW));
    if (in < 0) return errno;
    int out = RETRY(open(e->tmp, O_RDONLY | O_NOFOLLOW));
    if (out < 0) return finish(in, errno);
    struct stat st;
    Version now;
    int error = verify(NULL, in, e->original);
    if (!error && (fversion(out, &now) || fstat(out, &st))) error = errno;
    if (!error && (!identical(now, e->copy) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
                   st.st_size < 0 || st.st_size > e->st.st_size)) error = EAGAIN;
    if (!error) error = compare_bytes(in, out, st.st_size);
    uint64_t changes = 0;
    if (!error && !metadata && st.st_size)
        error = copy_stream(e, in, REPLAY_PREFIX, NULL, st.st_size, &changes);
    if (!error && now.changes != e->copy.changes + changes) error = EAGAIN;
    if (!error) error = verify(NULL, in, e->original);
    if (!error) error = verify(NULL, out, now);
    if (!error) *version = now;
    return finish(out, finish(in, error));
}

static int check_move(Journal *j) {
    int manifest_error = verify(j->path, -1, j->manifest);
    if (manifest_error) return manifest_error;
    for (unsigned i = 0; i < j->count; ++i) {
        MoveNode *n = &j->nodes[i];
        Entry *e = &n->e, *root = &j->nodes[n->root].e;
        Version now;
        int error = n->root == i ? check_route(e) : 0;
        if (!error && !e->is_backup)
            error = e->removal == REMOVAL_SYNCED ? absent(e->src) : verify(e->src, -1, e->original);
        if (!error && !e->parent) error = bound_parent(e->src, e->source_folder, &now);
        if (!error && n->root == i) error = bound_parent(e->dst, e->folder, &now);
        if (error) return error;
        if (root->publication == PUBLISHED) {
            error = verify(e->dst, -1, e->owner->copy);
            if (!error && root == e && e->tmp[0]) error = absent(e->tmp);
        } else {
            if (root == e) error = e->dest.filesystem ? verify(e->dst, -1, e->dest) : absent(e->dst);
            if (!error && e->tmp[0])
                error = e->owner->copy.filesystem ? verify(e->tmp, -1, e->owner->copy) : absent(e->tmp);
        }
        if (error) return error;
    }
    return 0;
}

static int remove_node(Journal *j, unsigned i, bool source) {
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e;
    Entry *root = &j->nodes[n->root].e;
    if (source && !merging(root) && (root->publication != PUBLISHED || root->durability != DURABLE)) return EIO;
    const char *path = source ? e->src : discard_path(e);
    Version expected = source ? (e->parent ? e->parent->original : e->source_folder) :
                       e->parent ? *output_parent(n, i) : e->folder;
    Version parent;
    int error = bound_parent(path, expected, &parent);
    if (error) return error;
    if (e->parent && parent.changes != expected.changes) return EAGAIN;
    error = log_step(j, i, source ? UNLINKING : DISCARDING, parent);
    if (error) return error;
    unsigned long epoch = szpont_tree_epoch();
    error = check_move(j);
    if (error) return error;
    Version *v = source ? &e->original : &e->owner->copy;
    if (szpont_publish_tree(path, NULL, v, &parent, epoch)) return errno;
    return settle(j);
}

static int stage_node(Journal *j, unsigned i) {
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e;
    if (n->ready) return 0;
    int error = verify(e->src, -1, e->original);
    if (error) return error;
    if (e->copy.filesystem && S_ISREG(e->st.st_mode)) {
        error = remove_node(j, i, false);
        if (error) return error;
    }
    if (!e->copy.filesystem) {
        if (e->parent) {
            Version now, expected = *output_parent(n, i);
            error = bound_parent(e->tmp, expected, &now);
            if (error || now.changes != expected.changes) return error ? error : EAGAIN;
        }
        writing = j;
        j->current = i;
        error = create(e, e->previous);
        writing = NULL;
        if (error) return error;
        /* Regular files are registered by copy_bytes before the first write. */
        if (S_ISDIR(e->st.st_mode)) {
            error = log_step(j, i, CREATED, e->copy);
            if (error) return error;
        } else if (S_ISLNK(e->st.st_mode)) {
            Version v = e->copy;
            e->copy = (Version){0};
            return log_step(j, i, READY, v);
        }
    }
    if (S_ISDIR(e->st.st_mode)) {
        for (unsigned k = i + 1; k < n->end; k = j->nodes[k].end) {
            error = stage_node(j, k);
            if (error) return error;
        }
        int fd = RETRY(open(e->tmp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
        if (fd < 0) return errno;
        writing = j;
        j->current = i;
        error = finish(fd, finalize(e, fd));
        writing = NULL;
        if (error) return error;
    }
    return log_step(j, i, READY, e->owner->copy);
}

static int publish_node(Journal *j, unsigned i) {
    Entry *e = &j->nodes[i].e;
    int error = stage_node(j, i);
    if (!error) error = sync_parent(e->tmp, e->folder);
    Version parent;
    if (!error) error = bound_parent(e->tmp, e->folder, &parent);
    if (!error) error = log_step(j, i, PUBLISHING, parent);
    if (error) return error;
    unsigned long epoch = szpont_tree_epoch();
    error = check_move(j);
    if (error) return error;
    int rc = e->dest.filesystem ? szpont_publish_sibling(e->tmp, e->dst, &e->copy, &e->dest, &parent, epoch)
                                : szpont_publish_tree(e->tmp, e->dst, &e->copy, &parent, epoch);
    if (rc) return errno;
    error = settle(j);
    return error ? error : e->publication == PUBLISHED ? 0 : EIO;
}

static int finish_plan(Journal *j) {
    Version dir;
    unsigned long epoch = szpont_tree_epoch();
    int error = check_move(j);
    if (error) return error;
    if (fversion(j->lock, &dir)) return errno;
    if (szpont_publish_tree(j->path, NULL, &j->manifest, &dir, epoch)) return errno;
    return RETRY(fsync(j->lock)) ? errno : 0;
}

static int run_plan(Journal *j, bool abort_move) {
    int error = settle(j);
    if (error) return error;
    if (abort_move && j->irreversible) {
        fprintf(stderr, "mv: already published or removing sources; finish recovery with mv --resume %s\n", j->id);
        return EBUSY;
    }
    for (unsigned i = 0; i < j->count; ++i) {
        MoveNode *n = &j->nodes[i];
        Version now;
        if (n->metadata) {
            error = recover_metadata(&n->e, n->metadata, &now);
            if (!error && now.changes != n->e.copy.changes) error = log_step(j, i, CHECKED, now);
            if (error) return error;
        }
        if (!n->ready && n->e.copy.filesystem && S_ISREG(n->e.st.st_mode)) {
            error = recover_prefix(&n->e, n->metadata != 0, &now);
            if (!error) error = log_step(j, i, CHECKED, now);
            if (error) return error;
        }
    }
    error = check_move(j);
    if (error) return error;
    if (abort_move && !j->aborting) {
        error = log_step(j, 0, ABORTING, (Version){0});
        if (error) return error;
    }
    if (j->aborting) {
        for (unsigned i = j->count; i-- > 0;) {
            Entry *e = &j->nodes[i].e;
            if (e->owner->copy.filesystem && (error = remove_node(j, i, false))) return error;
        }
        return finish_plan(j);
    }
    /* No source is removed until every publication point of a merge is
     * durable. Existing directories retain their own metadata and contents. */
    for (unsigned i = 0; i < j->count; i = j->nodes[i].end) {
        Entry *e = &j->nodes[i].e;
        if (e->skip || merging(e) || e->publication == PUBLISHED) continue;
        error = publish_node(j, i);
        if (error) return error;
    }
    for (unsigned i = j->count; i-- > 0;) {
        MoveNode *n = &j->nodes[i];
        if (n->keep || n->e.is_backup || n->e.removal == REMOVAL_SYNCED) continue;
        if ((error = remove_node(j, i, true))) return error;
    }
    return finish_plan(j);
}

/* Project replay state back onto the original preorder plan. Merge roots
 * have no publication event of their own; report their children separately. */
static unsigned move_status(Journal *j, Entry *e, unsigned i, bool complete) {
    if (e->backup) i = move_status(j, e->backup, i, complete);
    MoveNode *n = &j->nodes[i];
    e->started = e->started || n->ready || n->e.copy.filesystem || merging(e);
    e->publication = n->e.publication;
    e->removal = n->e.removal;
    e->durability = complete && merging(e) ? DURABLE : n->e.durability;
    if (j->pending && j->intent.index == i) {
        if (j->intent.step == PUBLISHING) e->publication = AMBIGUOUS;
        if (j->intent.step == UNLINKING) e->removal = REMOVAL_UNKNOWN;
    }
    ++i;
    for (Entry *c = e->child; c; c = c->next) {
        i = move_status(j, c, i, complete);
        if (e->removal == RETAINED && c->removal != RETAINED) e->removal = PARTIAL;
    }
    return i;
}

static int journal_move(Entry *root) {
    Journal j;
    int error = journal_directory(&j, true);
    if (!error && (overlaps(root->src, j.dir) || overlaps(root->dst, j.dir))) error = EINVAL;
    if (!error) error = start_plan(&j, root);
    if (!error) error = load_plan(&j);
    if (!error && j.count != node_count(root)) error = EINVAL;
    if (!error) {
        error = run_plan(&j, false);
        move_status(&j, root, 0, !error);
    }
    if (error && j.fd >= 0 && absent(j.path) == EAGAIN) {
        DisplayPath src, dst;
        fprintf(stderr, "mv: pending %s: '%s' -> '%s'; use mv --resume %s\n", j.id,
                display(src, root->src), display(dst, root->dst), j.id);
    }
    return journal_close(&j, error);
}

static int open_plan(Journal *j, const char *id, bool list) {
    int error = journal_path(j, id);
    if (error) return error;
    j->fd = RETRY(open(j->path, (list ? O_RDONLY : O_RDWR) | O_NOFOLLOW | O_NONBLOCK));
    if (j->fd < 0) return errno;
    return load_plan(j);
}

static int list_plans(Journal *j) {
    DIR *dir = opendir(j->dir);
    if (!dir) return errno;
    int error = 0;
    for (;;) {
        errno = 0;
        struct dirent *d = readdir(dir);
        if (!d) {
            if (errno == EINTR) continue;
            if (errno) error = errno;
            break;
        }
        if (!valid_id(d->d_name)) continue;
        Journal item = {.fd = -1, .lock = -1};
        strcpy(item.dir, j->dir);
        opt.guarded = false; /* Each pending move has its own base. */
        int rc = open_plan(&item, d->d_name, true);
        if (rc) printf("%s\tunreadable or corrupt manifest\n", d->d_name);
        else {
            DisplayPath src, dst;
            Entry *root = &item.nodes[item.nodes[0].e.is_backup].e;
            printf("%s\t%s\t%s -> %s\n", item.id, item.aborting ? "aborting" :
                   item.pending ? "unconfirmed" : item.irreversible ? "published" : "staging",
                   display(src, root->src), display(dst, root->dst));
        }
        rc = journal_close(&item, rc);
        if (rc) error = rc;
    }
    if (closedir(dir) && !error) error = errno;
    return error;
}

int move_recovery(MoveRecovery action, const char *id) {
    opt.name = "mv";
    opt.preserve = opt.move = true;
    Journal j;
    int error = journal_directory(&j, false);
    if (action == MOVE_LIST) {
        if (!error) error = list_plans(&j);
        else if (error == ENOENT) error = 0;
    } else if (!error) {
        error = open_plan(&j, id, false);
        if (!error && (RETRY(fsync(j.fd)) || RETRY(fsync(j.lock)))) error = errno;
        if (!error) error = run_plan(&j, action == MOVE_ABORT);
    }
    error = journal_close(&j, error);
    if (error) fprintf(stderr, "mv: recovery %s: %s\n", id ? id : "list", reason(error));
    return error ? 1 : 0;
}
