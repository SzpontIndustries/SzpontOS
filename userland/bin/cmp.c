#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct input {
    const char *name;
    int fd;
    uint64_t skip;
    size_t pos, end;
    int read_error;
    unsigned char data[16384];
};

static bool silent, list;

static int usage(void) {
    fprintf(stderr, "Usage: cmp [-s | -l] [-n COUNT] [-i SKIP1[:SKIP2]] [--] FILE1 [FILE2 [SKIP1 [SKIP2]]]\n"
                    "       cmp --files0-from=FILE [--retry0] [--] SOURCE_DIR DEST_DIR\n"
                    "  FILE contains NUL-terminated relative document paths (- reads stdin).\n"
                    "  --retry0  write only different or missing copies as NUL paths to stdout\n"
                    "            for cp --parents --files0-from=- from SOURCE_DIR; report on stderr.\n"
                    "  Exit: 0 identical, 1 copies need transfer, 2 verification incomplete.\n");
    return 2;
}

static bool number(const char *s, uint64_t *out, const char **rest) {
    uint64_t value = 0;
    if (*s < '0' || *s > '9') return false;
    while (*s >= '0' && *s <= '9') {
        unsigned digit = *s++ - '0';
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    *out = value;
    if (rest) *rest = s;
    return rest || !*s;
}

static int failure(const char *name) {
    if (!silent) fprintf(stderr, "cmp: %s: %s\n", name, strerror(errno));
    return 2;
}

static bool write_all(int fd, const char *s, size_t size) {
    while (size) {
        ssize_t n = write(fd, s, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (!n) errno = EIO;
            return false;
        }
        size -= n;
        s += n;
    }
    return true;
}

static bool text(int fd, const char *s) {
    return write_all(fd, s, strlen(s));
}

static int difference(struct input *a, struct input *b, uint64_t byte, uint64_t line) {
    char msg[96];
    snprintf(msg, sizeof(msg), " differ: byte %lu, line %lu\n", (unsigned long)byte, (unsigned long)line);
    if (!text(STDOUT_FILENO, a->name) || !text(STDOUT_FILENO, " ") ||
        !text(STDOUT_FILENO, b->name) || !text(STDOUT_FILENO, msg))
        return failure("standard output");
    return 1;
}

static int shorter(struct input *in, uint64_t count) {
    if (silent) return 1;
    char msg[64];
    snprintf(msg, sizeof(msg), " after byte %lu\n", (unsigned long)count);
    if (!text(STDERR_FILENO, "cmp: EOF on ") || !text(STDERR_FILENO, in->name) ||
        !text(STDERR_FILENO, msg)) return 2;
    return 1;
}

/* Keep the unconsumed tail when the other input returns a shorter block. */
static bool refill(struct input *in, uint64_t limit) {
    if (in->pos < in->end) return true;
    size_t want = limit < sizeof(in->data) ? limit : sizeof(in->data);
    ssize_t n;
    do {
        n = read(in->fd, in->data, want);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        in->read_error = errno;
        return false;
    }
    in->pos = 0;
    in->end = n;
    return true;
}

static bool skip_prefix(struct input *in) {
    uint64_t left = in->skip;
    if (!left) return true;

    /* SzpontOS can accept SEEK_CUR even on a pipe without consuming data. */
    struct stat st;
    if (fstat(in->fd, &st) == 0 && S_ISREG(st.st_mode)) {
        off_t pos;
        do {
            pos = lseek(in->fd, 0, SEEK_CUR);
        } while (pos < 0 && errno == EINTR);
        if (pos >= 0) {
            if (left > (uint64_t)(INT64_MAX - pos)) left = INT64_MAX - pos;
            do {
                pos = lseek(in->fd, (off_t)left, SEEK_CUR);
            } while (pos < 0 && errno == EINTR);
            if (pos >= 0) return true;
            left = in->skip;
        }
    }
    while (left) {
        if (!refill(in, left)) return false;
        if (!in->end) break;
        left -= in->end;
        in->pos = in->end;
    }
    return true;
}

static int compare(struct input *a, struct input *b, uint64_t limit) {
    if (!limit) return 0;
    if (!skip_prefix(a)) return failure(a->name);
    if (!skip_prefix(b)) return failure(b->name);

    uint64_t done = 0, line = 1;
    int status = 0;
    while (done < limit) {
        if (!refill(a, limit - done)) return failure(a->name);
        if (!refill(b, limit - done)) return failure(b->name);
        size_t na = a->end - a->pos, nb = b->end - b->pos;
        if (!na || !nb) return na == nb ? status : shorter(na ? b : a, done);

        size_t n = na < nb ? na : nb;
        const unsigned char *x = a->data + a->pos, *y = b->data + b->pos;
        if (silent) {
            if (memcmp(x, y, n)) return 1;
        } else if (list) {
            char out[8192];
            size_t used = 0;
            for (size_t i = 0; i < n; i++) {
                if (x[i] == y[i]) continue;
                status = 1;
                /* 20 decimal digits, two octal bytes, separators and NUL. */
                if (sizeof(out) - used < 32) {
                    if (!write_all(STDOUT_FILENO, out, used)) return failure("standard output");
                    used = 0;
                }
                used += snprintf(out + used, sizeof(out) - used, "%lu %3o %3o\n",
                                 (unsigned long)(done + i + 1), (unsigned)x[i], (unsigned)y[i]);
            }
            if (!write_all(STDOUT_FILENO, out, used)) return failure("standard output");
        } else {
            for (size_t i = 0; i < n; i++) {
                if (x[i] != y[i]) return difference(a, b, done + i + 1, line);
                if (x[i] == '\n') line++;
            }
        }
        a->pos += n;
        b->pos += n;
        done += n;
    }
    return status;
}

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

int main(int argc, char **argv) {
    static struct input inputs[2] = {{.fd = -1}, {.fd = -1}};
    uint64_t limit = UINT64_MAX;
    bool have_skip = false, have_limit = false, retry0 = false;
    const char *manifest = NULL;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        const char *p = argv[i++] + 1;
        if (!strcmp(p, "-")) break;
        if (!strcmp(p, "-retry0")) {
            retry0 = true;
            continue;
        }
        if (!strncmp(p, "-files0-from=", 13) || !strcmp(p, "-files0-from")) {
            if (manifest || (!p[12] && i == argc)) return usage();
            manifest = p[12] ? p + 13 : argv[i++];
            if (!*manifest) return usage();
            continue;
        }
        while (*p) {
            char opt = *p++;
            if (opt == 's') silent = true;
            else if (opt == 'l') list = true;
            else if (opt == 'n' || opt == 'i') {
                if (!*p && i == argc) return usage();
                const char *arg = *p ? p : argv[i++];
                if (opt == 'n') {
                    have_limit = true;
                    if (!number(arg, &limit, NULL)) return usage();
                } else {
                    const char *rest;
                    if (!number(arg, &inputs[0].skip, &rest)) return usage();
                    inputs[1].skip = inputs[0].skip;
                    if (*rest && (*rest != ':' || !number(rest + 1, &inputs[1].skip, NULL)))
                        return usage();
                    have_skip = true;
                }
                break;
            } else return usage();
        }
    }
    int count = argc - i;
    if (manifest || retry0) {
        if (!manifest || count != 2 || silent || list || have_skip || have_limit) return usage();
        signal(SIGPIPE, SIG_IGN);
        return compare_collection(manifest, argv + i, retry0, inputs);
    }
    if ((silent && list) || count < 1 || count > (have_skip ? 2 : 4)) return usage();
    inputs[0].name = argv[i];
    inputs[1].name = count > 1 ? argv[i + 1] : "-";
    for (int j = 2; j < count; j++)
        if (!number(argv[i + j], &inputs[j - 2].skip, NULL)) return usage();

    signal(SIGPIPE, SIG_IGN);
    /* Validate stdin before open() can reuse a closed descriptor zero. */
    bool stdin_a = !strcmp(inputs[0].name, "-"), stdin_b = !strcmp(inputs[1].name, "-");
    if (stdin_a || stdin_b) {
        while (fcntl(STDIN_FILENO, F_GETFD, 0UL) < 0)
            if (errno != EINTR) return failure("-");
        if (stdin_a && stdin_b) return inputs[0].skip == inputs[1].skip ? 0 : usage();
    }
    int status = 0;
    for (int j = 0; j < 2; j++) {
        struct input *in = &inputs[j];
        if (!strcmp(in->name, "-")) {
            in->fd = STDIN_FILENO;
            continue;
        }
        do {
            in->fd = open(in->name, O_RDONLY);
        } while (in->fd < 0 && errno == EINTR);
        if (in->fd < 0) {
            status = failure(in->name);
            break;
        }
    }
    if (!status) status = compare(&inputs[0], &inputs[1], limit);
    for (int j = 0; j < 2; j++) {
        struct input *in = &inputs[j];
        if (in->fd >= 0 && strcmp(in->name, "-") && close(in->fd) < 0)
            status = failure(in->name);
    }
    return status;
}
