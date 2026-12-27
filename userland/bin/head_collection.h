/* Keep the original bytes for lookup. Only the label is terminal text. */
static const char *safe_name(const char *path) {
    static char label[4 * PATH_MAX + 4];
    static const char hex[] = "0123456789abcdef";
    struct decoder text = {.encoding = UTF8};
    text.end = strnlen(path, sizeof(text.data));
    memcpy(text.data, path, text.end);
    char *out = label;
    while (text.pos < text.end) {
        unsigned c;
        int width = decode_scalar(&text, &c);
        if (width > 0 && c >= 32 && !(c >= 127 && c <= 159) && c != '\\' &&
            !(c >= 0x2028 && c <= 0x202e) && !(c >= 0x2066 && c <= 0x2069)) {
            memcpy(out, path + text.pos, width);
            out += width;
            text.pos += width;
            continue;
        }
        unsigned b = text.data[text.pos++];
        *out++ = '\\';
        if (b == '\n') *out++ = 'n';
        else if (b == '\r') *out++ = 'r';
        else if (b == '\t') *out++ = 't';
        else if (b == '\\') *out++ = '\\';
        else {
            *out++ = 'x';
            *out++ = hex[b >> 4];
            *out++ = hex[b & 15];
        }
    }
    strcpy(out, path[text.end] ? "..." : "");
    return label;
}

static int open_retry(int dir, const char *path, int flags) {
    int fd;
    do fd = openat(dir, path, O_RDONLY | flags, 0); while (fd < 0 && errno == EINTR);
    return fd;
}

