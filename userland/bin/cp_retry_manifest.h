/* The journal is in publication order, not selection order. A selected
 * directory can span many publications, or share one with other selections
 * under an implicit --parents directory. */
enum RetryState { RETRY_DONE, RETRY_SKIP, RETRY_WAIT, RETRY_PARTIAL, RETRY_SYNC, RETRY_UNCERTAIN, RETRY_BLOCKED };

static enum RetryState retry_state(CopyJournal *c, unsigned index, bool *committed) {
    *committed = false;
    if (index == NO_NODE) return RETRY_WAIT;
    if (index == RETRY_SKIPPED) return RETRY_SKIP;
    CopyNode *selection = &c->nodes[index];
    enum RetryState state = RETRY_DONE;
    for (unsigned i = index; i < selection->end; ++i) {
        CopyNode *n = &c->nodes[i];
        Entry *root = &c->nodes[n->root].e;
        enum RetryState part;
        if (n->e.skip) part = RETRY_SKIP;
        else if (!root->tmp[0]) continue; /* merge container */
        else if (c->pending && c->intent.step == CP_PUBLISH && c->intent.index == n->root)
            part = RETRY_UNCERTAIN;
        else if (root->publication == PUBLISHED) {
            *committed = true;
            part = root->durability == DURABLE ? RETRY_DONE : RETRY_SYNC;
        } else part = root->copy.filesystem ? RETRY_PARTIAL : RETRY_WAIT;
        if (part > state) state = part;
    }
    /* A leaf's backup precedes the leaf in preorder. */
    Entry *backup = selection->e.backup;
    if (backup && backup->publication == PUBLISHED) {
        *committed = true;
        if (backup->durability != DURABLE && state < RETRY_SYNC) state = RETRY_SYNC;
    }
    if (backup && c->pending && c->intent.step == CP_PUBLISH && c->intent.index == backup->journal_index)
        state = RETRY_UNCERTAIN;
    return state;
}

static int retry_init(RetryManifest *r, const char *file, TransferList *list, int count,
                      const char *journal, const char *input) {
    RetryHeader *h = &r->header;
    int error = absolute(h->path, file);
    if (error) return error;
    if (overlaps(h->path, journal) || (*input && overlaps(h->path, input))) return EINVAL;
    Path dir;
    strcpy(dir, h->path);
    parent_path(dir);
    if ((error = plain_directories(dir)) || (error = directory_version(dir, &h->parent)) ||
        (error = absent(h->path))) return error;
    if (RETRY(access(dir, W_OK | X_OK))) return errno;
    h->count = count;
    for (int i = 0; i < count; ++i) {
        const char *name = list->paths[i];
        r->node[i] = NO_NODE;
        Path src, dst;
        if (opt.rooted_list) {
            strcpy(src, opt.source_root);
            error = components(src, name, true);
        } else error = absolute(src, name);
        if (error) return error;
        strcpy(dst, opt.base_path);
        if (opt.parents) {
            /* Publishing inside a merge would invalidate its parent guard. */
            Path relative = "/";
            if ((error = components(relative, name, true))) return error;
            char *slash = strchr(relative + 1, '/');
            if (slash) *slash = 0;
            error = append(dst, relative + 1);
        } else error = append(dst, leaf(src));
        if (error) return error;
        if (overlaps(src, h->path) || overlaps(dst, h->path)) return EINVAL;
        size_t len = strlen(name) + 1;
        memcpy(r->data + h->bytes, name, len);
        h->bytes += len;
    }
    return 0;
}

/* Never adopt a pre-existing report by name. A recovery may replace only a
 * version logged before its guarded rename (including an interrupted one). */
