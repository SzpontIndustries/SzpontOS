/* The insertion list is parent-first; the hash index merges repeated paths
 * without losing document leaves needed for conflict checks. */
enum { PLAN_BUCKETS = 4096, PLAN_LIMIT = 65536 };
typedef struct component {
    struct component *parent, *next, *bucket;
    unsigned long dev, ino;
    bool document, target, exists, has_dirs, anchor, created;
    char path[];
} Component;

typedef struct {
    Component *index[PLAN_BUCKETS], *first, *last, *base;
    unsigned count, records, missing, created, existing;
    int status;
} Plan;

static const char *component_name(const Component *c) {
    return strrchr(c->path, '/') + 1;
}

static Component *add_component(Plan *plan, Component *parent, const char *path, bool document) {
    unsigned hash = 0;
    for (const unsigned char *s = (const unsigned char *)path; *s; ++s) hash = hash * 31 + *s;
    Component **bucket = &plan->index[hash % PLAN_BUCKETS];
    for (Component *c = *bucket; c; c = c->bucket) {
        if (strcmp(path, c->path)) continue;
        if (c->document == document) return c;
        fprintf(stderr, "mkdir: '%s' listed as both document and directory\n", path);
        errno = ENOTDIR;
        return NULL;
    }
    if (plan->count == PLAN_LIMIT) { errno = E2BIG; return NULL; }
    Component *c = calloc(1, sizeof(*c) + strlen(path) + 1);
    if (!c) { errno = ENOMEM; return NULL; }
    strcpy(c->path, path);
    c->document = document;
    c->parent = parent;
    if (parent && !document) parent->has_dirs = true;
    c->bucket = *bucket;
    *bucket = c;
    if (plan->last) plan->last->next = c;
    else plan->first = c;
    plan->last = c;
    ++plan->count;
    return c;
}

/* A NULL parent denotes /. Only the command-line base may contain redundant
 * separators or dot components. Never normalize away a parent traversal. */
static int plan_path(Plan *plan, const char *s, bool base, bool documents) {
    Component *parent = base ? NULL : plan->base;
    char path[PATH_CAP] = "";
    if (parent) strcpy(path, parent->path);
    size_t used = strlen(path);
    if (!base && (!*s || *s == '/')) return EINVAL;
    while (*s) {
        const char *end = s;
        while (*end && *end != '/') ++end;
        size_t len = end - s;
        bool last = !*end;
        if (!len || (len == 1 && *s == '.')) {
            if (!base) return EINVAL;
        } else {
            if (len == 2 && !strncmp(s, "..", 2)) return EINVAL;
            if (len >= NAME_CAP || used + 1 + len >= PATH_CAP) return ENAMETOOLONG;
            path[used++] = '/';
            memcpy(path + used, s, len);
            used += len;
            path[used] = 0;
            bool document = documents && last;
            Component *c = add_component(plan, parent, path, document);
            if (!c) return errno;
            if (base) c->anchor = true;
            if (!base && last) {
                Component *target = document ? parent : c;
                if (target) target->target = true;
            }
            parent = c;
        }
        if (last) break;
        s = end + 1;
        if (!base && !*s) return EINVAL;
    }
    if (base) plan->base = parent;
    return 0;
}

static int read_plan(Plan *plan, const char *file, bool documents) {
    bool stream = !strcmp(file, "-");
    int fd = stream ? STDIN_FILENO : open(file, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return errno;
    char buf[4096], record[PATH_CAP];
    size_t used = 0;
    int error = 0;
    while (!error) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { error = errno; break; }
        if (!n) {
            if (used) {
                fprintf(stderr, "mkdir: missing terminating NUL\n");
                error = EINVAL;
            }
            break;
        }
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i]) {
                if (used == sizeof(record) - 1) { error = ENAMETOOLONG; break; }
                record[used++] = buf[i];
                continue;
            }
            record[used] = 0;
            error = plan_path(plan, record, false, documents);
            if (error) break;
            ++plan->records;
            used = 0;
        }
    }
    if (!stream && close(fd) && !error) error = errno;
    return error;
}

static bool same_dir(const Component *c, const struct stat *st) {
    return S_ISDIR(st->st_mode) && c->dev == st->st_dev && c->ino == st->st_ino;
}

/* Reopen one component at a time. Keep the checked parent pinned through
 * mkdirat and fsync, with a constant descriptor budget even for deep trees. */
static int open_parent(Component *parent) {
    Component *chain[PATH_CAP / 2];
    size_t depth = 0;
    for (; parent; parent = parent->parent) chain[depth++] = parent;
    int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW;
    int fd = open("/", flags);
    while (fd >= 0 && depth) {
        Component *c = chain[--depth];
        int child = openat(fd, component_name(c), flags);
        struct stat st;
        int error = child < 0 || fstat(child, &st) ? errno : 0;
        close(fd);
        if (!error && !same_dir(c, &st)) error = EAGAIN;
        if (error) {
            if (child >= 0) close(child);
            errno = error;
            return -1;
        }
        fd = child;
    }
    return fd;
}

