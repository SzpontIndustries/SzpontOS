/* Private to file_transfer.c. A copy owns one immutable plan for all operands.
 * Its log describes staging and publication, never removal of a source. */
#define COPY_MAGIC 0x535a50434f505931ULL
#define NO_NODE UINT32_MAX

enum { COPY_PRESERVE = 1, COPY_VERIFY = 2, COPY_GUARDED = 4 };
enum { CD_PREFIX = 1, CD_SKIP = 2, CD_BACKUP = 4 };

typedef struct {
    MoveHeader common;
    Path base_path;
    Version base;
    uint32_t flags, sparse;
} CopyHeader;

typedef struct {
    Path src, dst;
    struct stat st;
    Version original, folder, source_folder, dest;
    uint32_t parent, root, shared, alias, flags;
} CopyRecord;

enum CopyStep {
    CP_CREATED, CP_DATA, CP_PARTIAL, CP_OWNER, CP_MODE, CP_TIMES, CP_READY,
    CP_LINK, CP_LINKED, CP_PUBLISH, CP_PUBLISHED, CP_CONFIRM,
    CP_REMOVE, CP_REMOVED, CP_NO_CHANGE, CP_CANCEL, CP_UNSEAL, CP_UNSEALED
};

typedef struct {
    Entry e;
    unsigned root, end, metadata;
    Entry *replacement, *next_alias;
    bool data, partial, ready;
} CopyNode;

typedef struct {
    Journal file;
    CopyNode *nodes;
    MoveEvent intent;
    bool pending, cancelling;
    unsigned prepared, published, confirmed, publications;
    const char *problem;
} CopyJournal;

static CopyJournal *copy_writer;

static int copy_tmp(Journal *j, Entry *e, unsigned root) {
    if (root == e->journal_index) {
        char name[48];
        snprintf(name, sizeof(name), ".szpcp-%s-%u", j->id, root);
        strcpy(e->tmp, e->dst);
        parent_path(e->tmp);
        return append(e->tmp, name);
    }
    strcpy(e->tmp, e->parent->tmp);
    return append(e->tmp, leaf(e->dst));
}

static int save_copy(CopyJournal *c, Entry *e, unsigned parent, unsigned root, bool skip) {
    int error = 0;
    if (e->backup) error = save_copy(c, e->backup, parent, NO_NODE, false);
    if (error) return error;
    Journal *j = &c->file;
    unsigned i = e->journal_index = j->current++;
    if (root == NO_NODE) root = i;
    CopyRecord r = { .st = e->st, .original = e->original, .folder = e->folder,
        .source_folder = e->source_folder, .dest = e->dest, .parent = parent, .root = root,
        .shared = e->shared ? e->shared->journal_index : NO_NODE,
        .alias = e->previous_alias ? e->previous_alias->journal_index : NO_NODE,
        .flags = (e->prefix ? CD_PREFIX : 0) | (skip || e->skip ? CD_SKIP : 0) | (e->is_backup ? CD_BACKUP : 0) };
    strcpy(r.src, e->src);
    strcpy(r.dst, e->dst);
    if (!(r.flags & CD_SKIP) && !merging(e)) {
        /* A backup's logical parent is the same merge as its replacement. */
        error = copy_tmp(j, e, root);
        if (!error && i == root) error = absent(e->tmp);
        if (error) return error;
    }
    j->checksum = digest(j->checksum, &r, sizeof(r));
    error = journal_io(j->fd, &r, sizeof(r), true);
    for (Entry *child = e->child; !error && child; child = child->next)
        error = save_copy(c, child, i, merging(e) ? NO_NODE : root, r.flags & CD_SKIP);
    return error;
}

static int start_copy(CopyJournal *c, Operation *plan, int count) {
    Journal *j = &c->file;
    CopyHeader h = { .common = { .magic = COPY_MAGIC, .format = 1, .record_size = sizeof(CopyRecord),
        .uid = geteuid(), .mask = opt.mask }, .base = opt.base, .sparse = opt.sparse,
        .flags = (opt.preserve ? COPY_PRESERVE : 0) | (opt.verify ? COPY_VERIFY : 0) |
                 (opt.guarded ? COPY_GUARDED : 0) };
    strcpy(h.base_path, opt.base_path);
    for (int i = 0; i < count; ++i) {
        if ((h.common.count += node_count(&plan[i].root)) > MOVE_LIMIT) return E2BIG;
    }
    Path draft;
    int error = journal_draft(j, &h.common.id, draft);
    if (error) return error;
    j->checksum = digest(COPY_MAGIC, &h, sizeof(h));
    error = journal_io(j->fd, &h, sizeof(h), true);
    for (int i = 0; !error && i < count; ++i)
        error = save_copy(c, &plan[i].root, NO_NODE, NO_NODE, false);
    if (!error) error = journal_io(j->fd, &j->checksum, sizeof(j->checksum), true);
    return publish_draft(j, draft, error);
}

