/* A redirect extends the original checksummed log. The version vector binds
 * each new publication parent, including those created after review. Replace
 * the manifest atomically: no prefix of a redirect is a valid new plan. */
typedef struct {
    Path path;
    Version base;
    uint64_t copy_links;
    Version folders[];
} Redirect;

static size_t redirect_size(Journal *j) {
    return sizeof(Redirect) + j->count * sizeof(Version);
}

static bool redirectable(MoveNode *n) {
    Entry *e = &n->e;
    return !n->frozen && !e->is_backup && !e->skip && !merging(e) && e->publication != PUBLISHED;
}

static int redirect_names(Journal *j, Redirect *to, unsigned i, Path dst, Path tmp) {
    MoveNode *n = &j->nodes[i];
    Entry *root = &j->nodes[n->root].e;
    strcpy(dst, to->path);
    int error = components(dst, relative_name(opt.source_root, n->e.src), true);
    if (error) return error;
    strcpy(tmp, to->path);
    error = components(tmp, relative_name(opt.source_root, root->src), true);
    if (error) return error;
    parent_path(tmp);
    char name[64];
    snprintf(name, sizeof(name), ".szp-%s-r%u-%u", j->id, j->route + 1, n->root);
    error = append(tmp, name);
    if (!error && i != n->root) {
        if (!contains(root->src, n->e.src) || !strcmp(root->src, n->e.src)) return EINVAL;
        error = components(tmp, relative_name(root->src, n->e.src), true);
    }
    return error;
}

static int archive_stage(Journal *j, unsigned i) {
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e;
    bool intent = j->pending && j->intent.index == i;
    bool linking = intent && j->intent.step == LINKING;
    if (linking && !e->anchor) return EINVAL;
    if (!e->owner->copy.filesystem && !linking) return 0;
    Residue *r = calloc(1, sizeof(*r));
    if (!r) return ENOMEM;
    strcpy(r->base, opt.base_path);
    strcpy(r->tmp, e->tmp);
    strcpy(r->dst, e->dst);
    r->volume = opt.base;
    r->parent = i == n->root ? e->folder : e->parent->copy;
    r->copy = e->owner->copy;
    r->index = i;
    r->metadata = n->metadata;
    r->partial = !n->ready && S_ISREG(e->st.st_mode) && !linking;
    r->uncertain = j->pending && j->intent.step == PUBLISHING && j->intent.index == n->root;
    if (intent && j->intent.step == DISCARDING) r->cleaning = j->intent.version;
    if (linking) {
        r->copy = e->anchor->copy;
        ++r->copy.changes;
        r->link_parent = j->intent.version;
    }
    r->next = j->old;
    j->old = r;
    return 0;
}

static int apply_redirect(Journal *j, Redirect *to) {
    if (!opt.source_base.filesystem || !safe_path(to->path) || !to->base.filesystem ||
        j->aborting || (j->pending && j->intent.step == UNLINKING)) return EINVAL;
    /* Snapshot all aliases before resetting any owner. Reverse creation
     * order then gives a non-recursive, version-checked cleanup order. */
    for (unsigned i = 0; i < j->count; ++i) {
        MoveNode *n = &j->nodes[i];
        if (n->frozen || j->nodes[n->root].e.publication == PUBLISHED || n->e.skip) continue;
        int error = archive_stage(j, i);
        if (error) return error;
    }
    Entry *links[BUCKETS] = {0};
    for (unsigned i = 0; i < j->count; ++i) {
        MoveNode *n = &j->nodes[i];
        Entry *e = &n->e;
        if (!redirectable(&j->nodes[n->root])) {
            n->frozen = true;
            continue;
        }
        if (!to->folders[n->root].filesystem || e->removal != RETAINED ||
            !contains(opt.source_root, e->src) || !strcmp(opt.source_root, e->src)) return EINVAL;
        int error = redirect_names(j, to, i, e->dst, e->tmp);
        if (error) return error;
        if (i == n->root) {
            e->parent = NULL; /* source ancestry is still in n->parent */
            e->folder = to->folders[i];
        }
        e->backup = NULL;
        e->dest = e->copy = (Version){0};
        e->owner = e;
        e->copy_links = to->copy_links;
        e->link_next = NULL;
        e->anchor = index_link(links, e, &j->nodes[n->root].e);
        n->ready = false;
        n->metadata = 0;
    }
    ++j->route;
    j->pending = false;
    j->irreversible = true;
    opt.base = to->base;
    strcpy(opt.base_path, to->path);
    return 0;
}

