/* SzpontOS - bounded, line-oriented unified diff */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { MAX_BYTES = 16 * 1024 * 1024, MAX_LINES = 500000 };
static int context = 3;
static bool brief, text_mode, ignore_all, ignore_change, ignore_trailing;

struct line {
    uint32_t start, end, hash;
};

struct document {
    const char *name;
    int fd;
    struct stat initial;
    unsigned char *data;
    size_t size;
    struct line *lines;
    int count;
};

static struct document old, new;

static void error(const char *name, const char *message) {
    fprintf(stderr, "diff: %s: %s\n", name, message);
    exit(2);
}

static void failure(const char *name) {
    error(name, strerror(errno));
}

static void *allocate(void *ptr, size_t size) {
    void *result = realloc(ptr, size);
    if (!result) error("comparison", "out of memory");
    return result;
}

static void load(struct document *doc) {
    int fd = STDIN_FILENO;
    if (strcmp(doc->name, "-")) {
        do fd = open(doc->name, O_RDONLY); while (fd < 0 && errno == EINTR);
        if (fd < 0) failure(doc->name);
    }
    doc->fd = fd;
    if (fstat(fd, &doc->initial) < 0) failure(doc->name);
    if (S_ISDIR(doc->initial.st_mode)) error(doc->name, "is a directory");
    size_t capacity = 16384;
    doc->data = allocate(NULL, capacity);
    for (;;) {
        if (doc->size == capacity) {
            capacity = capacity < MAX_BYTES ? capacity * 2 : MAX_BYTES + 1;
            doc->data = allocate(doc->data, capacity);
        }
        size_t room = capacity - doc->size;
        ssize_t n = read(fd, doc->data + doc->size, room < 65536 ? room : 65536);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) failure(doc->name);
        if (!n) break;
        doc->size += n;
        if (doc->size > MAX_BYTES) error(doc->name, "input exceeds 16 MiB limit");
    }
}