static int restore_copy(CopyJournal *c, unsigned i, const CopyRecord *r) {
    if (!safe_path(r->src) || !safe_path(r->dst) || !r->original.filesystem || r->root > i ||
        (r->flags & ~(CD_PREFIX | CD_SKIP | CD_BACKUP)) ||
        (r->parent != NO_NODE && r->parent >= i) || (r->shared != NO_NODE && r->shared >= i) ||
        (r->alias != NO_NODE && r->alias >= i)) return EINVAL;
    CopyNode *n = &c->nodes[i];
    Entry *e = &n->e;
    n->root = r->root;
    n->end = i + 1;
    e->journal_index = i;
    e->owner = e;
    e->st = r->st;
    e->original = r->original;
    e->folder = r->folder;
    e->source_folder = r->source_folder;
    e->dest = r->dest;
    e->skip = r->flags & CD_SKIP;
    e->is_backup = r->flags & CD_BACKUP;
    e->prefix = r->flags & CD_PREFIX;
    strcpy(e->src, r->src);
    strcpy(e->dst, r->dst);
    if (r->parent != NO_NODE) {
        e->parent = &c->nodes[r->parent].e;
        if (!S_ISDIR(e->parent->st.st_mode)) return EINVAL;
    }
    if (r->root != i && (!e->parent || c->nodes[r->parent].root != r->root)) return EINVAL;
    if (r->shared != NO_NODE) {
        e->shared = &c->nodes[r->shared].e;
        if (!S_ISREG(e->st.st_mode) || !identical(e->original, e->shared->original)) return EINVAL;
    }
    if (r->alias != NO_NODE) {
        CopyNode *prev = &c->nodes[r->alias];
        if (prev->next_alias || !identical(prev->e.dest, e->dest)) return EINVAL;
        prev->next_alias = e;
    }
    if (i && c->nodes[i-1].e.is_backup) {
        CopyNode *b = &c->nodes[i-1];
        if (e->is_backup || strcmp(b->e.src, e->dst) || !identical(b->e.original, e->dest)) return EINVAL;
        b->replacement = e;
        e->backup = &b->e;
    }
    if (!e->skip && !merging(e)) return copy_tmp(&c->file, e, r->root);
    return 0;
}

static Version *copy_parent(CopyNode *n) {
    Entry *e = &n->e;
    if (!e->parent) return &e->folder;
    return n->root == e->journal_index ? &e->parent->dest : &e->parent->copy;
}

static int copy_reduce(CopyJournal *c, MoveEvent ev) {
    if (ev.index >= c->file.count) return EINVAL;
    CopyNode *n = &c->nodes[ev.index];
    Entry *e = &n->e;
    Version *parent = copy_parent(n);
    switch (ev.step) {
    case CP_CREATED:
        if (e->copy.filesystem || !ev.version.filesystem) return EINVAL;
        e->copy = ev.version;
        ++parent->changes;
        break;
    case CP_DATA: case CP_PARTIAL: case CP_OWNER: case CP_MODE: case CP_TIMES: case CP_READY:
        if (!identical(e->copy, ev.version)) return EINVAL;
        e->copy = ev.version;
        n->data |= ev.step == CP_DATA;
        n->partial |= ev.step == CP_PARTIAL;
        n->metadata = ev.step == CP_OWNER ? OWNER_INTENT : ev.step == CP_MODE ? MODE_INTENT :
                      ev.step == CP_TIMES ? TIMES_INTENT : 0;
        n->ready = ev.step == CP_READY;
        if (n->ready && n->root == ev.index) ++c->prepared;
        break;
    case CP_LINK: case CP_PUBLISH: case CP_REMOVE: case CP_UNSEAL:
        if (c->pending) return EINVAL;
        c->pending = true;
        c->intent = ev;
        break;
    case CP_UNSEALED:
        if (!c->pending || c->intent.step != CP_UNSEAL || c->intent.index != ev.index ||
            !identical(e->copy, ev.version)) return EINVAL;
        e->copy = ev.version;
        n->metadata = 0;
        c->pending = false;
        break;
    case CP_LINKED:
        if (!c->pending || c->intent.step != CP_LINK || !e->shared || c->intent.index != ev.index) return EINVAL;
        e->owner = e->shared->owner;
        ++e->owner->copy.changes;
        ++parent->changes;
        n->ready = true;
        if (n->root == ev.index) ++c->prepared;
        c->pending = false;
        break;
    case CP_PUBLISHED:
        if (!c->pending || c->intent.step != CP_PUBLISH || c->intent.index != ev.index) return EINVAL;
        *parent = ev.version;
        e->publication = PUBLISHED;
        ++c->published;
        for (Entry *a = n->next_alias; a; a = c->nodes[a->journal_index].next_alias) {
            ++a->dest.changes;
            if (a->backup) ++a->backup->original.changes;
        }
        c->pending = false;
        break;
    case CP_CONFIRM:
        if (e->publication != PUBLISHED || e->durability == DURABLE) return EINVAL;
        e->durability = DURABLE;
        ++c->confirmed;
        break;
    case CP_REMOVED:
        if (!c->pending || c->intent.step != CP_REMOVE || c->intent.index != ev.index) return EINVAL;
        *parent = ev.version;
        /* Even the owner name can be discarded while a published hardlink
         * survives. Keep the shared inode version in that owner record. */
        if (S_ISREG(e->st.st_mode)) ++e->owner->copy.changes;
        if (n->ready && n->root == ev.index) --c->prepared;
        n->ready = false;
        e->removal = REMOVAL_SYNCED;
        n->metadata = 0;
        if (!c->cancelling) {
            e->removal = RETAINED;
            e->copy = (Version){0};
            n->data = n->partial = false;
        }
        c->pending = false;
        break;
    case CP_NO_CHANGE:
        if (!c->pending || c->intent.index != ev.index) return EINVAL;
        c->pending = false;
        break;
    case CP_CANCEL:
        if (c->cancelling) return EINVAL;
        c->cancelling = true;
        break;
    default: return EINVAL;
    }
    return 0;
}

