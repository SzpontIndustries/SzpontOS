/* SzpontOS - bounded, line-oriented unified diff */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "diff_encoding.h"

enum { MAX_BYTES = 16 * 1024 * 1024, MAX_LINES = 500000 };
static int context = 3;
static bool brief, text_mode, ignore_all, ignore_change, ignore_trailing;
static bool recursive, new_file;
static bool decoded;
static Encoding encodings[2];

struct line {
    uint32_t start, end, hash;
};

struct document {
    const char *name;
    bool missing, input;
    int fd;
    struct stat initial;
    unsigned char *data;
    size_t size;
    struct line *lines;
    int count;
};

static struct document old, new;

static bool problem(const char *name, const char *message) {
    fprintf(stderr, "diff: %s: %s\n", name, message);
    return false;
}

static void error(const char *name, const char *message) {
    problem(name, message);
    exit(2);
}

static bool failure(const char *name) {
    return problem(name, strerror(errno));
}

static bool same_version(const struct stat *a, const struct stat *b) {
    return a->st_mode == b->st_mode && a->st_dev == b->st_dev &&
           a->st_ino == b->st_ino && a->st_size == b->st_size &&
           a->st_mtime == b->st_mtime && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
           a->st_ctime == b->st_ctime && a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

static bool open_document(struct document *doc) {
    if (doc->missing) return true;
    int fd = STDIN_FILENO;
    if (!doc->input) {
        do fd = open(doc->name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK); while (fd < 0 && errno == EINTR);
        if (fd < 0) return failure(doc->name);
    }
    doc->fd = fd;
    struct stat st;
    if (fstat(fd, &st) < 0) return failure(doc->name);
    if ((!doc->input || S_ISREG(st.st_mode)) && !same_version(&doc->initial, &st))
        return problem(doc->name, "file changed before reading");
    return true;
}

static bool load(struct document *doc) {
    size_t capacity = doc->missing ? 1 : 16384;
    doc->data = malloc(capacity);
    if (!doc->data) return problem(doc->name, "out of memory");
    if (doc->missing) return true;
    for (;;) {
        if (doc->size == capacity) {
            capacity = capacity < MAX_BYTES ? capacity * 2 : MAX_BYTES + 1;
            unsigned char *data = realloc(doc->data, capacity);
            if (!data) return problem(doc->name, "out of memory");
            doc->data = data;
        }
        size_t room = capacity - doc->size;
        ssize_t n = read(doc->fd, doc->data + doc->size, room < 65536 ? room : 65536);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return failure(doc->name);
        if (!n) return true;
        doc->size += n;
        if (doc->size > MAX_BYTES) return problem(doc->name, "input exceeds 16 MiB limit");
    }
}

/* Same-size edits can share a timestamp on filesystems with second resolution. */
static bool check_contents(struct document *doc) {
    unsigned char block[16384];
    size_t offset = 0;
    while (offset < doc->size) {
        size_t size = doc->size - offset;
        if (size > sizeof(block)) size = sizeof(block);
        ssize_t n = pread(doc->fd, block, size, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return failure(doc->name);
        if (!n || memcmp(block, doc->data + offset, n))
            return problem(doc->name, "file changed while reading");
        offset += n;
    }
    return true;
}

/* Keep descriptors open across both reads, including a potentially slow stdin.
 * Recheck the path too: an editor may have replaced the file by rename. */
static bool verify(struct document *doc) {
    if (doc->missing) {
        struct stat st;
        if (lstat(doc->name, &st) == 0) return problem(doc->name, "file appeared while reading");
        return errno == ENOENT || failure(doc->name);
    }
    bool named = !doc->input;
    if (S_ISREG(doc->initial.st_mode)) {
        struct stat st;
        if (named && doc->data && !doc->initial.st_mtim.tv_nsec && !check_contents(doc)) return false;
        if (fstat(doc->fd, &st) < 0) return failure(doc->name);
        bool changed = !same_version(&doc->initial, &st);
        if (named) {
            if (lstat(doc->name, &st) < 0) return failure(doc->name);
            changed |= !same_version(&doc->initial, &st) || (off_t)doc->size != st.st_size;
        }
        if (changed) return problem(doc->name, "file changed while reading");
    }
    return true;
}

/* Only replace the raw snapshot after verify() has checked its bytes. */
static bool decode_document(struct document *doc, Encoding enc) {
    const unsigned char *p = doc->data;
    if (enc == AUTO) {
        if (doc->size >= 2 && unit16(p, UTF16LE) == 0xfeff) enc = UTF16LE;
        else if (doc->size >= 2 && unit16(p, UTF16BE) == 0xfeff) enc = UTF16BE;
        else enc = UTF8;
    }
    /* At most three UTF-8 bytes per input byte (legacy punctuation). */
    char *out = malloc(doc->size * (enc == UTF8 ? 1 : 3) + 1);
    if (!out) return problem(doc->name, "out of memory");
    size_t used = 0;
    bool cr = false;
    for (size_t i = 0; i < doc->size;) {
        unsigned c;
        int width = decode_scalar(enc, p + i, doc->size - i, &c);
        if (width <= 0 || !c || ((enc == UTF16LE || enc == UTF16BE) &&
            ((c < 32 && c != '\t' && c != '\n' && c != '\r' && c != '\f') ||
             (c >= 127 && c < 160) || c == 0xfffe || c == 0xffff))) {
            static const char *names[] = {"auto", "UTF-8", "UTF-16LE", "UTF-16BE", "Windows-1250", "ISO-8859-2"};
            fprintf(stderr, "diff: %s: invalid %s text at byte %zu\n", doc->name, names[enc], i + 1);
            free(out);
            return false;
        }
        if ((i || c != 0xfeff) && !(cr && c == '\n'))
            used += encode_utf8(out + used, c == '\r' ? '\n' : c);
        cr = c == '\r';
        i += width;
    }
    free(doc->data);
    doc->data = (unsigned char *)out;
    doc->size = used;
    return true;
}

static bool space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f';
}

/* Normalize for comparison only. Keep the original span for output. */
static const unsigned char *content_end(const unsigned char *p, const unsigned char *end) {
    if (end[-1] == '\n') --end;
    if (ignore_trailing || ignore_change || ignore_all)
        while (end > p && space(end[-1])) --end;
    return end;
}

static int next_byte(const unsigned char **p, const unsigned char *end) {
    if (*p == end) return -1;
    if ((ignore_all || ignore_change) && space(**p)) {
        do ++*p; while (*p < end && space(**p));
        if (*p == end) return -1;
        if (!ignore_all) return ' ';
    }
    return *(*p)++;
}

static bool index_lines(struct document *doc) {
    size_t start = 0;
    int capacity = 0;
    while (start < doc->size) {
        if (doc->count == MAX_LINES) return problem(doc->name, "input exceeds 500000 lines");
        if (doc->count == capacity) {
            capacity = capacity ? capacity * 2 : 1024;
            if (capacity > MAX_LINES) capacity = MAX_LINES;
            struct line *lines = realloc(doc->lines, capacity * sizeof(*lines));
            if (!lines) return problem(doc->name, "out of memory");
            doc->lines = lines;
        }
        const unsigned char *p = doc->data + start;
        const unsigned char *end = memchr(p, '\n', doc->size - start);
        end = end ? end + 1 : doc->data + doc->size;
        const unsigned char *stop = content_end(p, end);
        uint32_t hash = 2166136261u;
        int c;
        while ((c = next_byte(&p, stop)) >= 0) hash = (hash ^ c) * 16777619u;
        doc->lines[doc->count++] = (struct line){start, end - doc->data, hash};
        start = end - doc->data;
    }
    return true;
}

static bool equal(int i, int j) {
    struct line a = old.lines[i], b = new.lines[j];
    if (a.hash != b.hash) return false;
    const unsigned char *x = old.data + a.start, *y = new.data + b.start;
    const unsigned char *xe = old.data + a.end, *ye = new.data + b.end;
    if ((xe[-1] == '\n') != (ye[-1] == '\n')) return false;
    xe = content_end(x, xe);
    ye = content_end(y, ye);
    if (!ignore_all && !ignore_change)
        return xe - x == ye - y && !memcmp(x, y, xe - x);
    for (;;) {
        int c = next_byte(&x, xe);
        if (c != next_byte(&y, ye)) return false;
        if (c < 0) return true;
    }
}

/* Linear-space Myers search. Frontiers store the furthest x reached on
 * diagonal x-y, measured from opposite corners of the current rectangle. */
static int *forward, *reverse;
static int budget;
static char *script;
static int length;

static void append(char op, int count) {
    memset(script + length, op, count);
    length += count;
}

static bool edits(int x, int n, int y, int m, int depth) {
    while (n && m && equal(x, y)) {
        script[length++] = ' ';
        ++x; ++y; --n; --m;
    }
    int tail = 0;
    while (n && m && equal(x + n - 1, y + m - 1)) {
        --n; --m; ++tail;
    }
    if (!n || !m) {
        append('-', n);
        append('+', m);
        append(' ', tail);
        return true;
    }
    if (depth >= 64) return problem(old.name, "recursion limit exceeded");
    int delta = n - m, limit = (n + m + 1) / 2;
    forward[1] = reverse[1] = 0;
    for (int d = 0; d <= limit; ++d) {
        for (int back = 0; back <= 1; ++back) {
            int *v = back ? reverse : forward;
            int *other = back ? forward : reverse;
            int radius = back ? d : d - 1;
            for (int k = -d; k <= d; k += 2) {
                if (--budget < 0) return problem(old.name, "edit search limit exceeded");
                int i = (k == -d || (k != d && v[k-1] < v[k+1])) ? v[k+1] : v[k-1] + 1;
                int j = i - k;
                while (i < n && j < m && equal(back ? x+n-1-i : x+i, back ? y+m-1-j : y+j)) {
                    ++i; ++j;
                }
                v[k] = i;
                int opposite = delta - k;
                if ((delta & 1) == back || opposite < -radius || opposite > radius ||
                    i + other[opposite] < n) continue;
                if (back) { i = n - i; j = m - j; }
                if (!edits(x, i, y, j, depth + 1) ||
                    !edits(x+i, n-i, y+j, m-j, depth + 1)) return false;
                append(' ', tail);
                return true;
            }
        }
    }
    return problem(old.name, "cannot determine edit path");
}

static unsigned char output[16384];
static size_t used;

static void flush(void) {
    size_t pos = 0;
    while (pos < used) {
        ssize_t n = write(STDOUT_FILENO, output + pos, used - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) error("standard output", strerror(errno));
        if (!n) error("standard output", "short write");
        pos += n;
    }
    used = 0;
}

static void emit(const void *data, size_t size) {
    const unsigned char *p = data;
    while (size) {
        size_t n = sizeof(output) - used;
        if (n > size) n = size;
        memcpy(output + used, p, n);
        used += n;
        if (used == sizeof(output)) flush();
        p += n;
        size -= n;
    }
}

static void put(const char *s) { emit(s, strlen(s)); }

static void range(int start, int count) {
    char buf[48];
    if (count == 1) snprintf(buf, sizeof(buf), "%d", start + 1);
    else snprintf(buf, sizeof(buf), "%d,%d", start + (count != 0), count);
    put(buf);
}

static void show_line(char op, struct document *doc, int index) {
    struct line line = doc->lines[index];
    emit(&op, 1);
    emit(doc->data + line.start, line.end - line.start);
    if (doc->data[line.end-1] != '\n') put("\n\\ No newline at end of file\n");
}

static void label(const struct document *doc) {
    const char *name = doc->missing ? "/dev/null" : doc->name;
    if (!decoded) { put(name); put("\n"); return; }
    /* Escape non-UTF-8 filenames and record delimiters. Use the optional
     * header field to distinguish logical lines from raw LF records. */
    size_t len = strlen(name);
    while (len) {
        unsigned c;
        int n = decode_scalar(UTF8, (const unsigned char *)name, len, &c);
        if (n <= 0 || c < 32 || c == 127) {
            char escape[5];
            snprintf(escape, sizeof(escape), "\\x%02X", (unsigned char)*name);
            put(escape);
            n = 1;
        } else emit(name, n);
        name += n;
        len -= n;
    }
    put("\tSzpontEdit UTF-8 logical lines\n");
}

static void unified(void) {
    put("--- "); label(&old);
    put("+++ "); label(&new);
    int pos = 0, x = 0, y = 0;
    while (pos < length) {
        int first = pos;
        while (first < length && script[first] == ' ') ++first;
        if (first == length) break;
        int skip = first - pos > context ? first - pos - context : 0;
        pos += skip; x += skip; y += skip;
        int last = first;
        for (int i = first + 1; i < length && i - last <= 2 * context + 1; ++i)
            if (script[i] != ' ') last = i;
        int end = last + 1 + context;
        if (end > length) end = length;
        int removed = 0, added = 0;
        for (int i = pos; i < end; ++i) {
            removed += script[i] != '+';
            added += script[i] != '-';
        }
        put("@@ -"); range(x, removed); put(" +"); range(y, added); put(" @@\n");
        while (pos < end) {
            if (script[pos] == ' ') {
                show_line(' ', &old, x++);
                ++y; ++pos;
            } else {
                int a = x, b = y;
                while (pos < end && script[pos] != ' ') {
                    if (script[pos++] == '-') ++x;
                    else ++y;
                }
                while (a < x) show_line('-', &old, a++);
                while (b < y) show_line('+', &new, b++);
            }
        }
    }
}

static int different(const char *kind, const char *a, const char *b) {
    put(kind); put(a); put(" and "); put(b); put(" differ\n");
    return 1;
}

static int compare(void) {
    if (decoded && (!decode_document(&old, encodings[0]) || !decode_document(&new, encodings[1]))) return 2;
    if (old.size == new.size && !memcmp(old.data, new.data, old.size)) return 0;
    bool binary = !text_mode && (memchr(old.data, 0, old.size) || memchr(new.data, 0, new.size));
    if (!binary && (!brief || ignore_change || ignore_all || ignore_trailing)) {
        if (!index_lines(&old) || !index_lines(&new)) return 2;
        int i = 0;
        while (i < old.count && i < new.count && equal(i, i)) ++i;
        if (i == old.count && i == new.count) return 0;
        if (!brief) {
            int total = old.count + new.count;
            length = 0;
            budget = 64000000;
            script = malloc(total);
            int radius = (total + 1) / 2 + 1;
            int *workspace = malloc((4 * radius + 2) * sizeof(int));
            if (!script || !workspace) {
                free(script); free(workspace);
                problem(old.name, "out of memory");
                return 2;
            }
            forward = workspace + radius;
            reverse = forward + 2 * radius + 1;
            append(' ', i);
            bool ok = edits(i, old.count - i, i, new.count - i, 0);
            free(workspace);
            if (ok) unified();
            free(script);
            return ok ? 1 : 2;
        }
    }
    return different(binary && !brief ? "Binary files " : "Files ", old.name, new.name);
}

/* Plain -q needs neither a line index nor a whole-file buffer. */
static bool read_block(struct document *doc, unsigned char *buf, size_t size) {
    while (size) {
        ssize_t n = read(doc->fd, buf, size);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return failure(doc->name);
        if (!n) return problem(doc->name, "file changed while reading");
        size -= n;
        buf += n;
    }
    return true;
}

static int quick_compare(void) {
    unsigned char a[32768], b[32768];
    old.size = old.initial.st_size;
    new.size = new.initial.st_size;
    bool differs = old.size != new.size;
    for (size_t left = old.size; !differs && left;) {
        size_t n = left < sizeof(a) ? left : sizeof(a);
        if (!read_block(&old, a, n) || !read_block(&new, b, n)) return 2;
        differs = memcmp(a, b, n) != 0;
        left -= n;
    }
    if (!verify(&old) || !verify(&new)) return 2;
    return differs ? different("Files ", old.name, new.name) : 0;
}

static bool release_document(struct document *doc) {
    free(doc->data);
    free(doc->lines);
    if (!doc->input && doc->fd >= 0 && close(doc->fd) < 0) return failure(doc->name);
    return true;
}

static int compare_files(const struct document pair[2]) {
    old = pair[0];
    new = pair[1];
    int result = 2;
    if (open_document(&old) && open_document(&new)) {
        /* Keep the full second read for coarse timestamps within the document limit. */
        if (decoded && old.input && new.input) {
            if (load(&old) && verify(&old)) {
                new.size = old.size;
                new.data = malloc(old.size + 1);
                if (!new.data) problem(new.name, "out of memory");
                else {
                    memcpy(new.data, old.data, old.size);
                    result = compare();
                }
            }
        } else if (!decoded && brief && !ignore_all && !ignore_change && !ignore_trailing && !old.input && !new.input &&
            (old.missing || S_ISREG(old.initial.st_mode)) && (new.missing || S_ISREG(new.initial.st_mode)) &&
            ((old.initial.st_mtim.tv_nsec && new.initial.st_mtim.tv_nsec) ||
             old.initial.st_size > MAX_BYTES || new.initial.st_size > MAX_BYTES)) {
            result = quick_compare();
        } else if (load(&old) && load(&new) && verify(&old) && verify(&new)) {
            result = compare();
        }
    }
    if (!release_document(&old)) result = 2;
    if (!release_document(&new)) result = 2;
    return result;
}

enum { MAX_DEPTH = 128, MAX_NAMES = 16 * 1024 * 1024 };
static size_t name_bytes;
static char paths[2][PATH_MAX];

struct entry {
    struct entry *next;
    uint64_t ino;
    char name[];
};

static void discard(struct entry *list) {
    while (list) {
        struct entry *next = list->next;
        name_bytes -= sizeof(*list) + strlen(list->name) + 1;
        free(list);
        list = next;
    }
}

/* Merge sort relinks the snapshot in place, independent of readdir order. */
static struct entry *sort_names(struct entry *list) {
    if (!list || !list->next) return list;
    struct entry *mid = list, *fast = list->next;
    while (fast && fast->next) {
        mid = mid->next;
        fast = fast->next->next;
    }
    struct entry *right = mid->next;
    mid->next = NULL;
    right = sort_names(right);
    struct entry *left = sort_names(list), **tail = &list;
    while (left && right) {
        struct entry **src = strcmp(left->name, right->name) < 0 ? &left : &right;
        *tail = *src;
        *src = (*src)->next;
        tail = &(*tail)->next;
    }
    *tail = left ? left : right;
    return list;
}

static bool stable_directory(const struct document *dir, int fd) {
    struct stat st;
    if (fd >= 0) {
        if (fstat(fd, &st) < 0) return failure(dir->name);
        if (!same_version(&dir->initial, &st)) return problem(dir->name, "directory changed while reading");
    }
    if (lstat(dir->name, &st) < 0) return failure(dir->name);
    /* A changed child must not prevent comparing its siblings. Check the full
     * version at the snapshot boundaries, only directory identity in between. */
    if (fd < 0 && S_ISDIR(st.st_mode) && st.st_dev == dir->initial.st_dev &&
        st.st_ino == dir->initial.st_ino) return true;
    return same_version(&dir->initial, &st) || problem(dir->name, "directory changed while reading");
}

static bool snapshot(struct document *dir, struct entry **list) {
    if (dir->missing) return verify(dir);
    int fd;
    do fd = open(dir->name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW); while (fd < 0 && errno == EINTR);
    if (fd < 0) return failure(dir->name);
    DIR *stream = fdopendir(fd);
    if (!stream) {
        failure(dir->name);
        close(fd);
        return false;
    }
    bool ok = stable_directory(dir, fd);
    while (ok) {
        errno = 0;
        struct dirent *de = readdir(stream);
        if (!de) {
            if (errno == EINTR) continue;
            if (errno) ok = failure(dir->name);
            break;
        }
        const char *name = de->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (!*name || strchr(name, '/')) {
            ok = problem(dir->name, "invalid directory entry");
            break;
        }
        size_t len = strlen(name) + 1, bytes = sizeof(struct entry) + len;
        if (bytes > MAX_NAMES - name_bytes) {
            ok = problem(dir->name, "directory snapshot limit exceeded");
            break;
        }
        struct entry *item = malloc(bytes);
        if (!item) {
            ok = problem(dir->name, "out of memory");
            break;
        }
        name_bytes += bytes;
        item->ino = de->d_ino;
        memcpy(item->name, name, len);
        item->next = *list;
        *list = item;
    }
    if (ok) ok = stable_directory(dir, fd);
    if (closedir(stream) < 0) ok = failure(dir->name);
    if (!ok) return false;
    *list = sort_names(*list);
    for (struct entry *p = *list; p && p->next; p = p->next)
        if (!strcmp(p->name, p->next->name)) return problem(dir->name, "duplicate directory entry");
    return true;
}

static bool recheck(struct document *dir, struct entry *before) {
    struct entry *after = NULL;
    bool ok = snapshot(dir, &after);
    if (ok) {
        struct entry *p = after;
        while (before && p && before->ino == p->ino && !strcmp(before->name, p->name)) {
            before = before->next;
            p = p->next;
        }
        if (before || p) ok = problem(dir->name, "directory changed while reading");
    }
    discard(after);
    return ok;
}

static int walk(int depth, bool missing_left, bool missing_right);

static int child(int depth, const char *name, int order) {
    if (order && !new_file) {
        put("Only in "); put(paths[order > 0]); put(": "); put(name); put("\n");
        return 1;
    }
    size_t len[2] = {strlen(paths[0]), strlen(paths[1])};
    size_t n = strlen(name);
    for (int i = 0; i < 2; ++i) {
        size_t pos = len[i] + (paths[i][len[i] - 1] != '/');
        if (pos + n >= PATH_MAX) {
            fprintf(stderr, "diff: %s/%s: path too long\n", paths[i], name);
            return 2;
        }
    }
    for (int i = 0; i < 2; ++i) {
        size_t pos = len[i];
        if (paths[i][pos - 1] != '/') paths[i][pos++] = '/';
        memcpy(paths[i] + pos, name, n + 1);
    }
    int result = walk(depth + 1, order > 0, order < 0);
    for (int i = 0; i < 2; ++i) paths[i][len[i]] = 0;
    return result;
}

static int compare_directories(struct document pair[2], int depth) {
    if (depth >= MAX_DEPTH) {
        problem(pair[pair[0].missing].name, "directory depth limit exceeded");
        return 2;
    }
    /* Close both streams before descending. Only sorted names survive recursion. */
    struct entry *lists[2] = {NULL, NULL};
    int status = 0;
    if (!snapshot(&pair[0], &lists[0]) || !snapshot(&pair[1], &lists[1])) {
        status = 2;
    } else {
        struct entry *a = lists[0], *b = lists[1];
        while (a || b) {
            /* Do not descend through a directory replaced since the snapshot. */
            if ((!pair[0].missing && !stable_directory(&pair[0], -1)) ||
                (!pair[1].missing && !stable_directory(&pair[1], -1))) {
                status = 2;
                break;
            }
            int order = !a ? 1 : !b ? -1 : strcmp(a->name, b->name);
            int result = child(depth, order <= 0 ? a->name : b->name, order);
            if (result > status) status = result;
            if (order <= 0) a = a->next;
            if (order >= 0) b = b->next;
        }
        for (int i = 0; i < 2; ++i)
            if (!recheck(&pair[i], lists[i])) status = 2;
    }
    discard(lists[0]);
    discard(lists[1]);
    return status;
}

static bool link_target(struct document *doc, char *target) {
    ssize_t n;
    do n = readlink(doc->name, target, PATH_MAX); while (n < 0 && errno == EINTR);
    if (n < 0) return failure(doc->name);
    if (n == PATH_MAX) return problem(doc->name, "symbolic link target too long");
    target[n] = 0;
    struct stat st;
    if (lstat(doc->name, &st) < 0) return failure(doc->name);
    return same_version(&doc->initial, &st) || problem(doc->name, "symbolic link changed while reading");
}

static int compare_links(struct document pair[2]) {
    char targets[2][PATH_MAX];
    for (int i = 0; i < 2; ++i) {
        if (pair[i].missing) {
            if (!verify(&pair[i])) return 2;
        } else if (!link_target(&pair[i], targets[i])) return 2;
    }
    if (pair[0].missing || pair[1].missing || strcmp(targets[0], targets[1]))
        return different("Symbolic links ", paths[0], paths[1]);
    return 0;
}

static const char *type_name(mode_t mode) {
    if (S_ISREG(mode)) return "regular file";
    if (S_ISDIR(mode)) return "directory";
    if (S_ISLNK(mode)) return "symbolic link";
    if (S_ISFIFO(mode)) return "FIFO";
    if (S_ISSOCK(mode)) return "socket";
    if (S_ISBLK(mode)) return "block device";
    if (S_ISCHR(mode)) return "character device";
    return "special file";
}

static int walk(int depth, bool missing_left, bool missing_right) {
    struct document pair[2] = {
        {.name = paths[0], .fd = -1, .missing = missing_left},
        {.name = paths[1], .fd = -1, .missing = missing_right}
    };
    for (int i = 0; i < 2; ++i) {
        struct document *doc = &pair[i];
        if (doc->missing) continue;
        doc->input = !depth && !strcmp(doc->name, "-");
        if (doc->input) {
            if (fstat(STDIN_FILENO, &doc->initial) == 0) {
                if (!S_ISDIR(doc->initial.st_mode)) continue;
                problem(doc->name, "standard input is a directory");
                return 2;
            }
        } else {
            if (lstat(doc->name, &doc->initial) == 0) continue;
            /* A listed child disappearing is a race, even under -N. */
            if (!depth && new_file && errno == ENOENT && *doc->name) {
                doc->missing = true;
                continue;
            }
        }
        failure(doc->name);
        return 2;
    }
    if (pair[0].missing && pair[1].missing) {
        problem(paths[0], "both operands are missing");
        return 2;
    }
    if (!decoded && pair[0].input && pair[1].input) return 0;
    mode_t a = pair[0].input ? S_IFREG : pair[0].initial.st_mode & S_IFMT;
    mode_t b = pair[1].input ? S_IFREG : pair[1].initial.st_mode & S_IFMT;
    if (!recursive) {
        if (S_ISDIR(a) || S_ISDIR(b)) {
            problem(paths[S_ISDIR(a) ? 0 : 1], "is a directory (use -r)");
            return 2;
        }
        /* Explicit character streams such as /dev/null remain valid operands. */
        if (S_ISCHR(a)) a = S_IFREG;
        if (S_ISCHR(b)) b = S_IFREG;
    }
    if (!pair[0].missing && !pair[1].missing && a != b) {
        put("File "); put(paths[0]); put(" is a "); put(type_name(a));
        put(" while file "); put(paths[1]); put(" is a "); put(type_name(b)); put("\n");
        return 1;
    }
    mode_t type = pair[0].missing ? b : a;
    if (S_ISDIR(type)) return compare_directories(pair, depth);
    if (S_ISLNK(type)) return compare_links(pair);
    if (S_ISREG(type)) return compare_files(pair);
    problem(paths[pair[0].missing], "cannot compare special files");
    return 2;
}

static const char usage[] =
    "Usage: diff [-urNqabwZ] [-U NUM] [--] FILE1 FILE2\n"
    "  -u, --unified[=NUM]         unified output (default: 3 context lines)\n"
    "  -U NUM                     set context lines\n"
    "  -r, --recursive            compare directory trees without following links\n"
    "  -N, --new-file             treat missing files as empty\n"
    "  -q, --brief                report only whether files differ\n"
    "  -a, --text                 treat NUL-containing files as text\n"
    "  --encoding ENC             compare logical lines, emit UTF-8 (both files)\n"
    "  --old-encoding ENC         decode FILE1 (other side defaults to auto)\n"
    "  --new-encoding ENC         decode FILE2 (other side defaults to auto)\n"
    "  ENC: auto (BOM or UTF-8), UTF-8, UTF-16LE, UTF-16BE, Windows-1250\n"
    "       (cp1250), ISO-8859-2 (latin2). CR, LF and CRLF compare alike.\n"
    "  -b, --ignore-space-change  ignore changes in whitespace amount\n"
    "  -w, --ignore-all-space     ignore whitespace except newlines\n"
    "  -Z, --ignore-trailing-space ignore whitespace at line ends\n"
    "Use - for standard input. Exit: 0 equal, 1 different, 2 error.\n";

static bool encoding_option(const char *arg, char **argv, int *index) {
    const char *names[] = {"--old-encoding", "--new-encoding", "--encoding"};
    for (int side = 0; side < 3; ++side) {
        size_t n = strlen(names[side]);
        if (strncmp(arg, names[side], n) || (arg[n] && arg[n] != '=')) continue;
        const char *value = arg[n] ? arg + n + 1 : argv[++*index];
        Encoding enc;
        if (!value || !*value) error(arg, "expected encoding name");
        if (!parse_encoding(value, &enc)) error(value, "unsupported encoding");
        if (side != 1) encodings[0] = enc;
        if (side != 0) encodings[1] = enc;
        decoded = true;
        return true;
    }
    return false;
}

static void set_context(const char *s) {
    if (!s || !*s) error("-U", "expected context line count");
    context = 0;
    while (*s) {
        if (*s < '0' || *s > '9') error("-U", "invalid context line count");
        if (context < MAX_LINES) context = context * 10 + (*s - '0');
        ++s;
    }
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    bool options = true;
    int operands = 0;
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!options || arg[0] != '-' || !arg[1]) {
            if (operands == 2) error(arg, "extra operand");
            if (strlen(arg) >= PATH_MAX) error(arg, "path too long");
            strcpy(paths[operands++], arg);
        } else if (!strcmp(arg, "--")) options = false;
        else if (!strcmp(arg, "--help")) { put(usage); flush(); return 0; }
        else if (!strcmp(arg, "--unified")) continue;
        else if (!strncmp(arg, "--unified=", 10)) set_context(arg + 10);
        else if (!strcmp(arg, "--brief")) brief = true;
        else if (!strcmp(arg, "--recursive")) recursive = true;
        else if (!strcmp(arg, "--new-file")) new_file = true;
        else if (!strcmp(arg, "--text")) text_mode = true;
        else if (encoding_option(arg, argv, &i)) continue;
        else if (!strcmp(arg, "--ignore-space-change")) ignore_change = true;
        else if (!strcmp(arg, "--ignore-all-space")) ignore_all = true;
        else if (!strcmp(arg, "--ignore-trailing-space")) ignore_trailing = true;
        else {
            for (const char *p = arg + 1; *p; ++p) {
                if (*p == 'u') continue;
                if (*p == 'q') brief = true;
                else if (*p == 'r') recursive = true;
                else if (*p == 'N') new_file = true;
                else if (*p == 'a') text_mode = true;
                else if (*p == 'w') ignore_all = true;
                else if (*p == 'b') ignore_change = true;
                else if (*p == 'Z') ignore_trailing = true;
                else if (*p == 'U') {
                    set_context(p[1] ? p + 1 : argv[++i]);
                    break;
                } else error(arg, "invalid option");
            }
        }
    }
    if (operands != 2) { fprintf(stderr, "%s", usage); return 2; }
    int status = walk(0, false, false);
    flush();
    return status;
}