static bool same_version(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino && a->st_size == b->st_size &&
           a->st_mtime == b->st_mtime && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
           a->st_ctime == b->st_ctime && a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

/* Same-size edits can share a timestamp on filesystems with second resolution. */
static void check_contents(struct document *doc) {
    unsigned char block[16384];
    size_t offset = 0;
    while (offset < doc->size) {
        size_t size = doc->size - offset;
        if (size > sizeof(block)) size = sizeof(block);
        ssize_t n = pread(doc->fd, block, size, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) failure(doc->name);
        if (!n || memcmp(block, doc->data + offset, n))
            error(doc->name, "file changed while reading");
        offset += n;
    }
}

/* Keep descriptors open across both reads, including a potentially slow stdin.
 * Recheck the path too: an editor may have replaced the file by rename. */
static void verify(struct document *doc) {
    bool named = strcmp(doc->name, "-") != 0;
    if (S_ISREG(doc->initial.st_mode)) {
        struct stat st;
        if (named && !doc->initial.st_mtim.tv_nsec) check_contents(doc);
        if (fstat(doc->fd, &st) < 0) failure(doc->name);
        bool changed = !same_version(&doc->initial, &st);
        if (named) {
            if (stat(doc->name, &st) < 0) failure(doc->name);
            changed |= !same_version(&doc->initial, &st) || (off_t)doc->size != st.st_size;
        }
        if (changed) error(doc->name, "file changed while reading");
    }
    if (named && close(doc->fd) < 0) failure(doc->name);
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

static void index_lines(struct document *doc) {
    size_t start = 0;
    int capacity = 0;
    while (start < doc->size) {
        if (doc->count == MAX_LINES) error(doc->name, "input exceeds 500000 lines");
        if (doc->count == capacity) {
            capacity = capacity ? capacity * 2 : 1024;
            if (capacity > MAX_LINES) capacity = MAX_LINES;
            doc->lines = allocate(doc->lines, capacity * sizeof(*doc->lines));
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
static int budget = 64000000;
static char *script;
static int length;

static void append(char op, int count) {
    memset(script + length, op, count);
    length += count;
}

static void edits(int x, int n, int y, int m, int depth) {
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
        return;
    }
    if (depth >= 64) error("comparison", "recursion limit exceeded");
    int delta = n - m, limit = (n + m + 1) / 2;
    forward[1] = reverse[1] = 0;
    for (int d = 0; d <= limit; ++d) {
        for (int back = 0; back <= 1; ++back) {
            int *v = back ? reverse : forward;
            int *other = back ? forward : reverse;
            int radius = back ? d : d - 1;
            for (int k = -d; k <= d; k += 2) {
                if (--budget < 0) error("comparison", "edit search limit exceeded");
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
                edits(x, i, y, j, depth + 1);
                edits(x+i, n-i, y+j, m-j, depth + 1);
                append(' ', tail);
                return;
            }
        }
    }
    error("comparison", "cannot determine edit path");
}

static unsigned char output[16384];
static size_t used;

static void flush(void) {
    size_t pos = 0;
    while (pos < used) {
        ssize_t n = write(STDOUT_FILENO, output + pos, used - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) failure("standard output");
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

static void unified(void) {
    put("--- "); put(old.name); put("\n+++ "); put(new.name); put("\n");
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

static int compare(void) {
    if (old.size == new.size && !memcmp(old.data, new.data, old.size)) return 0;
    bool binary = !text_mode && (memchr(old.data, 0, old.size) || memchr(new.data, 0, new.size));
    if (!binary && (!brief || ignore_change || ignore_all || ignore_trailing)) {
        index_lines(&old);
        index_lines(&new);
        int i = 0;
        while (i < old.count && i < new.count && equal(i, i)) ++i;
        if (i == old.count && i == new.count) return 0;
        if (!brief) {
            int total = old.count + new.count;
            script = allocate(NULL, total);
            int radius = (total + 1) / 2 + 1;
            int *workspace = allocate(NULL, (4 * radius + 2) * sizeof(int));
            forward = workspace + radius;
            reverse = forward + 2 * radius + 1;
            append(' ', i);
            edits(i, old.count - i, i, new.count - i, 0);
            free(workspace);
            unified();
            free(script);
            return 1;
        }
    }
    put(binary && !brief ? "Binary files " : "Files ");
    put(old.name); put(" and "); put(new.name); put(" differ\n");
    return 1;
}

static const char usage[] =
    "Usage: diff [-uqabwZ] [-U NUM] [--] FILE1 FILE2\n"
    "  -u, --unified[=NUM]         unified output (default: 3 context lines)\n"
    "  -U NUM                     set context lines\n"
    "  -q, --brief                report only whether files differ\n"
    "  -a, --text                 treat NUL-containing files as text\n"
    "  -b, --ignore-space-change  ignore changes in whitespace amount\n"
    "  -w, --ignore-all-space     ignore whitespace except newlines\n"
    "  -Z, --ignore-trailing-space ignore whitespace at line ends\n"
    "Use - for standard input. Exit: 0 equal, 1 different, 2 error.\n";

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
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!options || arg[0] != '-' || !arg[1]) {
            if (!old.name) old.name = arg;
            else if (!new.name) new.name = arg;
            else error(arg, "extra operand");
        } else if (!strcmp(arg, "--")) options = false;
        else if (!strcmp(arg, "--help")) { put(usage); flush(); return 0; }
        else if (!strcmp(arg, "--unified")) continue;
        else if (!strncmp(arg, "--unified=", 10)) set_context(arg + 10);
        else if (!strcmp(arg, "--brief")) brief = true;
        else if (!strcmp(arg, "--text")) text_mode = true;
        else if (!strcmp(arg, "--ignore-space-change")) ignore_change = true;
        else if (!strcmp(arg, "--ignore-all-space")) ignore_all = true;
        else if (!strcmp(arg, "--ignore-trailing-space")) ignore_trailing = true;
        else {
            for (const char *p = arg + 1; *p; ++p) {
                if (*p == 'u') continue;
                if (*p == 'q') brief = true;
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
    if (!new.name) { fprintf(stderr, "%s", usage); return 2; }
    load(&old);
    if (!strcmp(old.name, "-") && !strcmp(new.name, "-")) {
        verify(&old);
        free(old.data);
        return 0;
    }
    load(&new);
    verify(&old);
    verify(&new);
    int status = compare();
    flush();
    free(old.data); free(old.lines);
    free(new.data); free(new.lines);
    return status;
}
