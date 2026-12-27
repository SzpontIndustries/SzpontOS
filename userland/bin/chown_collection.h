/* Private two-phase traversal for chown. Directory descriptors live only for
 * a descent; retain the entry and target identities for every spelling. */
enum { MAX_ITEMS = 16384, MAX_DEPTH = 64, BUCKETS = 4096 };

typedef struct plan_item {
    Object obj;
    struct plan_item *parent, *bucket_next, *alias, *next;
    dev_t parent_dev;
    ino_t parent_ino;
    unsigned depth;
    bool queued;
    char path[];
} PlanItem;

static PlanItem *buckets[BUCKETS], *head, *tail;
static unsigned visits, duplicates, remaining;

static void visit(int parent, const char *name, const char *path, ino_t ino,
                  const Ancestor *chain, bool require_dir);

static bool reserve_visit(const char *path, const Ancestor *chain) {
    if (++visits > MAX_ITEMS || (chain && chain->item->depth >= MAX_DEPTH)) {
        fprintf(stderr, "chown: %s: collection size or depth limit exceeded\n", display(path));
        ++status;
    } else if (strlen(path) >= PATH_CAP) report(path, ENAMETOOLONG);
    else return true;
    return false;
}

static PlanItem *remember(const Object *obj, const Ancestor *chain) {
    const struct stat *st = &obj->expected;
    size_t slot = ((uint64_t)st->st_dev * 31 + st->st_ino) % BUCKETS;
    PlanItem *first = buckets[slot];
    while (first && (first->obj.expected.st_dev != st->st_dev ||
                     first->obj.expected.st_ino != st->st_ino)) first = first->bucket_next;
    if (first && !first->queued) {
        report(obj->path, ELOOP);
        return NULL;
    }
    struct stat dir;
    if (fstat(obj->parent, &dir) < 0) {
        report(obj->path, errno);
        return NULL;
    }
    PlanItem *item = calloc(1, sizeof(*item) + strlen(obj->path) + 1);
    if (!item) { report(obj->path, ENOMEM); return NULL; }
    strcpy(item->path, obj->path);
    item->obj = *obj;
    item->obj.parent = -1;
    item->obj.path = item->path;
    item->obj.name = item->path + strlen(item->path) - strlen(obj->name);
    item->parent_dev = dir.st_dev;
    item->parent_ino = dir.st_ino;
    item->parent = chain ? chain->item : NULL;
    item->depth = chain ? chain->item->depth + 1 : 1;
    if (first) {
        item->alias = first->alias;
        first->alias = item;
        ++duplicates;
        skipped(item->path, st, !strcmp(first->path, item->path) ? "duplicate path" : "same inode");
        return NULL;
    }
    item->bucket_next = buckets[slot];
    buckets[slot] = item;
    return item;
}

static void enqueue(PlanItem *item) {
    item->queued = true;
    if (tail) tail->next = item;
    else head = item;
    tail = item;
}

static int root_parent(const char *path, const char *name) {
    char dir[PATH_CAP];
    size_t n = name - path;
    memcpy(dir, path, n);
    dir[n] = 0;
    int fd = open(n ? dir : (*path == '/' ? "/" : "."), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) report(path, errno);
    return fd;
}

static void plan_root(const char *input) {
    char path[PATH_CAP];
    size_t n = strlen(input);
    if (!n || n >= sizeof(path)) { report(input, n ? ENAMETOOLONG : ENOENT); return; }
    strcpy(path, input);
    bool require_dir = path[n - 1] == '/';
    while (n > 1 && path[n - 1] == '/') path[--n] = 0;
    const char *slash = strrchr(path, '/');
    const char *name = slash && slash[1] ? slash + 1 : path;
    int fd = root_parent(path, name);
    if (fd < 0) return;
    visit(fd, name, path, 0, NULL, require_dir);
    if (close(fd) < 0) report(path, errno);
}

static void read_manifest(void) {
    bool stream = !strcmp(files0, "-");
    int fd = stream ? STDIN_FILENO : open(files0, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { report(files0, errno); return; }
    char buf[4096], path[PATH_CAP];
    size_t len = 0;
    unsigned record = 1;
    const char *problem = NULL;
    while (!status && !problem) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { report(files0, errno); break; }
        if (!n) {
            if (len) problem = "missing terminating NUL";
            break;
        }
        for (ssize_t i = 0; i < n && !status; ++i) {
            if (buf[i]) {
                if (len == sizeof(path) - 1) { problem = "path too long"; break; }
                path[len++] = buf[i];
            } else {
                if (!len) { problem = "empty path"; break; }
                path[len] = 0;
                plan_root(path);
                ++record;
                len = 0;
            }
        }
    }
    if (problem) {
        fprintf(stderr, "chown: %s: record %u: %s\n", display(files0), record, problem);
        ++status;
    }
    if (!stream && close(fd) < 0) report(files0, errno);
}