static int read_redirect(Journal *j, uint64_t *size, uint64_t limit) {
    size_t len = redirect_size(j);
    uint64_t checksum;
    if (*size + len + sizeof(checksum) > limit) return EIO;
    Redirect *to = malloc(len);
    if (!to) return ENOMEM;
    int error = journal_io(j->fd, to, len, false);
    if (!error) error = journal_io(j->fd, &checksum, sizeof(checksum), false);
    if (!error && checksum != digest(j->checksum, to, len)) error = EIO;
    if (!error) {
        j->checksum = checksum;
        *size += len + sizeof(checksum);
        error = apply_redirect(j, to);
    }
    free(to);
    return error;
}

static int save_redirect(Journal *j, Redirect *to) {
    Journal draft = {.lock = j->lock, .fd = -1};
    strcpy(draft.dir, j->dir);
    Path path;
    uint64_t id;
    int error = journal_draft(&draft, &id, path);
    if (error) return error;
    if (RETRY(lseek(j->fd, 0, SEEK_SET)) < 0) error = errno;
    while (!error) {
        char buf[16384];
        ssize_t n = RETRY(read(j->fd, buf, sizeof(buf)));
        if (!n) break;
        error = n < 0 ? errno : journal_io(draft.fd, buf, n, true);
    }
    MoveEvent ev = {.step = REDIRECT};
    ev.checksum = digest(j->checksum, &ev, sizeof(ev));
    size_t len = redirect_size(j);
    uint64_t checksum = digest(ev.checksum, to, len);
    if (!error) error = journal_io(draft.fd, &ev, sizeof(ev), true);
    if (!error) error = journal_io(draft.fd, to, len, true);
    if (!error) error = journal_io(draft.fd, &checksum, sizeof(checksum), true);
    if (!error && RETRY(fsync(draft.fd))) error = errno;
    Version file, dir;
    unsigned long epoch = szpont_tree_epoch();
    if (!error && (fversion(draft.fd, &file) || fversion(j->lock, &dir))) error = errno;
    if (!error && szpont_publish_sibling(path, j->path, &file, &j->manifest, &dir, epoch)) error = errno;
    if (error) {
        publish_draft(&draft, path, error);
        return finish(draft.fd, error);
    }
    error = finish(j->fd, 0);
    j->fd = draft.fd;
    if (!error && RETRY(fsync(j->lock))) error = errno;
    if (!error && RETRY(fversion(j->fd, &j->manifest))) error = errno;
    j->checksum = checksum;
    return error ? error : apply_redirect(j, to);
}

static void show_residues(Journal *j) {
    for (Residue *r = j->old; r; r = r->next) {
        DisplayPath tmp, dst;
        printf("old stage: %s", display(tmp, r->tmp));
        if (r->uncertain) printf(" (publication durability unconfirmed: %s)", display(dst, r->dst));
        printf("\n");
    }
}

/* Never delete a published name, even when the original rename lost its
 * durability acknowledgement. Verify and sync that name, then retain it. */