static int retry_publish(RetryManifest *r, CopyJournal *c) {
    static const char *states[] = { "confirmed", "policy skip", "not started", "uncommitted",
                                    "durability uncertain", "publication uncertain", "conflict" };
    RetryHeader *h = &r->header;
    /* Do not advance the exact parent change counter used by settle_copy. */
    if (c && c->pending && identical(c->intent.version, h->parent)) return EBUSY;
    Path tmp;
    Version parent, old = {0}, staged = {0};
    int error = copy_bound(h->path, h->parent, &parent);
    if (error) return error;
    if (!RETRY(szpont_lversion(h->path, &old))) {
        if (!same_version(old, r->current) && !same_version(old, r->previous)) return EEXIST;
    } else if (errno != ENOENT) return errno;
    strcpy(tmp, h->path);
    parent_path(tmp);
    unsigned long id;
    if (RETRY(getrandom(&id, sizeof(id), 0)) != sizeof(id)) return EIO;
    char suffix[40];
    snprintf(suffix, sizeof(suffix), ".szpretry-%016lx", id);
    if ((error = append(tmp, suffix))) return error;
    mode_t mask = umask(0077);
    int fd = RETRY(open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
    error = fd < 0 ? errno : 0;
    umask(mask);
    if (error) return error;
    char *name = r->data;
    for (unsigned i = 0; !error && i < h->count; ++i) {
        bool committed;
        enum RetryState state = c ? retry_state(c, r->node[i], &committed) :
                                r->node[i] == RETRY_SKIPPED ? RETRY_SKIP :
                                r->node[i] == RETRY_CONFLICT ? RETRY_BLOCKED : RETRY_WAIT;
        size_t len = strlen(name) + 1;
        if (state != RETRY_DONE) {
            DisplayPath out;
            fprintf(stderr, "cp: retry0 '%s': %s\n", display(out, name), states[state]);
        }
        if (state >= RETRY_WAIT) error = journal_io(fd, name, len, true);
        name += len;
    }
    if (!error && RETRY(fsync(fd))) error = errno;
    if (RETRY(fversion(fd, &staged)) && !error) error = errno;
    error = finish(fd, error);
    if (!error && c) {
        enum CopyStep step = same_version(old, r->previous) ? CP_REPORT_RETRY : CP_REPORT;
        error = copy_log(c, &c->nodes[0].e, step, staged);
    }
    unsigned long epoch = szpont_tree_epoch();
    int bound = copy_bound(h->path, h->parent, &parent);
    if (!error) error = bound;
    if (!error) {
        int rc = old.filesystem ? szpont_publish_sibling(tmp, h->path, &staged, &old, &parent, epoch) :
                                 szpont_publish_tree(tmp, h->path, &staged, &parent, epoch);
        if (rc) error = errno;
    }
    if (error) {
        if (!bound && staged.filesystem) szpont_publish_tree(tmp, NULL, &staged, &parent, epoch);
        return error;
    }
    error = sync_parent(h->path, parent);
    return error ? error : verify(h->path, -1, staged);
}

static int retry_report(RetryManifest *r, CopyJournal *c) {
    int error = retry_publish(r, c);
    if (error) {
        DisplayPath out;
        fprintf(stderr, "cp: retry0 '%s': %s\n", display(out, r->header.path), reason(error));
    }
    return error;
}

/* Only release a failed copy to a plain files0 retry if no unresolved
 * selection already owns a publication (including a numbered backup). */
static bool retry_independent(CopyJournal *c) {
    if (c->pending) return false;
    for (unsigned i = 0; i < c->retry->header.count; ++i) {
        bool committed;
        if (retry_state(c, c->retry->node[i], &committed) >= RETRY_WAIT && committed) return false;
    }
    return true;
}

static void retry_skips(RetryManifest *r, Entry *e, bool skip) {
    skip |= e->skip;
    if (e->list_number && skip) r->node[e->list_number - 1] = RETRY_SKIPPED;
    for (Entry *child = e->child; child; child = child->next) retry_skips(r, child, skip);
}

/* Even a plain --files0-from must not start a second transfer from a
 * snapshot owned by an unfinished journal. Read only the fixed headers. */
static int retry_pending(const char *input) {
    Path dir, path = "";
    bool stream = !strcmp(input, "-");
    if (recovery_path(dir)) return 0;
    if (!stream && absolute(path, input)) return 0;
    DIR *d = opendir(dir);
    if (!d) return errno == ENOENT || !opt.retry_path[0] ? 0 : errno;
    struct stat source;
    bool regular = !RETRY(stream ? fstat(STDIN_FILENO, &source) : stat(input, &source)) && S_ISREG(source.st_mode);
    int error = 0;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            if (errno == EINTR) continue;
            error = errno;
            break;
        }
        if (!valid_id(de->d_name)) continue;
        Path file;
        strcpy(file, dir);
        if ((error = append(file, de->d_name))) break;
        int fd = RETRY(open(file, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
        if (fd < 0) {
            if (errno == ENOENT || !opt.retry_path[0]) continue;
            error = errno;
            break;
        }
        CopyHeader h;
        RetryHeader r;
        bool report = !journal_io(fd, &h, sizeof(h), false) && h.common.magic == COPY_MAGIC &&
                      h.common.format == 2 && !journal_io(fd, &r, sizeof(r), false) && safe_path(r.path);
        close(fd);
        struct stat target;
        Version input_version;
        bool original = report && regular && r.input.filesystem && identical(h.base, opt.base) &&
                        !RETRY(stream ? fversion(STDIN_FILENO, &input_version) : szpont_lversion(input, &input_version)) &&
                        same_version(input_version, r.input);
        if (report && (original || !strcmp(path, r.path) || !strcmp(opt.retry_path, r.path) ||
            (regular && !RETRY(lstat(r.path, &target)) && source.st_dev == target.st_dev &&
             source.st_ino == target.st_ino))) {
            fprintf(stderr, "cp: pending retry0; use cp --inspect %s, --resume %s or --abort %s first\n",
                    de->d_name, de->d_name, de->d_name);
            error = EBUSY;
            break;
        }
    }
    return closedir(d) && !error ? errno : error;
}