/* Reopen from the root, checking even followed directory links. Only the
 * final parent descriptor is needed by the caller for the *at operations. */
static int reopen_parent(const PlanItem *item) {
    int fd;
    struct stat st;
    if (item->parent) {
        Object dir = item->parent->obj;
        dir.parent = reopen_parent(item->parent);
        if (dir.parent < 0) return -1;
        fd = verify(&dir, &st) ? open_object(&dir) : -1;
        close(dir.parent);
    } else fd = root_parent(item->path, item->obj.name);
    if (fd < 0) return -1;
    if (fstat(fd, &st) < 0) report(item->path, errno);
    else if (st.st_dev == item->parent_dev && st.st_ino == item->parent_ino) return fd;
    else {
        fprintf(stderr, "chown: %s: parent directory changed\n", display(item->path));
        ++status;
    }
    close(fd);
    return -1;
}

static void execute_item(const PlanItem *item) {
    struct stat st;
    for (const PlanItem *p = item->alias; p; p = p->alias) {
        Object alias = p->obj;
        alias.parent = reopen_parent(p);
        if (alias.parent < 0) return;
        bool valid = verify(&alias, &st);
        close(alias.parent);
        if (!valid) return;
    }
    Object obj = item->obj;
    obj.parent = reopen_parent(item);
    if (obj.parent < 0) return;
    if (verify(&obj, &st)) {
        if (!matches(&obj.expected) || !matches(&st)) {
            ++filtered;
            skipped(obj.path, &st, "--from mismatch");
        } else if (!dry_run && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) {
            int fd = open_object(&obj);
            if (fd >= 0) {
                apply(&obj, fd);
                if (close(fd) < 0) report(item->path, errno);
            }
        } else apply(&obj, -1);
    }
    if (close(obj.parent) < 0) report(item->path, errno);
}

static bool write_retry(int fd, const char *path) {
    size_t left = strlen(path) + 1;
    while (left) {
        ssize_t n = write(fd, path, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { report(retry0, n ? errno : EIO); return false; }
        path += n;
        left -= n;
    }
    return true;
}

static void run_plan(int count, char **paths, const Object *reference) {
    if (files0) read_manifest();
    else for (int i = 0; i < count && !status; ++i) plan_root(paths[i]);
    struct stat st;
    if (!status && reference && verify(reference, &st) &&
        (st.st_uid != target.uid || st.st_gid != target.gid)) {
        fprintf(stderr, "chown: reference ownership changed during planning\n");
        ++status;
    }
    int retry = -1;
    if (!status && retry0) {
        retry = open(retry0, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (retry < 0) report(retry0, errno);
    }
    if (status) fprintf(stderr, "chown: planning failed; nothing changed\n");
    else {
        bool writable = retry >= 0;
        /* Leaves across all roots first; recursive directories in postorder. */
        for (int dirs = 0; dirs <= 1; ++dirs) {
            for (PlanItem *p = head; p; p = p->next) {
                if (S_ISDIR(p->obj.expected.st_mode) != (dirs != 0)) continue;
                unsigned before = changed + unchanged + filtered;
                execute_item(p);
                if (before == changed + unchanged + filtered) {
                    ++remaining;
                    if (writable) writable = write_retry(retry, p->path);
                }
            }
        }
        if (retry >= 0 && close(retry) < 0) {
            report(retry0, errno);
            writable = false;
        }
        if (retry >= 0 && !writable) fprintf(stderr, "chown: retry list incomplete\n");
        printf("chown: %s=%u unchanged=%u skipped=%u duplicates=%u remaining=%u errors=%u\n",
               dry_run ? "would change" : "changed", changed, unchanged, filtered, duplicates, remaining, status);
    }
    for (unsigned i = 0; i < BUCKETS; ++i) {
        while (buckets[i]) {
            PlanItem *p = buckets[i];
            buckets[i] = p->bucket_next;
            while (p) {
                PlanItem *next = p->alias;
                free(p);
                p = next;
            }
        }
    }
}