static int copy_log(CopyJournal *c, Entry *e, enum CopyStep step, Version version) {
    Journal *j = &c->file;
    MoveEvent ev = { .index = e->journal_index, .step = step, .version = version };
    ev.checksum = digest(j->checksum, &ev, sizeof(ev));
    int error = verify(j->path, -1, j->manifest);
    if (error) return error;
    ssize_t wrote = RETRY(write(j->fd, &ev, sizeof(ev)));
    if (wrote != sizeof(ev)) return wrote < 0 ? errno : EIO;
    Version now = j->manifest;
    ++now.changes;
    if (RETRY(fsync(j->fd))) return errno;
    if ((error = verify(j->path, -1, now))) return error;
    j->manifest = now;
    j->checksum = ev.checksum;
    return copy_reduce(c, ev);
}

/* Reserve the creation record before creating a name. In particular, a full
 * journal volume must fail before leaving an unregistered staging inode. */
static int reserve_creation(CopyJournal *c) {
    Journal *j = &c->file;
    MoveEvent empty = {0};
    int error = verify(j->path, -1, j->manifest);
    if (error) return error;
    off_t off = RETRY(lseek(j->fd, 0, SEEK_CUR));
    if (off < 0) return errno;
    error = journal_io(j->fd, &empty, sizeof(empty), true);
    if (!error && RETRY(fsync(j->fd))) error = errno;
    Version now;
    if (!error && (RETRY(fversion(j->fd, &now)) || RETRY(lseek(j->fd, off, SEEK_SET)) < 0)) error = errno;
    if (!error && !identical(now, j->manifest)) error = EAGAIN;
    if (!error) error = verify(j->path, -1, now);
    if (!error) j->manifest = now;
    return error;
}

static int copy_creation(Entry *e) {
    Version created = e->copy;
    e->copy = (Version){0};
    Version folder = *copy_parent(&copy_writer->nodes[e->journal_index]);
    int barrier = folder.filesystem != copy_writer->file.manifest.filesystem ? sync_parent(e->tmp, folder) : 0;
    int error = copy_log(copy_writer, e, CP_CREATED, created);
    return error ? error : barrier;
}

static int record_data(Entry *e) {
    return copy_log(copy_writer, e, CP_DATA, e->copy);
}

static int copy_metadata(Entry *e, enum MetadataStep step) {
    return copy_log(copy_writer, e, step == SET_OWNER ? CP_OWNER : step == SET_MODE ? CP_MODE : CP_TIMES, e->copy);
}