static int cleanup_one(Journal *j, Residue *r) {
    Path folder;
    strcpy(folder, r->tmp);
    parent_path(folder);
    int error = pinned_directory(r->base, r->volume);
    if (error) return error;
    Version parent, now;
    int status = absent(r->tmp);
    if (status && status != EAGAIN) return status;
    bool missing = !status;
    if (missing && r->uncertain) {
        strcpy(folder, r->dst);
        parent_path(folder);
        error = pinned_directory(folder, r->parent);
        if (!error) error = verify(r->dst, -1, r->copy);
        if (!error) error = sync_parent(r->dst, r->parent);
        if (!error) error = verify(r->dst, -1, r->copy);
        if (error) return error;
        DisplayPath path;
        printf("retained old publication: %s\n", display(path, r->dst));
        return log_step(j, r->index, CLEANED_OLD, r->copy);
    }
    error = plain_directories(folder);
    if (!error) error = bound_parent(r->tmp, r->parent, &parent);
    if (error) return error;
    if (missing && !r->cleaning.filesystem && r->link_parent.filesystem &&
        parent.changes == r->link_parent.changes)
        return log_step(j, r->index, CLEANED_OLD, parent);
    if (r->cleaning.filesystem) {
        if (parent.changes != r->cleaning.changes + missing) return EAGAIN;
    } else if (missing) return EAGAIN;
    if (!missing) {
        if (r->link_parent.filesystem && parent.changes != r->link_parent.changes + 1) return EAGAIN;
        Entry probe = j->nodes[r->index].e;
        strcpy(probe.tmp, r->tmp);
        probe.copy = r->copy;
        if (r->metadata) {
            error = recover_metadata(&probe, r->metadata, &now);
            if (error) return error;
            probe.copy = now;
        }
        if (r->partial) {
            /* A completed replacement can validate a killed writer's prefix
             * even after the original source has been durably unlinked. */
            if (probe.removal == REMOVAL_SYNCED) {
                strcpy(probe.src, probe.dst);
                probe.original = j->nodes[r->index].e.owner->copy;
            }
            error = recover_prefix(&probe, r->metadata != 0, &now);
            if (error) return error;
            probe.copy = now;
        }
        if ((error = verify(r->tmp, -1, probe.copy))) return error;
        if (!r->cleaning.filesystem && (error = log_step(j, r->index, CLEANING_OLD, parent))) return error;
        unsigned long epoch = szpont_tree_epoch();
        if ((error = pinned_directory(r->base, r->volume)) || (error = plain_directories(folder))) return error;
        if (szpont_publish_tree(r->tmp, NULL, &probe.copy, &parent, epoch)) return errno;
    }
    if ((error = sync_parent(r->tmp, r->parent)) || (error = absent(r->tmp))) return error;
    return log_step(j, r->index, CLEANED_OLD, parent);
}

static int cleanup_old(Journal *j) {
    if (!j->old) return ENOENT;
    while (j->old) {
        int error = cleanup_one(j, j->old);
        if (error) return error;
    }
    /* Cleanup never authorizes pending source removals. */
    if (j->pending) return 0;
    for (unsigned i = 0; i < j->count; ++i) {
        MoveNode *n = &j->nodes[i];
        if (!n->keep && !n->e.is_backup && n->e.removal != REMOVAL_SYNCED) return 0;
    }
    return finish_plan(j);
}

