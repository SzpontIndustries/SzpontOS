/* Batch mode for cmp. Match cp's manifest limits and the native VFS bounds. */
enum { MAX_RECORDS = 4096, MAX_LIST = 256 * 1024, MAX_PATH = 256, MAX_DEPTH = 64 };
enum result { IDENTICAL, DIFFERENT, MISSING, CHANGED, UNAVAILABLE, RESULT_COUNT };
static const char *const labels[] = {"identical", "different", "missing", "changed", "unavailable"};

#define RETRY(call) ({ int rc_; do { rc_ = (call); } while (rc_ < 0 && errno == EINTR); rc_; })

static bool same_object(file_version_t a, file_version_t b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

static bool same_version(file_version_t a, file_version_t b) {
    return same_object(a, b) && a.changes == b.changes;
}

/* Validate the whole list before emitting any transfer candidates. Keep the
 * original spelling (including find's ./) separate from traversal scratch. */
static bool relative_document(const char *path) {
    if (!*path || *path == '/' || strlen(path) >= MAX_PATH) return false;
    unsigned depth = 0;
    for (;;) {
        const char *end = strchr(path, '/');
        size_t n = end ? (size_t)(end - path) : strlen(path);
        if (n >= 128 || (n == 2 && !memcmp(path, "..", 2))) return false;
        if (n && !(n == 1 && *path == '.')) {
            if (++depth > MAX_DEPTH) return false;
            if (!end) return true;
        } else if (!end) return false;
        path = end + 1;
    }
}

static int read_manifest(const char *name, char **paths) {
    static char data[MAX_LIST + 1];
    bool stream = !strcmp(name, "-");
    int fd = stream ? STDIN_FILENO : RETRY(open(name, O_RDONLY));
    if (fd < 0) { failure(name); return -1; }
    struct stat st;
    file_version_t before, after;
    int error = RETRY(fstat(fd, &st)) ? errno : 0;
    if (!error && S_ISDIR(st.st_mode)) error = EISDIR;
    bool regular = !error && S_ISREG(st.st_mode);
    if (regular && RETRY(fversion(fd, &before))) error = errno;
    size_t used = 0;
    while (!error && used < sizeof(data)) {
        ssize_t n = RETRY(read(fd, data + used, sizeof(data) - used));
        if (n < 0) error = errno;
        else if (!n) break;
        else used += n;
    }
    if (!error && regular) {
        if (RETRY(fversion(fd, &after))) error = errno;
        else if (!same_version(before, after)) error = EAGAIN;
    }
    if (!stream && close(fd) && !error) error = errno;
    if (!error && used > MAX_LIST) error = E2BIG;
    int count = 0;
    for (size_t pos = 0; !error && pos < used;) {
        char *path = data + pos;
        if (count == MAX_RECORDS) error = E2BIG;
        else if (!memchr(path, 0, used - pos) || !relative_document(path)) error = EINVAL;
        else {
            paths[count++] = path;
            pos += strlen(path) + 1;
        }
    }
    if (!error) return count;
    fprintf(stderr, "cmp: file list %s, record %d: %s\n", name, count + 1, strerror(error));
    return -1;
}

struct snapshot {
    file_version_t parts[MAX_DEPTH];
    unsigned depth;
    int fd;
};

/* Resolve one component per openat: O_NOFOLLOW on a compound path would
 * still follow intermediate links. Keep only the final descriptor open. */
static int walk(int base, const char *path, bool directory, struct snapshot *out) {
    char scratch[MAX_PATH];
    out->fd = -1;
    out->depth = 0;
    if (!*path || strlen(path) >= sizeof(scratch)) return *path ? ENAMETOOLONG : EINVAL;
    strcpy(scratch, path);
    char *part = scratch;
    int error = 0;
    while (*part) {
        while (*part == '/') ++part;
        if (!*part) break;
        char *next = part;
        while (*next && *next != '/') ++next;
        if (*next) *next++ = 0;
        if (!strcmp(part, ".")) { part = next; continue; }
        if (strlen(part) >= 128 || out->depth == MAX_DEPTH) { error = ENAMETOOLONG; break; }
        bool dir = directory || *next;
        int parent = out->fd < 0 ? base : out->fd;
        struct stat named, opened;
        if (RETRY(fstatat(parent, part, &named, AT_SYMLINK_NOFOLLOW))) { error = errno; break; }
        if (dir ? !S_ISDIR(named.st_mode) : !S_ISREG(named.st_mode)) {
            error = S_ISLNK(named.st_mode) ? ELOOP : dir ? ENOTDIR : EINVAL;
            break;
        }
        int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | (dir ? O_DIRECTORY : 0);
        int fd = RETRY(openat(parent, part, flags));
        if (fd < 0) { error = errno == ENOENT ? EAGAIN : errno; break; }
        if (out->fd >= 0 && close(out->fd)) error = errno;
        out->fd = fd;
        if (error) break;
        if (RETRY(fstat(fd, &opened)) || RETRY(fversion(fd, &out->parts[out->depth]))) {
            error = errno;
            break;
        }
        if (opened.st_dev != named.st_dev || opened.st_ino != named.st_ino ||
            opened.st_mode != named.st_mode) { error = EAGAIN; break; }
        ++out->depth;
        part = next;
    }
    if (error && out->fd >= 0) { close(out->fd); out->fd = -1; }
    return error;
}

static int open_root(const char *path, file_version_t *identity) {
    int base = RETRY(open(*path == '/' ? "/" : ".", O_RDONLY | O_DIRECTORY));
    if (base < 0) return -1;
    struct snapshot root;
    int error = walk(base, path, true, &root);
    int fd = root.fd >= 0 ? root.fd : base;
    if (fd != base && close(base) && !error) error = errno;
    if (!error && RETRY(fversion(fd, identity))) error = errno;
    if (!error) return fd;
    close(fd);
    errno = error;
    return -1;
}

struct tree {
    const char *name;
    int fd;
    file_version_t identity;
};

static enum result check_root(const struct tree *tree) {
    file_version_t now;
    int fd = open_root(tree->name, &now);
    if (fd < 0) return errno == ENOENT || errno == ELOOP || errno == ENOTDIR || errno == EAGAIN
                       ? CHANGED : UNAVAILABLE;
    if (close(fd)) return UNAVAILABLE;
    return same_object(tree->identity, now) ? IDENTICAL : CHANGED;
}

/* A missing component must still be absent at the same depth. Recheck both
 * the descriptor read by compare() and its binding beneath the pinned root. */
static enum result recheck(int base, const char *path, const struct snapshot *old) {
    struct snapshot now;
    int error = walk(base, path, false, &now);
    if (now.fd >= 0 && close(now.fd)) return UNAVAILABLE;
    if (error && error != ENOENT)
        return error == EAGAIN || error == ENOTDIR || error == ELOOP || error == EINVAL ? CHANGED : UNAVAILABLE;
    if ((old->fd < 0) != (error == ENOENT) || old->depth != now.depth) return CHANGED;
    for (unsigned i = 0; i < old->depth; ++i)
        if (!same_version(old->parts[i], now.parts[i])) return CHANGED;
    if (old->fd >= 0) {
        file_version_t current;
        if (RETRY(fversion(old->fd, &current))) return UNAVAILABLE;
        if (!same_version(old->parts[old->depth - 1], current)) return CHANGED;
    }
    return IDENTICAL;
}

static enum result verify_document(struct tree trees[2], const char *path, struct input inputs[2], int *side,
                                   int *read_error) {
    struct snapshot files[2];
    enum result result = IDENTICAL;
    *side = -1;
    for (int i = 0; i < 2; ++i) {
        files[i].fd = -1;
        enum result state = check_root(&trees[i]);
        if (state == IDENTICAL) {
            int error = walk(trees[i].fd, path, false, &files[i]);
            if (error) state = error == ENOENT ? MISSING : error == EAGAIN ? CHANGED : UNAVAILABLE;
        }
        if (state > result) { result = state; *side = i; }
    }
    if (result == IDENTICAL) {
        for (int i = 0; i < 2; ++i) {
            inputs[i].name = path;
            inputs[i].fd = files[i].fd;
            inputs[i].read_error = 0;
            inputs[i].pos = inputs[i].end = 0;
        }
        silent = true;
        int rc = compare(inputs, inputs + 1, UINT64_MAX);
        silent = false;
        if (rc == 2) {
            *side = inputs[0].read_error ? 0 : 1;
            *read_error = inputs[*side].read_error;
        } else if (rc == 1) result = DIFFERENT;
    }
    if (result <= MISSING) {
        for (int i = 0; i < 2; ++i) {
            enum result state = recheck(trees[i].fd, path, &files[i]);
            if (state == IDENTICAL) state = check_root(&trees[i]);
            if (state > result) { result = state; *side = i; }
        }
    }
    for (int i = 0; i < 2; ++i)
        if (files[i].fd >= 0 && close(files[i].fd)) { result = UNAVAILABLE; *side = i; }
    if (*read_error && result == IDENTICAL) return UNAVAILABLE;
    *read_error = 0;
    return result;
}

static bool report_document(int fd, const char *path, enum result result, int side, int read_error) {
    char escaped[4 * MAX_PATH], *out = escaped;
    const char *hex = "0123456789abcdef";
    for (; *path; ++path) {
        unsigned char c = *path;
        if (c < 32 || c == 127 || c == '\\') {
            *out++ = '\\'; *out++ = 'x'; *out++ = hex[c >> 4]; *out++ = hex[c & 15];
        } else *out++ = c;
    }
    *out++ = '\n';
    return text(fd, labels[result]) && text(fd, side < 0 ? "" : side ? " destination" : " source") &&
           (!read_error || (text(fd, ": read: ") && text(fd, strerror(read_error)))) && text(fd, "\t") &&
           write_all(fd, escaped, out - escaped);
}

static int compare_collection(const char *manifest, char **roots, bool retry0, struct input inputs[2]) {
    static char *paths[MAX_RECORDS];
    int count = read_manifest(manifest, paths);
    if (count < 0) return 2;
    struct tree trees[2];
    for (int i = 0; i < 2; ++i) {
        trees[i].name = roots[i];
        trees[i].fd = open_root(roots[i], &trees[i].identity);
        if (trees[i].fd < 0) {
            failure(roots[i]);
            if (i) close(trees[0].fd);
            return 2;
        }
    }
    int report = retry0 ? STDERR_FILENO : STDOUT_FILENO;
    int totals[RESULT_COUNT] = {0}, status = 0;
    for (int i = 0; i < count; ++i) {
        int side, read_error = 0;
        enum result result = verify_document(trees, paths[i], inputs, &side, &read_error);
        ++totals[result];
        bool transfer = result == DIFFERENT || (result == MISSING && side == 1);
        if (transfer && !status) status = 1;
        if (!transfer && result != IDENTICAL) status = 2;
        if (!report_document(report, paths[i], result, side, read_error) ||
            (retry0 && transfer && !write_all(STDOUT_FILENO, paths[i], strlen(paths[i]) + 1))) {
            status = failure("output");
            break;
        }
    }
    for (int i = 0; i < 2; ++i)
        if (close(trees[i].fd)) status = failure(roots[i]);
    char summary[160];
    snprintf(summary, sizeof(summary), "cmp: identical=%d different=%d missing=%d changed=%d unavailable=%d\n",
             totals[IDENTICAL], totals[DIFFERENT], totals[MISSING], totals[CHANGED], totals[UNAVAILABLE]);
    return text(report, summary) ? status : failure("report");
}