static int load_copy(CopyJournal *c, bool list) {
    Journal *j = &c->file;
    struct stat st;
    if (RETRY(fversion(j->fd, &j->manifest)) || RETRY(fstat(j->fd, &st))) return errno;
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) || st.st_nlink != 1) return EACCES;
    if (RETRY(lseek(j->fd, 0, SEEK_SET)) < 0) return errno;
    CopyHeader h;
    int error = journal_io(j->fd, &h, sizeof(h), false);
    if (error) return error;
    MoveHeader *p = &h.common;
    snprintf(j->id, sizeof(j->id), "%016lx", (unsigned long)p->id);
    if (p->magic != COPY_MAGIC || p->format != 1 || p->record_size != sizeof(CopyRecord) || p->uid != geteuid() ||
        !p->count || p->count > MOVE_LIMIT || p->mask > 0777 || strcmp(j->id, leaf(j->path)) ||
        h.sparse > SPARSE_NEVER || (h.flags & ~(COPY_PRESERVE | COPY_VERIFY | COPY_GUARDED))) return EINVAL;
    uint64_t size = sizeof(h) + p->count * sizeof(CopyRecord) + sizeof(uint64_t);
    if (st.st_size < 0 || (uint64_t)st.st_size < size) return EINVAL;
    opt.preserve = h.flags & COPY_PRESERVE;
    opt.verify = h.flags & COPY_VERIFY;
    opt.guarded = h.flags & COPY_GUARDED;
    opt.mask = p->mask;
    opt.sparse = h.sparse;
    if (opt.guarded) {
        if (!h.base.filesystem || (!safe_path(h.base_path) &&
            (h.base_path[0] != '/' || h.base_path[1]))) return EINVAL;
        opt.base = h.base;
        strcpy(opt.base_path, h.base_path);
    }
    j->count = p->count;
    c->nodes = calloc(j->count, sizeof(*c->nodes));
    if (!c->nodes) return ENOMEM;
    j->checksum = digest(COPY_MAGIC, &h, sizeof(h));
    for (unsigned i = 0; i < j->count; ++i) {
        CopyRecord r;
        if ((error = journal_io(j->fd, &r, sizeof(r), false))) return error;
        j->checksum = digest(j->checksum, &r, sizeof(r));
        if ((error = restore_copy(c, i, &r))) return error;
    }
    uint64_t checksum;
    error = journal_io(j->fd, &checksum, sizeof(checksum), false);
    if (error || checksum != j->checksum) return EIO;
    for (unsigned i = j->count; i-- > 0;) {
        CopyNode *n = &c->nodes[i];
        Entry *e = &n->e;
        if (e->is_backup && !n->replacement) return EINVAL;
        if (e->parent && !e->is_backup) {
            CopyNode *parent = &c->nodes[e->parent->journal_index];
            if (parent->end < n->end) parent->end = n->end;
            e->next = e->parent->child;
            e->parent->child = e;
        }
        if (!e->skip && e->tmp[0] && n->root == i) ++c->publications;
    }
    while ((uint64_t)st.st_size - size >= sizeof(MoveEvent)) {
        MoveEvent ev;
        if ((error = journal_io(j->fd, &ev, sizeof(ev), false))) return error;
        MoveEvent empty = {0};
        if ((uint64_t)st.st_size - size == sizeof(ev) && !memcmp(&ev, &empty, sizeof(ev))) break;
        checksum = ev.checksum;
        ev.checksum = 0;
        if (checksum != digest(j->checksum, &ev, sizeof(ev))) return EIO;
        j->checksum = checksum;
        if ((error = copy_reduce(c, ev))) return error;
        size += sizeof(ev);
    }
    if ((error = verify(j->path, -1, j->manifest))) return error;
    /* A short final append was never allowed to authorize a mutation. */
    if (!list && size != (uint64_t)st.st_size) {
        if (RETRY(ftruncate(j->fd, size)) || RETRY(fsync(j->fd)) || RETRY(fversion(j->fd, &j->manifest))) return errno;
    }
    if (!list && RETRY(lseek(j->fd, size, SEEK_SET)) < 0) return errno;
    return verify(j->path, -1, j->manifest);
}

static int copy_expected(const char *path, Version expected) {
    int error = expected.filesystem ? verify(path, -1, expected) : absent(path);
    return error == ENOENT ? EAGAIN : error;
}

static bool same_version(Version a, Version b) {
    return identical(a, b) && a.changes == b.changes;
}