static int review_redirect(Journal *j, Redirect *to, const char *token) {
    if (j->aborting || (j->pending && j->intent.step == UNLINKING)) return EBUSY;
    if (identical(to->base, opt.base) || contains(j->dir, to->path)) return EINVAL;
    unsigned long epoch = szpont_tree_epoch();
    int error = pinned_directory(opt.source_root, opt.source_base);
    if (error) return error;
    Volume *v = NULL;
    error = volume_for(&v, to->base, to->path, &v);
    if (error) { free(v); return error; }
    to->copy_links = v->copy_links;
    Version previous = opt.base;
    Path previous_path;
    strcpy(previous_path, opt.base_path);
    strcpy(opt.base_path, to->path);
    strcpy(opt.base_prefix.path, to->path);
    opt.base = opt.base_prefix.version = to->base;
    opt.dry_run = true;
    Entry *links[BUCKETS] = {0};
    Entry pool = {.folder = to->base};
    Entry *pending = j->pending ? &j->nodes[j->intent.index].e : NULL;
    Entry *old_anchor = pending ? pending->anchor : NULL;
    unsigned count = 0;
    show_residues(j);
    for (unsigned i = 0; i < j->count; ++i) {
        MoveNode *n = &j->nodes[i];
        Entry *e = &n->e;
        DisplayPath src, path;
        int rc = project_source(j, i);
        if (!rc && !e->is_backup && contains(e->src, to->path)) rc = EINVAL;
        if (rc) {
            printf("source conflict: %s: %s\n", display(src, e->src), reason(rc));
            error = rc;
            continue;
        }
        if (i != n->root) continue;
        if (!redirectable(n)) {
            printf("%s: %s (%s)\n", e->publication == PUBLISHED ? "committed" :
                   e->is_backup ? "old backup" : e->skip ? "skipped" : "merge directory",
                   display(path, e->dst), e->removal == REMOVAL_SYNCED ? "source removed" : "retained");
            if (n->frozen && e->is_backup) continue;
            if (!e->is_backup || e->publication == PUBLISHED) continue;
        }
        if (j->pending && j->intent.step == PUBLISHING && j->intent.index == i)
            printf("publication durability unconfirmed: %s\n", display(path, e->dst));
        if (e->owner->copy.filesystem) printf("old staging pending: %s\n", display(path, e->tmp));
        if (e->is_backup) continue;
        ++count;
        Entry proposal = {0};
        rc = redirect_names(j, to, i, proposal.dst, proposal.tmp);
        if (!rc && overlaps(proposal.dst, j->dir)) rc = EINVAL;
        if (!rc && overlaps(to->path, opt.source_root)) {
            for (unsigned k = 0; k < j->count; ++k) {
                Entry *other = &j->nodes[k].e;
                if (j->nodes[k].parent == UINT32_MAX && !other->is_backup &&
                    (overlaps(other->src, proposal.dst) || overlaps(other->src, proposal.tmp))) {
                    rc = EINVAL;
                    break;
                }
            }
        }
        if (!rc) rc = plan_prefix(&proposal);
        if (!rc && proposal.folder.filesystem != to->base.filesystem) rc = EXDEV;
        if (!rc && RETRY(access(existing_prefix(proposal.prefix)->path, W_OK | X_OK))) rc = errno;
        if (!rc) rc = absent(proposal.dst);
        if (!rc) rc = absent(proposal.tmp);
        if (rc) {
            printf("target conflict: %s -> %s: %s\n", display(src, e->src), display(path, proposal.dst), reason(rc));
            error = rc;
            continue;
        }
        printf("redirect: %s -> %s\n", display(src, e->src), display(path, proposal.dst));
        e->prefix = proposal.prefix;
        to->folders[i] = proposal.folder;
        prefix_space(v, proposal.prefix);
        for (unsigned k = i; k < n->end; ++k) {
            Entry *item = &j->nodes[k].e;
            if (k != i) {
                if (!contains(opt.source_root, item->src) || !strcmp(opt.source_root, item->src)) rc = EINVAL;
                else rc = redirect_names(j, to, k, proposal.dst, proposal.tmp);
            }
            if (!rc) rc = queue_space(v, item, &pool, links);
            if (rc) { error = rc; break; }
        }
    }
    int space = remaining_space(v, 0);
    /* Capacity indexing uses the new volume's hard-link policy. A LINKING
     * intent still refers to the anchor selected on the old volume. */
    if (pending) pending->anchor = old_anchor;
    if (!error) error = space;
    if (!error && !count) error = EALREADY;
    if (!error && (epoch != szpont_tree_epoch() || verify(j->path, -1, j->manifest))) error = EAGAIN;
    char review[24];
    snprintf(review, sizeof(review), "%016lx", (unsigned long)digest(j->checksum, to, redirect_size(j)));
    if (!error && !token) printf("review: %s (mv --retarget %s DIR %s)\n", review, j->id, review);
    if (!error && token && strcmp(review, token)) error = EAGAIN;
    opt.dry_run = false;
    for (unsigned i = 0; !error && token && i < j->count; ++i) {
        Entry *e = &j->nodes[i].e;
        if (!e->prefix) continue;
        error = make_prefix(e->prefix);
        if (!error) to->folders[i] = e->prefix->version;
    }
    opt.base = previous;
    strcpy(opt.base_path, previous_path);
    if (!error && token) {
        error = save_redirect(j, to);
        if (!error) error = run_plan(j, false);
    }
    free_prefixes(opt.base_prefix.child);
    return error;
}

static int retarget(const char *id, const char *dir, const char *token) {
    opt.name = "mv";
    Journal j;
    int error = journal_directory(&j, false);
    if (!error) error = open_plan(&j, id, dir && !token);
    if (!error && !opt.source_base.filesystem) error = EINVAL;
    if (!error && (!dir || token) && (RETRY(fsync(j.fd)) || RETRY(fsync(j.lock)))) error = errno;
    if (!error && !dir) error = cleanup_old(&j);
    else if (!error) {
        Redirect *to = calloc(1, redirect_size(&j));
        error = to ? absolute(to->path, dir) : ENOMEM;
        if (!error && !safe_path(to->path)) error = EINVAL;
        if (!error) error = plain_directories(to->path);
        if (!error) error = directory_version(to->path, &to->base);
        if (!error) error = review_redirect(&j, to, token);
        free(to);
    }
    error = journal_close(&j, error);
    if (error) fprintf(stderr, "mv: %s %s: %s\n", dir ? "retarget" : "cleanup", id, reason(error));
    return error ? 1 : 0;
}