static bool same_file(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

/* Native VFS path and component capacities, including the terminator. */
enum { DOCUMENT_PATH = 256, DOCUMENT_PART = 128 };

static const char *validate_path(const char *path, bool confined) {
    if (confined && *path == '/') return "absolute path under --base";
    for (;;) {
        const char *slash = strchr(path, '/');
        size_t n = slash ? (size_t)(slash - path) : strlen(path);
        if (n >= DOCUMENT_PART) return "path component too long";
        if (confined && n == 2 && !memcmp(path, "..", 2)) return "parent path under --base";
        if (!slash) {
            if (confined && (!n || !strcmp(path, "."))) return "expected a relative document path";
            return NULL;
        }
        path = slash + 1;
    }
}

/* O_NOFOLLOW protects only the final component. Walk from the pinned base
 * both during preflight and on actual use, retaining just one parent fd. */
static int beneath(int root, const char *path, bool check_only) {
    char scratch[DOCUMENT_PATH];
    strcpy(scratch, path);
    int parent = root, result = -1;
    for (char *part = scratch;;) {
        char *slash = strchr(part, '/');
        if (slash) *slash = 0;
        if (*part && strcmp(part, ".")) {
            struct stat st;
            int rc;
            do rc = fstatat(parent, part, &st, AT_SYMLINK_NOFOLLOW); while (rc && errno == EINTR);
            if (rc) break;
            if (S_ISLNK(st.st_mode)) { errno = ELOOP; break; }
            if (!slash && check_only) { result = 0; break; }
            if (!slash && !S_ISREG(st.st_mode)) { errno = EINVAL; break; }
            int fd = open_retry(parent, part, O_NOFOLLOW | O_NONBLOCK | O_NOCTTY |
                               (slash ? O_DIRECTORY : 0));
            if (fd < 0) break;
            if (!slash) { result = fd; break; }
            if (parent != root) close(parent);
            parent = fd;
        }
        if (!slash) { errno = EINVAL; break; }
        part = slash + 1;
    }
    int saved = errno;
    if (parent != root) close(parent);
    errno = saved;
    return result;
}

static int open_document(int root, const char *path, const struct stat *output) {
    struct stat st;
    if (root < 0) {
        if (stat(path, &st)) return -1;
        if (!S_ISREG(st.st_mode)) {
            errno = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
            return -1;
        }
    }
    int fd = root >= 0 ? beneath(root, path, false)
                       : open_retry(AT_FDCWD, path, O_NONBLOCK | O_NOCTTY);
    if (fd < 0) return -1;
    int error = fstat(fd, &st) ? errno : 0;
    if (!error && !S_ISREG(st.st_mode)) error = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
    if (!error && S_ISREG(output->st_mode) && same_file(&st, output)) error = EINVAL;
    if (!error) return fd;
    close(fd);
    errno = error;
    return -1;
}

struct list_stamp {
    struct stat st;
#ifdef SYS_fversion
    file_version_t version;
#endif
};

static int list_stamp(int fd, struct list_stamp *stamp) {
    int rc;
    do rc = fstat(fd, &stamp->st); while (rc && errno == EINTR);
#ifdef SYS_fversion
    if (!rc && S_ISREG(stamp->st.st_mode)) {
        do rc = fversion(fd, &stamp->version); while (rc && errno == EINTR);
        if (rc && errno == EOPNOTSUPP) {
            stamp->version = (file_version_t){0};
            return 0;
        }
    }
#endif
    return rc;
}

static bool unchanged(int fd, const char *source, const struct list_stamp *before) {
    struct list_stamp after;
    struct stat named;
    if (list_stamp(fd, &after) || !same_file(&before->st, &after.st) ||
        before->st.st_size != after.st.st_size || before->st.st_mtime != after.st.st_mtime ||
        before->st.st_mtim.tv_nsec != after.st.st_mtim.tv_nsec ||
        before->st.st_ctime != after.st.st_ctime ||
        before->st.st_ctim.tv_nsec != after.st.st_ctim.tv_nsec) return false;
#ifdef SYS_fversion
    if (memcmp(&before->version, &after.version, sizeof(after.version))) return false;
#endif
    return !strcmp(source, "-") || (!stat(source, &named) && same_file(&named, &after.st));
}

static char *read_manifest(const char *source, int root, const struct stat *output, int *total) {
    enum { MAX_BYTES = 1024 * 1024, MAX_FILES = 4096 };
    bool stream = !strcmp(source, "-");
    int fd = stream ? STDIN_FILENO : open_retry(AT_FDCWD, source, O_NOCTTY);
    struct list_stamp before;
    const char *error = NULL;
    if (fd < 0 || list_stamp(fd, &before)) error = strerror(errno);
    else if (S_ISDIR(before.st.st_mode)) error = "expected a file list";
    else if (S_ISREG(output->st_mode) && same_file(&before.st, output)) error = "list is output file";
    char *paths = error ? NULL : malloc(MAX_BYTES + 1);
    if (!error && !paths) error = "out of memory";
    size_t used = 0, start = 0;
    *total = 0;
    while (!error) {
        size_t room = MAX_BYTES + 1 - used;
        ssize_t n = read_block(fd, paths + used, room < 8192 ? room : 8192);
        if (n <= 0) {
            if (n < 0) error = strerror(errno);
            else if (used != start) error = "missing terminating NUL";
            break;
        }
        size_t end = used + n;
        if (end > MAX_BYTES) error = "manifest exceeds 1 MiB";
        for (; !error && used < end; ++used) {
            if (*total == MAX_FILES) error = "too many files";
            else if (paths[used]) {
                if (used - start >= DOCUMENT_PATH - 1) error = "path too long";
            } else if (used == start) error = "empty file name";
            else {
                error = validate_path(paths + start, root >= 0);
                if (!error) {
                    ++*total;
                    start = used + 1;
                }
            }
        }
    }
    int record = *total + 1;
    if (!error && root >= 0) {
        const char *path = paths;
        for (record = 1; record <= *total; ++record, path += strlen(path) + 1) {
            /* Missing or unreadable documents are individual input errors. */
            if (beneath(root, path, true) < 0 && errno != ENOENT && errno != EACCES && errno != ENOTDIR) {
                error = errno == ELOOP ? "symlink under --base" : strerror(errno);
                break;
            }
        }
    }
    if (!error && S_ISREG(before.st.st_mode) && !unchanged(fd, source, &before))
        error = "file list changed during validation";
    if (!stream && fd >= 0 && close(fd) && !error) error = strerror(errno);
    if (!error) return paths;
    fprintf(stderr, "head: %s: record %d: %s\n", safe_name(source), record, error);
    free(paths);
    return NULL;
}