static int copy_bound(const char *path, Version expected, Version *now) {
    Path dir;
    strcpy(dir, path);
    parent_path(dir);
    int error = plain_directories(dir);
    if (!error) error = bound_parent(path, expected, now);
    if (error == EIO) {
        /* Ext2 suppresses version queries after a failed flush until a
         * successful barrier. Retry the barrier before trusting any name. */
        int fd = RETRY(open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
        if (fd < 0) return errno;
        error = finish(fd, RETRY(fsync(fd)) ? errno : 0);
        if (!error) error = bound_parent(path, expected, now);
    }
    return error == ENOENT ? EAGAIN : error;
}

static const char *copy_location(CopyJournal *c, Entry *e) {
    return c->nodes[c->nodes[e->journal_index].root].e.publication == PUBLISHED ? e->dst : e->tmp;
}

static int copy_problem(CopyJournal *c, const char *path, int error) {
    if (error) c->problem = path;
    return error == ENOENT ? EAGAIN : error;
}

static int copy_source(CopyJournal *c, Entry *e) {
    CopyNode *n = &c->nodes[e->journal_index];
    if (e->is_backup && n->replacement->publication == PUBLISHED) return 0;
    Version now, parent = e->source_folder;
    if (e->parent && !e->is_backup) parent = e->parent->original;
    int error = copy_bound(e->src, parent, &now);
    if (!error) error = check_source(e);
    return copy_problem(c, e->src, error);
}

/* Check children as well as the root inode: editing a file inside a directory
 * need not change the directory's version. */
static int copy_tree_names(CopyJournal *c, CopyNode *root, bool published) {
    Entry *e = &root->e;
    for (unsigned k = e->journal_index; k < root->end; ++k) {
        Entry *x = &c->nodes[k].e;
        if (!c->nodes[k].ready || c->nodes[k].root != e->journal_index) return EIO;
        const char *path = published ? x->dst : x->tmp;
        int error = copy_expected(path, x->owner->copy);
        if (error) return copy_problem(c, path, error);
    }
    return published ? copy_expected(e->tmp, (Version){0}) : copy_expected(e->dst, e->dest);
}

/* Resolve exactly one logged namespace intent. A name, inode version and
 * parent must agree; an occupied staging name is never adopted by spelling. */
static int settle_copy(CopyJournal *c, bool cancel) {
    if (!c->pending) return 0;
    CopyNode *n = &c->nodes[c->intent.index];
    Entry *e = &n->e;
    Version before = c->intent.version, now;
    unsigned long epoch = szpont_tree_epoch();
    CopyNode *root = &c->nodes[n->root];
    int error = copy_bound(root->e.tmp, *copy_parent(root), &now);
    if (!error) error = copy_bound(e->tmp, before, &now);
    if (error) return copy_problem(c, e->tmp, error);
    if (c->intent.step == CP_UNSEAL) {
        struct stat st;
        if (RETRY(szpont_lversion(e->tmp, &now)) || RETRY(lstat(e->tmp, &st))) error = errno;
        if (!error && (!identical(now, e->copy) || !S_ISDIR(st.st_mode) ||
            (now.changes != e->copy.changes &&
            (now.changes != e->copy.changes + 1 || (st.st_mode & 07777) != 0700)))) error = EAGAIN;
        if (!error && epoch != szpont_tree_epoch()) error = EAGAIN;
        if (!error && now.changes != e->copy.changes) error = sync_parent(e->tmp, before);
        if (!error) error = copy_log(c, e, now.changes == e->copy.changes ? CP_NO_CHANGE : CP_UNSEALED, now);
        return copy_problem(c, e->tmp, error);
    }
    bool unchanged = same_version(before, now);
    enum CopyStep done;
    switch (c->intent.step) {
    case CP_PUBLISH:
        done = CP_PUBLISHED;
        /* During cancellation a verified staging inode proves the rename
         * did not take place, even if someone edited its intended target. */
        if (cancel && !verify(e->tmp, -1, e->owner->copy)) {
            unchanged = true;
            error = 0;
        } else {
            if (!unchanged && now.changes != before.changes + 1 &&
                (!e->dest.filesystem || now.changes != before.changes + 2)) return copy_problem(c, e->dst, EAGAIN);
            error = copy_tree_names(c, n, !unchanged);
        }
        break;
    case CP_REMOVE:
        done = CP_REMOVED;
        if (!unchanged && now.changes != before.changes + 1) return copy_problem(c, e->tmp, EAGAIN);
        error = copy_expected(e->tmp, unchanged ? e->owner->copy : (Version){0});
        break;
    case CP_LINK: {
        done = CP_LINKED;
        if (!e->shared || (!unchanged && now.changes != before.changes + 1)) return copy_problem(c, e->tmp, EAGAIN);
        Version owner = e->shared->owner->copy;
        if (!unchanged) ++owner.changes;
        error = copy_expected(copy_location(c, e->shared), owner);
        if (!error) error = copy_expected(e->tmp, unchanged ? (Version){0} : owner);
        break;
    }
    default: return EINVAL;
    }
    if (!error && epoch != szpont_tree_epoch()) error = EAGAIN;
    if (error) return copy_problem(c, e->tmp, error);
    /* The destination volume may differ from the journal's volume. Flush
     * the namespace first, or replay could see a logged rename rolled back. */
    if (!unchanged) error = sync_parent(e->tmp, now);
    if (!error) error = copy_log(c, e, unchanged ? CP_NO_CHANGE : done, now);
    return copy_problem(c, e->tmp, error);
}

static int copy_partial(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    if (n->ready || e->removal == REMOVAL_SYNCED || !e->copy.filesystem) return 0;
    CopyNode *root = &c->nodes[n->root];
    Version parent;
    int error = copy_bound(root->e.tmp, *copy_parent(root), &parent);
    if (!error) error = copy_bound(e->tmp, *copy_parent(n), &parent);
    if (error) return copy_problem(c, e->tmp, error);
    Version now = e->copy;
    if (n->metadata) error = recover_metadata(e, n->metadata, &now);
    else if (S_ISREG(e->st.st_mode) && !n->data && !n->partial) {
        /* If the exact creation version survived, no file data was written. */
        if (verify(e->tmp, -1, now)) {
            error = copy_source(c, e);
            if (!error) error = recover_prefix(e, false, &now);
        }
    }
    if (!error && !same_version(now, e->copy))
        error = copy_log(c, e, n->metadata == OWNER_INTENT ? CP_OWNER :
                         n->metadata == MODE_INTENT ? CP_MODE : n->metadata == TIMES_INTENT ? CP_TIMES : CP_PARTIAL, now);
    return copy_problem(c, e->tmp, error);
}

static int check_copy(CopyJournal *c) {
    int error = verify(c->file.path, -1, c->file.manifest);
    for (unsigned i = 0; !error && i < c->file.count; ++i) {
        CopyNode *n = &c->nodes[i], *root = &c->nodes[n->root];
        Entry *e = &n->e;
        if (e->skip) continue;
        error = copy_source(c, e);
        if (error) break;
        const char *path = copy_location(c, e);
        if (n == root) {
            Version now;
            error = copy_bound(e->dst, *copy_parent(n), &now);
            if (!error && e->parent && !same_version(now, *copy_parent(n))) error = EAGAIN;
            if (!error && opt.guarded) error = check_route(e);
            if (error) return copy_problem(c, e->dst, error);
            if (e->publication == PUBLISHED) error = copy_expected(e->tmp, (Version){0});
            else error = copy_expected(e->dst, e->dest);
            if (error) return copy_problem(c, e->dst, error);
        }
        if (path[0]) {
            error = copy_expected(path, e->owner->copy);
            if (error) return copy_problem(c, path, error);
        }
    }
    return error;
}

static int discard_copy_node(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    Version now, expected = *copy_parent(n);
    CopyNode *root = &c->nodes[n->root];
    int error = copy_bound(root->e.tmp, *copy_parent(root), &now);
    if (!error) error = copy_bound(e->tmp, expected, &now);
    if (!error && e->parent && (!c->cancelling || root != n) && !same_version(now, expected)) error = EAGAIN;
    if (!error) error = copy_log(c, e, CP_REMOVE, now);
    unsigned long epoch = szpont_tree_epoch();
    if (!error) error = copy_bound(root->e.tmp, *copy_parent(root), &expected);
    if (!error) error = copy_bound(e->tmp, now, &expected);
    if (!error && !same_version(now, expected)) error = EAGAIN;
    if (!error && RETRY(szpont_publish_tree(e->tmp, NULL, &e->owner->copy, &now, epoch))) error = errno;
    if (!error) error = settle_copy(c, c->cancelling);
    return copy_problem(c, e->tmp, error);
}

static int stage_copy_link(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    Version now, expected = *copy_parent(n);
    int error = copy_bound(e->tmp, expected, &now);
    if (!error && e->parent && !same_version(now, expected)) error = EAGAIN;
    if (!error) error = copy_log(c, e, CP_LINK, now);
    if (!error) error = copy_bound(e->tmp, now, &expected);
    if (!error && !same_version(now, expected)) error = EAGAIN;
    if (!error) error = copy_expected(e->tmp, (Version){0});
    if (!error) error = copy_expected(copy_location(c, e->shared), e->shared->owner->copy);
    if (!error && RETRY(link(copy_location(c, e->shared), e->tmp))) error = errno;
    return error ? error : settle_copy(c, false);
}

static int stage_copy_node(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    if (n->ready) return 0;
    int error = copy_source(c, e);
    if (error) return error;
    Version now, expect = *copy_parent(n);
    error = copy_bound(e->tmp, expect, &now);
    if (!error && e->parent && !same_version(now, expect)) error = EAGAIN;
    if (error) return copy_problem(c, e->tmp, error);
    if (e->shared) return copy_problem(c, e->tmp, stage_copy_link(c, n));
    if (S_ISREG(e->st.st_mode) && e->copy.filesystem && !n->data) {
        error = discard_copy_node(c, n);
        if (error) return error;
    }
    bool finalize_file = S_ISREG(e->st.st_mode) && e->copy.filesystem;
    if (!e->copy.filesystem) {
        error = reserve_creation(c);
        if (error) return copy_problem(c, c->file.path, error);
        mode_t mask = umask(0077);
        copy_writer = c;
        error = create(e, NULL);
        copy_writer = NULL;
        umask(mask);
        if (error) return copy_problem(c, e->tmp, error);
    }
    if (S_ISLNK(e->st.st_mode) && opt.verify) {
        Path a, b;
        ssize_t len = RETRY(readlink(e->src, a, sizeof(a)));
        if (len < 0) return copy_problem(c, e->src, errno);
        ssize_t got = RETRY(readlink(e->tmp, b, sizeof(b)));
        if (got < 0 || len >= (ssize_t)sizeof(a) || len != got || len != e->st.st_size || memcmp(a, b, len))
            return copy_problem(c, e->tmp, got < 0 ? errno : EAGAIN);
    }
    if (S_ISDIR(e->st.st_mode)) {
        for (Entry *child = e->child; child; child = child->next) {
            error = stage_copy_node(c, &c->nodes[child->journal_index]);
            if (error) return error;
        }
        if (opt.verify && !e->prefix) error = check_directory(e, e->src, e->original);
        if (!error && opt.verify) error = check_directory(e, e->tmp, e->copy);
        if (error) return copy_problem(c, e->tmp, error);
    }
    if (finalize_file || S_ISDIR(e->st.st_mode)) {
        int flags = O_RDONLY | O_NOFOLLOW | (finalize_file ? 0 : O_DIRECTORY);
        int fd = RETRY(open(e->tmp, flags));
        if (fd < 0 && finalize_file && errno == EACCES) fd = RETRY(open(e->tmp, O_WRONLY | O_NOFOLLOW));
        if (fd < 0) return copy_problem(c, e->tmp, errno);
        copy_writer = c;
        error = finish(fd, finalize(e, fd));
        copy_writer = NULL;
        if (error) return copy_problem(c, e->tmp, error);
    }
    return copy_problem(c, e->tmp, copy_log(c, e, CP_READY, e->copy));
}

static int confirm_copy(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    if (e->durability == DURABLE) return 0;
    Version now;
    int error = copy_bound(e->dst, *copy_parent(n), &now);
    if (!error) error = copy_tree_names(c, n, true);
    if (!error) error = sync_parent(e->dst, now);
    if (!error) error = copy_tree_names(c, n, true);
    if (!error) error = copy_log(c, e, CP_CONFIRM, now);
    return copy_problem(c, e->dst, error);
}

static int publish_copy(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    int error = stage_copy_node(c, n);
    if (error) return error;
    Version now;
    error = copy_bound(e->dst, *copy_parent(n), &now);
    if (!error && e->parent && !same_version(now, *copy_parent(n))) error = EAGAIN;
    if (!error) error = sync_parent(e->tmp, now);
    if (!error) error = copy_log(c, e, CP_PUBLISH, now);
    unsigned long epoch = szpont_tree_epoch();
    if (!error) error = check_route(e);
    Version after;
    if (!error) error = copy_bound(e->dst, now, &after);
    if (!error && !same_version(after, now)) error = EAGAIN;
    if (!error) error = copy_tree_names(c, n, false);
    for (unsigned k = e->journal_index; !error && k < n->end; ++k)
        error = copy_source(c, &c->nodes[k].e);
    if (!error && e->backup) error = copy_expected(e->backup->dst, e->backup->owner->copy);
    if (!error) {
        int rc = !e->dest.filesystem ? szpont_publish_tree(e->tmp, e->dst, &e->owner->copy, &now, epoch) :
                 e->shared ? szpont_publish_link(e->tmp, e->dst, &e->owner->copy, &e->dest, &now, epoch) :
                             szpont_publish_sibling(e->tmp, e->dst, &e->owner->copy, &e->dest, &now, epoch);
        if (rc) error = errno == EEXIST ? EAGAIN : errno;
    }
    if (!error) error = settle_copy(c, false);
    if (!error && e->publication != PUBLISHED) error = EIO;
    return error ? error : confirm_copy(c, n);
}

static int finish_copy(CopyJournal *c) {
    Journal *j = &c->file;
    unsigned long epoch = szpont_tree_epoch();
    Version dir;
    int error = verify(j->path, -1, j->manifest);
    if (!error && RETRY(fversion(j->lock, &dir))) error = errno;
    if (!error && RETRY(szpont_publish_tree(j->path, NULL, &j->manifest, &dir, epoch))) error = errno;
    if (!error && RETRY(fsync(j->lock))) error = errno;
    return copy_problem(c, j->path, error);
}

/* A prepared directory has the source mode, which may be read-only. Reopen
 * only the registered staging inode so its verified children can be removed. */
static int unseal_copy(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    int error = copy_partial(c, n);
    Version parent;
    if (!error) error = copy_bound(e->tmp, *copy_parent(n), &parent);
    if (!error) error = copy_expected(e->tmp, e->copy);
    if (error || !RETRY(access(e->tmp, W_OK | X_OK))) return copy_problem(c, e->tmp, error);
    int fd = RETRY(open(e->tmp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return copy_problem(c, e->tmp, errno);
    error = verify(NULL, fd, e->copy);
    if (!error) error = copy_log(c, e, CP_UNSEAL, parent);
    if (!error && RETRY(fchmod(fd, 0700))) error = errno;
    error = finish(fd, error);
    if (!error) error = settle_copy(c, true);
    return copy_problem(c, e->tmp, error);
}

static int run_copy(CopyJournal *c, bool cancel) {
    int error = settle_copy(c, cancel || c->cancelling);
    if (error) return error;
    if (cancel && !c->cancelling) {
        error = copy_log(c, &c->nodes[0].e, CP_CANCEL, (Version){0});
        if (error) return error;
    }
    if (c->cancelling) {
        for (unsigned i = 0; i < c->file.count; ++i) {
            CopyNode *n = &c->nodes[i];
            Entry *e = &n->e;
            if (c->nodes[n->root].e.publication != PUBLISHED && S_ISDIR(e->st.st_mode) && e->child &&
                e->copy.filesystem && e->removal != REMOVAL_SYNCED && (error = unseal_copy(c, n))) return error;
        }
        for (unsigned i = c->file.count; i-- > 0;) {
            CopyNode *n = &c->nodes[i];
            Entry *e = &n->e;
            Entry *root = &c->nodes[n->root].e;
            if (root->publication == PUBLISHED) {
                if (root == e && (error = confirm_copy(c, n))) return error;
                continue;
            }
            if (!e->tmp[0] || e->removal == REMOVAL_SYNCED) continue;
            if (!e->owner->copy.filesystem) error = copy_expected(e->tmp, (Version){0});
            else {
                error = copy_partial(c, n);
                if (!error) error = discard_copy_node(c, n);
            }
            if (error) return copy_problem(c, e->tmp, error);
        }
        return finish_copy(c);
    }
    for (unsigned i = 0; i < c->file.count; ++i) {
        CopyNode *n = &c->nodes[i];
        if ((error = copy_partial(c, n))) return error;
    }
    if ((error = check_copy(c))) return error;
    for (unsigned i = 0; i < c->file.count;) {
        CopyNode *n = &c->nodes[i];
        Entry *e = &n->e;
        if (e->skip || !e->tmp[0]) { ++i; continue; }
        c->problem = e->dst;
        error = e->publication == PUBLISHED ? confirm_copy(c, n) : publish_copy(c, n);
        if (error) return error;
        i = n->end;
    }
    error = check_copy(c);
    return error ? error : finish_copy(c);
}

static int close_copy(CopyJournal *c, int error) {
    free(c->nodes);
    return journal_close(&c->file, error);
}

static int journal_copy(Operation *plan, int count, int space_error) {
    CopyJournal c = {0};
    int error = journal_directory(&c.file, true);
    if (!error) error = start_copy(&c, plan, count);
    if (!error) error = space_error ? space_error : load_copy(&c, false);
    if (!error) error = run_copy(&c, false);
    if (error) {
        DisplayPath out;
        fprintf(stderr, "cp: %s: %s\n", display(out, c.problem ? c.problem : "copy journal"), reason(error));
        if (c.file.path[0] && absent(c.file.path) == EAGAIN)
            fprintf(stderr, "cp: pending %s; use cp --resume %s or cp --abort %s\n", c.file.id, c.file.id, c.file.id);
    }
    return close_copy(&c, error);
}

static int open_copy(CopyJournal *c, const char *id, bool list) {
    Journal *j = &c->file;
    int error = journal_path(j, id);
    if (error) return error;
    j->fd = RETRY(open(j->path, (list ? O_RDONLY : O_RDWR) | O_NOFOLLOW | O_NONBLOCK));
    if (j->fd < 0) return errno;
    if (!list) {
        struct stat st;
        if (RETRY(fstat(j->fd, &st))) return errno;
        if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) || st.st_nlink != 1) return EACCES;
        if (RETRY(fsync(j->fd)) || RETRY(fsync(j->lock))) return errno;
    }
    return load_copy(c, list);
}

static int list_copies(Journal *j) {
    DIR *dir = opendir(j->dir);
    if (!dir) return errno;
    int error = 0;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de) {
            if (errno == EINTR) continue;
            if (errno) error = errno;
            break;
        }
        if (!valid_id(de->d_name)) continue;
        CopyJournal c = { .file = { .fd = -1, .lock = -1 } };
        strcpy(c.file.dir, j->dir);
        int rc = open_copy(&c, de->d_name, true);
        if (rc) printf("%s\tunreadable or corrupt manifest\n", de->d_name);
        else {
            DisplayPath src, dst;
            Entry *e = &c.nodes[c.nodes[0].e.is_backup].e;
            printf("%s\t%s\t%u/%u confirmed (%u prepared, %u published)\t%s -> %s\n", c.file.id,
                   c.cancelling ? "cancelling" : c.pending ? "unconfirmed" :
                   c.confirmed == c.publications ? "complete" : "pending",
                   c.confirmed, c.publications, c.prepared - c.published, c.published - c.confirmed,
                   display(src, e->src), display(dst, e->dst));
        }
        rc = close_copy(&c, rc);
        if (rc) error = rc;
    }
    if (closedir(dir) && !error) error = errno;
    return error;
}

int copy_recovery(CopyRecovery action, const char *id) {
    opt.name = "cp";
    opt.journal = true;
    CopyJournal c = {0};
    int error = journal_directory(&c.file, false);
    if (action == COPY_LIST) {
        if (!error) error = list_copies(&c.file);
        else if (error == ENOENT) error = 0;
    } else if (!error) {
        error = open_copy(&c, id, false);
        if (!error) error = run_copy(&c, action == COPY_ABORT);
    }
    if (error) {
        DisplayPath out;
        fprintf(stderr, "cp: recovery %s: %s%s%s\n", id ? id : "list", reason(error),
                c.problem ? ": " : "", c.problem ? display(out, c.problem) : "");
    }
    return close_copy(&c, error) ? 1 : 0;
}
