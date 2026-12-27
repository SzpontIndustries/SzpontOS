/* (C) Copyright by Szpont Industries. All rights reserved. */
#ifndef RENAME_BATCH_H
#define RENAME_BATCH_H

/* Slots are directory identity + basename, not just path strings. The first
 * count slots are also the original owners (indices into batch.pair). */
struct slot {
    const char *path;
    file_version_t parent;
};
struct move { unsigned from, to, owner; };
static struct {
    unsigned slots, steps, cycles, target[BATCH_LIMIT];
    struct slot slot[2 * BATCH_LIMIT];
    struct move step[2 * BATCH_LIMIT];
    char temporary[BATCH_LIMIT / 2][PATH_MAX];
} plan;

static int parent_version(const char *path, file_version_t *v, int sync) {
    int fd = open_parent(path);
    if (fd < 0) return -1;
    int rc = RETRY(fversion(fd, v));
    if (!rc && sync) rc = RETRY(fsync(fd));
    int error = errno;
    if (close(fd) < 0 && !rc) return -1;
    errno = error;
    return rc;
}

static int batch_read(int fd) {
    char buf[4096], name[PATH_MAX], path[PATH_MAX];
    unsigned len = 0, records = 0;
    for (;;) {
        ssize_t n = RETRY(read(fd, buf, sizeof(buf)));
        if (n < 0) return -1;
        if (!n) break;
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i]) {
                if (len == sizeof(name) - 1) { errno = ENAMETOOLONG; return -1; }
                name[len++] = buf[i];
                continue;
            }
            if (!len) { errno = EINVAL; return -1; }
            name[len] = 0;
            len = 0;
            if (absolute_name(path, name)) return -1;
            size_t size = strlen(path) + 1;
            if (records >= 2 * BATCH_LIMIT || size > sizeof(batch.names) - batch.used) {
                errno = E2BIG;
                return -1;
            }
            memcpy(batch.names + batch.used, path, size);
            batch.used += size;
            ++records;
        }
    }
    if (len || !records || records % 2) { errno = EINVAL; return -1; }
    batch.count = records / 2;
    return 0;
}

