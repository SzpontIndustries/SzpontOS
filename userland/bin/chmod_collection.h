/* Private collection planner for chmod.c. Only directory enumeration holds
 * descriptors across visits. Retain every alias, but schedule each inode once. */
enum {
    LIST_RECORDS = 4096, LIST_BYTES = 256 * 1024, PATH_CAP = 256,
    PLAN_VISITS = 16384, PLAN_DEPTH = 64, BUCKETS = 4096
};

typedef struct plan_item {
    Object obj;
    struct plan_item *bucket_next, *alias, *next;
    bool queued;
    char path[];
} PlanItem;

static PlanItem *buckets[BUCKETS], *head, *tail, *levels[PATH_CAP];
static unsigned depth, visits;
static unsigned long unique, duplicates, unperformed;

static void visit(int parent, const char *name, const char *path, ino_t ino,
                  const Ancestor *chain, bool require_dir);

static bool reserve_visit(const char *path) {
    if (++visits > PLAN_VISITS || depth >= PLAN_DEPTH) {
        fprintf(stderr, "chmod: %s: collection visit or depth limit exceeded\n", display_name(path));
        ++errors;
    } else if (strlen(path) >= PATH_CAP) report(path, ENAMETOOLONG);
    else return true;
    return false;
}

static PlanItem *remember(const Object *obj) {
    const struct stat *st = &obj->expected;
    size_t slot = ((uint64_t)st->st_dev * 31 + st->st_ino) % BUCKETS;
    PlanItem *first = buckets[slot];
    while (first && (first->obj.expected.st_dev != st->st_dev ||
                     first->obj.expected.st_ino != st->st_ino)) first = first->bucket_next;
    if (first) {
        if (!first->queued) {
            report(obj->path, ELOOP); /* still on the active descent stack */
            return NULL;
        }
        if (!same_object(obj->path, &first->obj.expected, st)) return NULL;
    }
    PlanItem *item = calloc(1, sizeof(*item) + strlen(obj->path) + 1);
    if (!item) {
        report(obj->path, ENOMEM);
        return NULL;
    }
    strcpy(item->path, obj->path);
    item->obj = *obj;
    item->obj.parent = AT_FDCWD;
    item->obj.name = item->obj.path = item->path;
    if (first) {
        item->alias = first->alias;
        first->alias = item;
        ++duplicates;
        skip(item->path, st->st_mode, "duplicate object");
        return NULL;
    }
    item->bucket_next = buckets[slot];
    buckets[slot] = item;
    ++unique;
    return item;
}

static void enqueue(PlanItem *item) {
    item->queued = true;
    /* Even without -R, find may supply a tree in parent-first order. */
    if (!recursive && S_ISDIR(item->obj.expected.st_mode)) {
        unsigned level = 0;
        const char *p = item->path;
        while (*p) {
            while (*p == '/') ++p;
            const char *start = p;
            while (*p && *p != '/') ++p;
            if (p != start && !(p == start + 1 && *start == '.')) ++level;
        }
        item->next = levels[level];
        levels[level] = item;
        return;
    }
    if (tail) tail->next = item;
    else head = item;
    tail = item;
}

static void read_collection(void) {
    bool stream = !strcmp(files0, "-");
    int fd = stream ? STDIN_FILENO : open(files0, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        report(files0, errno);
        return;
    }
    char buf[4096], path[PATH_CAP];
    size_t len = 0, bytes = 0;
    unsigned records = 0;
    const char *problem = NULL;
    while (!problem && !errors && !conflicts) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { report(files0, errno); break; }
        if (!n) {
            if (len) problem = "missing terminating NUL";
            break;
        }
        for (ssize_t i = 0; i < n; ++i) {
            if (++bytes > LIST_BYTES) { problem = "byte limit exceeded"; break; }
            if (records == LIST_RECORDS) { problem = "record limit exceeded"; break; }
            if (buf[i]) {
                if (len == sizeof(path) - 1) { problem = "path too long"; break; }
                path[len++] = buf[i];
                continue;
            }
            if (!len) { problem = "empty path"; break; }
            bool require_dir = path[len - 1] == '/';
            while (len > 1 && path[len - 1] == '/') --len;
            path[len] = 0;
            visit(AT_FDCWD, path, path, 0, NULL, require_dir);
            if (errors || conflicts) break;
            ++records;
            len = 0;
        }
    }
    if (problem) {
        fprintf(stderr, "chmod: %s: record %u: %s\n", display_name(files0), records + 1, problem);
        ++errors;
    }
    if (!stream && close(fd) < 0) report(files0, errno);
}

static void execute_item(const PlanItem *item) {
    const Object *obj = &item->obj;
    struct stat st;
    for (const PlanItem *p = item; p; p = p->alias)
        if (!verify_name(&p->obj, &st)) return;
    mode_t mode = obj->expected.st_mode;
    if (dry_run || !matches(mode) || (mode & 07777) == evaluate(&target, mode)) {
        apply_mode(obj, -1);
        return;
    }
    int fd = open_verified(obj, &st);
    if (fd < 0) return;
    apply_mode(obj, fd);
    if (close(fd) < 0) report(obj->path, errno);
}

static void execute_queue(PlanItem *queue, bool dirs) {
    for (PlanItem *item = queue; item; item = item->next) {
        if (S_ISDIR(item->obj.expected.st_mode) != dirs) continue;
        unsigned long prior_errors = errors, prior_changed = changed;
        execute_item(item);
        if (errors != prior_errors && changed == prior_changed) ++unperformed;
    }
}

static void run_collection(const Object *reference) {
    read_collection();
    struct stat st;
    if (reference && !errors && !conflicts) verify_name(reference, &st);
    if (errors || conflicts) {
        fprintf(stderr, "chmod: collection planning failed; nothing changed\n");
        unperformed += unique;
    } else {
        /* Process leaves across all roots first, then directories in DFS
         * completion order. A child listed before its parent stays first. */
        execute_queue(head, false);
        if (recursive) execute_queue(head, true);
        else for (int i = PATH_CAP - 1; i >= 0; --i) execute_queue(levels[i], true);
    }
    for (size_t i = 0; i < BUCKETS; ++i) {
        while (buckets[i]) {
            PlanItem *item = buckets[i];
            buckets[i] = item->bucket_next;
            while (item) {
                PlanItem *next = item->alias;
                free(item);
                item = next;
            }
        }
    }
}

static void collection_summary(void) {
    printf("chmod: %s=%lu unchanged=%lu skipped=%lu duplicates=%lu conflicts=%lu "
           "unperformed=%lu errors=%lu\n", dry_run ? "dry-run: would change" : "changed",
           dry_run ? planned : changed, unchanged, skipped, duplicates, conflicts, unperformed, errors);
}