static int check_component(Plan *plan, Component *c, int fd, bool apply) {
    const char *name = component_name(c);
    struct stat st;
    bool found = !fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW);
    if (!found && errno != ENOENT) return errno;
    if (found && S_ISLNK(st.st_mode)) return ELOOP;
    if (c->document) {
        if (found && !S_ISREG(st.st_mode)) return S_ISDIR(st.st_mode) ? EISDIR : EEXIST;
        return 0;
    }
    if (found && !S_ISDIR(st.st_mode)) return ENOTDIR;
    if (apply) {
        if (c->exists) return found && same_dir(c, &st) ? 0 : EAGAIN;
        if (found) return EEXIST;
        if (mkdirat(fd, name, c->target ? final_mode : parent_mode)) return errno;
        c->created = true;
        ++plan->created;
        if (verbose) printf("mkdir: created directory '%s'\n", c->path);
        if (sync_parents) plan->status |= sync_parent(fd, c->path);
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) return errno;
        if (!S_ISDIR(st.st_mode)) return EAGAIN;
    } else if (!found) {
        ++plan->missing;
        return 0;
    } else if (!c->anchor || c == plan->base) {
        ++plan->existing;
    }
    c->exists = true;
    c->dev = st.st_dev;
    c->ino = st.st_ino;
    return 0;
}

static int walk_plan(Plan *plan, bool apply) {
    for (Component *c = plan->first; c; c = c->next) {
        /* No document could predate its newly created parent. In particular
         * don't require read access to an explicitly mode-000 leaf. */
        if (apply && c->document && c->parent && c->parent->created) continue;
        int error = 0;
        if (!apply && c->parent && !c->parent->exists) {
            if (!c->document) ++plan->missing;
        } else {
            int fd = open_parent(c->parent);
            if (fd < 0) error = errno;
            else {
                error = check_component(plan, c, fd, apply);
                close(fd);
            }
        }
        mode_t mode = c->target ? final_mode : parent_mode;
        if (!error && !apply && !c->exists && c->has_dirs && (mode & 0700) != 0700) {
            fprintf(stderr, "mkdir: mode %04o would prevent traversal or creation under '%s'\n",
                    (unsigned)mode, c->path);
            return FAILED;
        }
        if (error) {
            fprintf(stderr, "mkdir: %s '%s': %s (errno %d)\n",
                    c->document ? "document conflict at" : "cannot use directory", c->path, reason(error), error);
            return FAILED;
        }
    }
    return 0;
}

static int make_collection(const char *file, const char *base, bool documents, bool preview) {
    Plan *plan = calloc(1, sizeof(*plan));
    if (!plan) return fail(base, ENOMEM);
    char absolute[PATH_CAP];
    int error = 0;
    if (*base != '/') {
        if (!getcwd(absolute, sizeof(absolute))) error = errno;
        else {
            size_t n = strlen(absolute);
            if (!strcmp(base, ".")) base = absolute;
            else if (n + (n > 1) + strlen(base) >= sizeof(absolute)) error = ENAMETOOLONG;
            else {
                if (n > 1) absolute[n++] = '/';
                strcpy(absolute + n, base);
                base = absolute;
            }
        }
    }
    if (!error) error = plan_path(plan, base, true, false);
    if (error) plan->status = fail(base, error);
    else if ((error = read_plan(plan, file, documents))) {
        fprintf(stderr, "mkdir: manifest '%s', record %u: %s; nothing changed\n",
                file, plan->records + 1, reason(error));
        plan->status = FAILED;
    } else if (plan->records && walk_plan(plan, false)) {
        fprintf(stderr, "mkdir: preflight failed; nothing changed\n");
        plan->status = FAILED;
    } else if (preview) {
        for (Component *c = plan->first; plan->records && c; c = c->next)
            if (!c->document && !c->exists) printf("mkdir: would create directory '%s'\n", c->path);
        printf("mkdir: %u to create, %u existing\n", plan->missing, plan->existing);
    } else {
        if (plan->records && walk_plan(plan, true)) plan->status |= FAILED;
        if (verbose || plan->status)
            fprintf(plan->status ? stderr : stdout, "mkdir: %u created, %u existing, %u remaining%s\n",
                    plan->created, plan->existing, plan->missing - plan->created,
                    plan->status & FAILED ? "; fix the error and rerun the manifest" : "");
    }
    int status = plan->status;
    while (plan->first) {
        Component *next = plan->first->next;
        free(plan->first);
        plan->first = next;
    }
    free(plan);
    return status;
}
