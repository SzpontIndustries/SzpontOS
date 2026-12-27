/*
 * SzpontOS - File hierarchy search utility
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

static int status;
static char follow = 'P';
static size_t min_depth, max_depth = SIZE_MAX;
static bool implicit_print = true;

static void report(const char *path) {
    fprintf(stderr, "find: %s: %s\n", path, strerror(errno));
    status = 1;
}

static void fatal(const char *message, const char *arg) {
    fprintf(stderr, "find: %s: %s\n", message, arg);
    exit(1);
}

/* Decode only for comparisons. Invalid filename bytes stay distinct from
 * every Unicode scalar, and still consume one position for '?'. */
static unsigned next_char(const char **s, bool fold) {
    mbstate_t state = {0};
    wchar_t wc;
    size_t n = mbrtowc(&wc, *s, 4, &state);
    if (n > 4) return 0x110000u + (unsigned char)*(*s)++;
    *s += n;
    return fold ? (unsigned)towlower(wc) : (unsigned)wc;
}

static unsigned literal(const char **p, bool fold) {
    if (**p == '\\' && (*p)[1]) ++*p;
    return next_char(p, fold);
}

static bool match_one(const char **pattern, unsigned c, bool fold) {
    const char *p = *pattern;
    if (*p == '?') {
        ++*pattern;
        return true;
    }
    if (*p == '[') {
        ++p;
        bool invert = *p == '!' || *p == '^';
        if (invert) ++p;
        bool found = false;
        while (*p) {
            unsigned lo = literal(&p, fold), hi = lo;
            if (*p == '-' && p[1] && p[1] != ']') {
                ++p;
                hi = literal(&p, fold);
            }
            if (lo <= c && c <= hi) found = true;
            if (*p == ']') {
                *pattern = p + 1;
                return found != invert;
            }
        }
        /* An unmatched '[' is a literal. */
    }
    return literal(pattern, fold) == c;
}

/* Retry only the most recent star, without recursive glob expansion. */
static bool matches(const char *p, const char *s, bool fold) {
    const char *star = NULL, *retry = NULL;
    while (*s) {
        if (*p == '*') {
            star = ++p;
            retry = s;
        } else if (*p && match_one(&p, next_char(&s, fold), fold)) {
            continue;
        } else if (star) {
            next_char(&retry, false);
            s = retry;
            p = star;
        } else {
            return false;
        }
    }
    while (*p == '*') ++p;
    return !*p;
}

enum op { ALWAYS, NAME, INAME, PATH, TYPE, PRINT, PRINT0, PRUNE, NOT, AND, OR };
typedef struct expr {
    enum op op;
    const char *arg;
    struct expr *left, *right;
} Expr;

/* Bound both parser nesting and evaluation stack usage independently of
 * filesystem depth. Each binary node also represents an implicit -a. */
static Expr nodes[1024];
static size_t used;
static char **tokens;

static Expr *node(enum op op, Expr *left, Expr *right) {
    if (used == sizeof(nodes) / sizeof(*nodes)) fatal("expression too large", "too many predicates");
    Expr *e = &nodes[used++];
    *e = (Expr){.op = op, .left = left, .right = right};
    return e;
}

static bool take(const char *word) {
    if (!*tokens || strcmp(*tokens, word)) return false;
    ++tokens;
    return true;
}

static size_t depth_value(const char *s) {
    size_t value = 0;
    if (!*s) fatal("invalid depth", s);
    for (const char *p = s; *p; ++p) {
        if (*p < '0' || *p > '9' || value > (SIZE_MAX - (*p - '0')) / 10)
            fatal("invalid depth", s);
        value = value * 10 + (*p - '0');
    }
    return value;
}

static Expr *parse_or(unsigned nesting);