static int batch_sources(int dry) {
    const char *path = batch.names;
    for (unsigned i = 0; i < batch.count; ++i) {
        const char *new = path + strlen(path) + 1;
        struct pair_version *v = &batch.pair[i];
        if (parent_version(path, &v->srcdir, 0) || parent_version(new, &v->dstdir, 0)) return -1;
        if (v->srcdir.filesystem != v->dstdir.filesystem) { errno = EXDEV; return -1; }
        struct stat st;
        if (RETRY(lstat(path, &st)) < 0) return -1;
        /* Moving a directory could invalidate later operands or the journal.
         * Restrict batches to documents with a single, unambiguous name. */
        if (!S_ISREG(st.st_mode) || st.st_nlink != 1) { errno = EINVAL; return -1; }
        int fd = RETRY(open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
        if (fd < 0) return -1;
        int rc = RETRY(fstat(fd, &st));
        if (!rc && (!S_ISREG(st.st_mode) || st.st_nlink != 1)) { errno = EINVAL; rc = -1; }
        if (!rc) rc = RETRY(fversion(fd, &v->source));
        if (!rc && !dry) rc = RETRY(fsync(fd));
        int error = errno;
        if (close(fd) < 0 && !rc) return -1;
        if (rc) { errno = error; return -1; }
        path = new + strlen(new) + 1;
    }
    return 0;
}

static unsigned find_slot(const char *path, file_version_t parent) {
    for (unsigned i = 0; i < plan.slots; ++i)
        if (identical(plan.slot[i].parent, parent) && !strcmp(leaf(plan.slot[i].path), leaf(path)))
            return i;
    return plan.slots;
}

/* Rebuild the same sequence on load without consulting a partially moved
 * namespace. Unique destinations leave only disjoint paths and cycles. */
static int batch_schedule(struct journal *j) {
    unsigned n = batch.count;
    const char *names[2 * BATCH_LIMIT], *p = batch.names, *end = p + batch.used;
    unsigned current[BATCH_LIMIT];
    int occupied[2 * BATCH_LIMIT] = {0};
    plan.slots = plan.steps = plan.cycles = 0;
    errno = EINVAL;
    if (!n || n > BATCH_LIMIT || batch.undo > 1) return -1;
    for (unsigned i = 0; i < 2 * n; ++i) {
        const char *zero = memchr(p, 0, end - p);
        if (!zero || *p != '/' || zero - p >= PATH_MAX || !*leaf(p) || strlen(leaf(p)) > NAME_MAX ||
            !strcmp(leaf(p), ".") || !strcmp(leaf(p), "..")) return -1;
        names[i] = p;
        p = zero + 1;
    }
    if (p != end) return -1;
    for (unsigned i = 0; i < n; ++i) {
        struct pair_version v = batch.pair[i];
        if (!v.source.filesystem || v.source.filesystem != v.srcdir.filesystem ||
            v.srcdir.filesystem != v.dstdir.filesystem || identical(v.srcdir, j->dir) ||
            identical(v.dstdir, j->dir) || find_slot(names[2*i], v.srcdir) != plan.slots) return -1;
        for (unsigned k = 0; k < i; ++k)
            if (identical(v.source, batch.pair[k].source)) return -1;
        plan.slot[plan.slots++] = (struct slot){names[2*i], v.srcdir};
        current[i] = i;
        occupied[i] = 1;
    }
    for (unsigned i = 0; i < n; ++i) {
        const char *path = names[2*i+1];
        file_version_t parent = batch.pair[i].dstdir;
        unsigned t = find_slot(path, parent);
        if (t == plan.slots) plan.slot[plan.slots++] = (struct slot){path, parent};
        /* Don't silently substitute another spelling whose parent could
         * resolve differently on replay. */
        else if (strcmp(plan.slot[t].path, path) || t == i) return -1;
        for (unsigned k = 0; k < i; ++k)
            if (plan.target[k] == t) { errno = EEXIST; return -1; }
        plan.target[i] = t;
    }
    for (unsigned left = n; left;) {
        unsigned i = 0;
        while (i < n && occupied[plan.target[i]]) ++i;
        unsigned to;
        if (i < n) {
            to = plan.target[i];
            --left;
        } else {
            /* Only cycles remain. Break one edge, then drain its chain. */
            for (i = 0; i < n && current[i] == plan.target[i]; ++i) {}
            if (i == n || plan.cycles >= BATCH_LIMIT / 2 || plan.slots >= 2 * BATCH_LIMIT) return -1;
            struct slot src = plan.slot[i];
            for (unsigned k = plan.target[i]; k != i; k = plan.target[k])
                if (k >= n || !identical(src.parent, plan.slot[k].parent)) return -1;
            char *tmp = plan.temporary[plan.cycles++];
            size_t prefix = leaf(src.path) - src.path;
            memcpy(tmp, src.path, prefix);
            int size = snprintf(tmp + prefix, PATH_MAX - prefix, ".szrename-%s-%u", j->op.id, i);
            if (size < 0 || (size_t)size >= PATH_MAX - prefix) { errno = ENAMETOOLONG; return -1; }
            to = find_slot(tmp, src.parent);
            if (to != plan.slots) return -1;
            plan.slot[plan.slots++] = (struct slot){tmp, src.parent};
        }
        plan.step[plan.steps++] = (struct move){current[i], to, i};
        occupied[current[i]] = 0;
        occupied[to] = 1;
        current[i] = to;
    }
    return batch.done <= plan.steps ? 0 : -1;
}

/* Verify every occupied AND vacant slot at a single tree epoch, including
 * completed moves and the journal itself. Never infer progress from ENOENT. */
static int batch_matches(struct journal *j, unsigned done, unsigned long epoch) {
    int owner[2 * BATCH_LIMIT];
    for (unsigned i = 0; i < plan.slots; ++i) owner[i] = i < batch.count ? (int)i : -1;
    for (unsigned i = 0; i < done; ++i) {
        struct move m = plan.step[i];
        owner[m.from] = -1;
        owner[m.to] = m.owner;
    }
    file_version_t v;
    char record[PATH_MAX];
    if (j->record.filesystem && (record_path(j, record, "") || RETRY(szpont_lversion(record, &v)) ||
                                 !unchanged(j->record, v))) return 0;
    for (unsigned i = 0; i < plan.slots; ++i) {
        struct slot s = plan.slot[i];
        if (parent_version(s.path, &v, 0) || !identical(s.parent, v)) return 0;
        int rc = RETRY(szpont_lversion(s.path, &v));
        if (owner[i] < 0 ? (!rc || errno != ENOENT) : (rc || !unchanged(v, batch.pair[owner[i]].source)))
            return 0;
    }
    return epoch == szpont_tree_epoch();
}

/* At most one move can separate the durable checkpoint from the namespace. */
static int batch_position(struct journal *j, unsigned *position) {
    unsigned long epoch = szpont_tree_epoch();
    *position = batch.done;
    if (batch_matches(j, *position, epoch)) return 0;
    if (batch.undo ? !batch.done : batch.done == plan.steps) return -1;
    *position = batch.undo ? batch.done - 1 : batch.done + 1;
    return batch_matches(j, *position, epoch) ? 0 : -1;
}

static void batch_list(struct journal *j) {
    unsigned pos;
    int conflict = batch_position(j, &pos);
    printf("%s\tbatch\t%s\t%u/%u steps\t%u pairs\n", j->op.id,
           conflict ? "conflict" : batch.undo ? "rolling-back" : "forward",
           conflict ? batch.done : pos, plan.steps, batch.count);
    for (unsigned i = 0; i < batch.count; ++i)
        printf("\t%s -> %s\n", plan.slot[i].path, plan.slot[plan.target[i]].path);
    for (unsigned i = 0; i < plan.cycles; ++i)
        printf("\ttemporary: %s\n", plan.temporary[i]);
}

static int batch_checkpoint(struct journal *j) {
    if (journal_write(j, offsetof(struct batch_data, names) + batch.used, j->record.filesystem != 0))
        return -1;
    return RETRY(fsync(j->fd));
}

static int batch_sync(struct move m) {
    struct slot from = plan.slot[m.from], to = plan.slot[m.to];
    file_version_t v;
    if (parent_version(to.path, &v, 1) || !identical(v, to.parent)) return -1;
    if (!identical(from.parent, to.parent) &&
        (parent_version(from.path, &v, 1) || !identical(v, from.parent))) return -1;
    return 0;
}

static int batch_run(struct journal *j, int aborting) {
    unsigned pos;
    if (RETRY(fsync(j->fd)) < 0) goto failure;
    if (batch_position(j, &pos)) goto conflict;
    if (pos != batch.done) {
        /* Crash after publication: finish the barriers, not the rename. */
        if (batch_sync(plan.step[batch.undo ? pos : batch.done])) goto failure;
        batch.done = pos;
        if (batch_checkpoint(j)) goto failure;
    }
    if (aborting && !batch.undo) {
        batch.undo = 1;
        if (batch_checkpoint(j)) goto failure;
    }
    while (batch.undo ? batch.done > 0 : batch.done < plan.steps) {
        struct move m = plan.step[batch.undo ? batch.done - 1 : batch.done];
        struct slot a = plan.slot[batch.undo ? m.to : m.from];
        struct slot b = plan.slot[batch.undo ? m.from : m.to];
        unsigned long epoch = szpont_tree_epoch();
        file_version_t parent;
        if (!batch_matches(j, batch.done, epoch) || parent_version(b.path, &parent, 0) ||
            !identical(parent, b.parent)) goto conflict;
        file_version_t *source = &batch.pair[m.owner].source;
        int rc = identical(a.parent, b.parent)
            ? szpont_publish_sibling(a.path, b.path, source, NULL, &parent, epoch)
            : szpont_publish_tree(a.path, b.path, source, &parent, epoch);
        if (rc < 0 || batch_sync(m)) goto failure;
        batch.done = batch.undo ? batch.done - 1 : batch.done + 1;
        if (batch_checkpoint(j)) goto failure;
    }
    if (!batch_matches(j, batch.done, szpont_tree_epoch())) goto conflict;
    if (journal_remove(j)) goto failure;
    return 0;
conflict:
    fprintf(stderr, "rename: batch conflict; check original, target and temporary names\n");
    goto pending;
failure:
    perror("rename: batch publication or sync");
pending:
    fprintf(stderr, "rename: pending %s; use --list-pending, --resume ID or --abort ID\n", j->op.id);
    return 1;
}

static int batch_start(const char *file, int dry) {
    struct journal j = {.fd = -1};
    int fd = !strcmp(file, "-") ? STDIN_FILENO : RETRY(open(file, O_RDONLY));
    if (fd < 0) { perror("rename: open pairs"); return 1; }
    int rc = batch_read(fd);
    if (fd != STDIN_FILENO && close(fd) < 0) rc = -1;
    if (rc) { perror("rename: expected OLD NUL NEW NUL pairs"); return 1; }
    if (journal_open(&j, 0) && errno != ENOENT) {
        perror("rename: open recovery journal");
        return 1;
    }
    rc = 1;
    unsigned long epoch = szpont_tree_epoch();
    if (random_id(j.op.id) || batch_sources(dry) || batch_schedule(&j))
        perror("rename: invalid batch (expected unique regular files and destinations)");
    else if (!batch_matches(&j, 0, epoch))
        fprintf(stderr, "rename: batch conflict or occupied destination\n");
    else if (dry) {
        for (unsigned i = 0; i < plan.steps; ++i) {
            struct move m = plan.step[i];
            printf("%s -> %s\n", plan.slot[m.from].path, plan.slot[m.to].path);
        }
        rc = fflush(stdout) < 0 || ferror(stdout);
    } else if (j.fd < 0 && journal_open(&j, 1)) perror("rename: create recovery journal");
    else if (batch_schedule(&j) || !batch_matches(&j, 0, szpont_tree_epoch()))
        fprintf(stderr, "rename: batch conflict before logging\n");
    else if (batch_checkpoint(&j)) perror("rename: persist batch plan");
    else rc = batch_run(&j, 0);
    if (j.fd >= 0 && close(j.fd) < 0) { perror("rename: close journal"); return 1; }
    return rc;
}
#endif