static Expr *primary(unsigned nesting) {
    if (!*tokens) fatal("missing expression", "end of arguments");
    if (nesting > 128) fatal("expression nested too deeply", *tokens);
    if (take("!") || take("-not")) return node(NOT, primary(nesting + 1), NULL);
    if (take("(")) {
        Expr *e = parse_or(nesting + 1);
        if (!take(")")) fatal("missing closing parenthesis", *tokens ? *tokens : "end of arguments");
        return e;
    }
    if (take("-prune")) return node(PRUNE, NULL, NULL);
    const char *word = *tokens;
    if (take("-print") || take("-print0")) {
        implicit_print = false;
        return node(!strcmp(word, "-print") ? PRINT : PRINT0, NULL, NULL);
    }
    enum op op = ALWAYS;
    if (take("-name")) op = NAME;
    else if (take("-iname")) op = INAME;
    else if (take("-path")) op = PATH;
    else if (take("-type")) op = TYPE;
    else if (!take("-mindepth") && !take("-maxdepth")) fatal("unexpected predicate", word);
    if (!*tokens) fatal("missing argument for", word);
    const char *arg = *tokens++;
    if (op == TYPE && (!arg[0] || arg[1] || !strchr("bcdflps", arg[0]))) fatal("invalid type", arg);
    if (op == ALWAYS) {
        if (!strcmp(word, "-mindepth")) min_depth = depth_value(arg);
        else max_depth = depth_value(arg);
    }
    Expr *e = node(op, NULL, NULL);
    e->arg = arg;
    return e;
}

static Expr *parse_and(unsigned nesting) {
    Expr *e = primary(nesting);
    while (*tokens && strcmp(*tokens, ")") && strcmp(*tokens, "-o") && strcmp(*tokens, "-or")) {
        if (!take("-a")) take("-and");
        e = node(AND, e, primary(nesting));
    }
    return e;
}

static Expr *parse_or(unsigned nesting) {
    Expr *e = parse_and(nesting);
    while (take("-o") || take("-or")) e = node(OR, e, parse_and(nesting));
    return e;
}

static char file_type(mode_t mode) {
    if (S_ISREG(mode)) return 'f';
    if (S_ISDIR(mode)) return 'd';
    if (S_ISLNK(mode)) return 'l';
    if (S_ISCHR(mode)) return 'c';
    if (S_ISBLK(mode)) return 'b';
    if (S_ISFIFO(mode)) return 'p';
    if (S_ISSOCK(mode)) return 's';
    return '?';
}

typedef struct {
    char *path;
    size_t len;
    const char *name;
    char type;
    bool prune;
} Entry;

/* Write one record including its separator, even for names with newlines. */
static void emit(Entry *entry, char separator) {
    entry->path[entry->len] = separator;
    size_t pos = 0;
    while (pos <= entry->len) {
        ssize_t n = write(STDOUT_FILENO, entry->path + pos, entry->len + 1 - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) fatal("standard output", n ? strerror(errno) : "short write");
        pos += n;
    }
    entry->path[entry->len] = 0;
}

static bool evaluate(const Expr *e, Entry *entry) {
    switch (e->op) {
    case AND: return evaluate(e->left, entry) && evaluate(e->right, entry);
    case OR: return evaluate(e->left, entry) || evaluate(e->right, entry);
    case NOT: return !evaluate(e->left, entry);
    case NAME: case INAME: return matches(e->arg, entry->name, e->op == INAME);
    case PATH: return matches(e->arg, entry->path, false);
    case TYPE: return entry->type == *e->arg;
    case PRUNE: entry->prune = true; return true;
    case PRINT: case PRINT0: emit(entry, e->op == PRINT ? '\n' : 0); return true;
    case ALWAYS: return true;
    }
    return false;
}

static char *grow(char *buf, size_t *capacity, size_t len, size_t extra) {
    if (extra > SIZE_MAX - len) fatal("buffer too large", "size overflow");
    size_t need = len + extra;
    if (need <= *capacity) return buf;
    *capacity = need <= SIZE_MAX / 2 ? need * 2 : need;
    buf = realloc(buf, *capacity);
    if (!buf) fatal("allocation failed", "out of memory");
    return buf;
}

/* Keep only pending names and the active ancestor identities. Close the
 * stream before descent so even a narrow deep tree needs just one fd. */
typedef struct frame {
    struct frame *parent;
    dev_t dev;
    ino_t ino;
    size_t path_len, pos, end;
    char *names;
} Frame;

static Frame *read_directory(Frame *parent, Entry *entry, const struct stat *st, bool logical) {
    const char *path = entry->path;
    int fd = open(path, O_RDONLY | O_DIRECTORY | (logical ? 0 : O_NOFOLLOW));
    if (fd < 0) {
        report(path);
        return NULL;
    }
    struct stat actual;
    if (fstat(fd, &actual) < 0) {
        report(path);
        close(fd);
        return NULL;
    }
    if (actual.st_dev != st->st_dev || actual.st_ino != st->st_ino) {
        fprintf(stderr, "find: %s: directory changed during search\n", path);
        status = 1;
        close(fd);
        return NULL;
    }
    DIR *dir = fdopendir(fd);
    if (!dir) {
        report(path);
        close(fd);
        return NULL;
    }
    Frame *frame = calloc(1, sizeof(*frame));
    if (!frame) fatal(path, "out of memory");
    frame->parent = parent;
    frame->dev = st->st_dev;
    frame->ino = st->st_ino;
    frame->path_len = entry->len;
    size_t capacity = 0;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de) {
            if (errno == EINTR) continue;
            if (errno) report(path);
            break;
        }
        const char *name = de->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        size_t n = strlen(name) + 1;
        frame->names = grow(frame->names, &capacity, frame->end, n);
        memcpy(frame->names + frame->end, name, n);
        frame->end += n;
    }
    if (closedir(dir) < 0) report(path);
    return frame;
}

static Frame *visit(Frame *parent, Entry *entry, size_t depth, const Expr *expr) {
    bool logical = follow == 'L' || (follow == 'H' && !depth);
    struct stat st;
    if (lstat(entry->path, &st) < 0) {
        report(entry->path);
        return NULL;
    }
    if (logical && S_ISLNK(st.st_mode)) {
        struct stat target;
        if (stat(entry->path, &target) == 0) st = target;
        else if (errno != ENOENT && errno != ENOTDIR) report(entry->path);
    }
    entry->type = file_type(st.st_mode);
    if (entry->type == 'd') {
        for (Frame *f = parent; f; f = f->parent) {
            if (f->dev == st.st_dev && f->ino == st.st_ino) {
                fprintf(stderr, "find: %s: filesystem loop detected\n", entry->path);
                status = 1;
                return NULL;
            }
        }
    }
    entry->prune = false;
    if (depth >= min_depth && evaluate(expr, entry) && implicit_print) emit(entry, '\n');
    if (entry->type != 'd' || entry->prune || depth >= max_depth) return NULL;
    return read_directory(parent, entry, &st, logical);
}

static void walk(const char *root, const Expr *expr) {
    Entry entry = {.len = strlen(root), .path = strdup(root)};
    char *base = strdup(root);
    if (!entry.path || !base) fatal(root, "out of memory");
    size_t len = entry.len, capacity = len + 1;
    while (len > 1 && base[len - 1] == '/') base[--len] = 0;
    char *slash = strrchr(base, '/');
    entry.name = slash && slash[1] ? slash + 1 : base;
    Frame *top = visit(NULL, &entry, 0, expr);
    free(base);
    size_t depth = 0;
    while (top) {
        if (top->pos == top->end) {
            Frame *parent = top->parent;
            free(top->names);
            free(top);
            top = parent;
            if (top) --depth;
            continue;
        }
        entry.name = top->names + top->pos;
        size_t n = strlen(entry.name);
        top->pos += n + 1;
        len = top->path_len;
        entry.path = grow(entry.path, &capacity, len, n + 2);
        if (len && entry.path[len - 1] != '/') entry.path[len++] = '/';
        memcpy(entry.path + len, entry.name, n + 1);
        entry.len = len + n;
        Frame *child = visit(top, &entry, depth + 1, expr);
        if (child) {
            top = child;
            ++depth;
        }
    }
    free(entry.path);
}

int main(int argc, char **argv) {
    setlocale(LC_CTYPE, "C.UTF-8");
    int first = 1;
    while (first < argc && (!strcmp(argv[first], "-P") || !strcmp(argv[first], "-H") ||
                            !strcmp(argv[first], "-L"))) {
        follow = argv[first++][1];
    }
    if (first < argc && !strcmp(argv[first], "--")) ++first;
    int end = first;
    while (end < argc && (argv[end][0] != '-' || !argv[end][1]) && strcmp(argv[end], "!") &&
           strcmp(argv[end], "(") && strcmp(argv[end], ")")) ++end;
    tokens = argv + end;
    Expr *expr = *tokens ? parse_or(0) : node(ALWAYS, NULL, NULL);
    if (*tokens) fatal("unexpected token", *tokens);
    if (first == end) walk(".", expr);
    for (int i = first; i < end; ++i) walk(argv[i], expr);
    return status;
}
