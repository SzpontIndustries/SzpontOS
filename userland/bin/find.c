/*
 * SzpontOS - File hierarchy search utility
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <locale.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

static int status;
static char follow = 'P';
static size_t min_depth, max_depth = SIZE_MAX;
static bool implicit_print = true;
static bool need_clock, daystart;
static struct timespec started, day_end;
static time_t today;

static void report(const char *path) {
    fprintf(stderr, "find: %s: %s\n", path, strerror(errno));
    status = 1;
}

static void fatal(const char *message, const char *arg) {
    fprintf(stderr, "find: %s: %s\n", message, arg);
    exit(1);
}

#include "find_dates.h"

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

/* A dangling link still has its own identity. Recheck the entry after a
 * failed lookup so a vanished name is not mistaken for a broken link. */
static int metadata(const char *path, bool logical, struct stat *st) {
    if (!logical) return lstat(path, st);
    if (stat(path, st) == 0) return 0;
    if (errno != ENOENT && errno != ENOTDIR) return -1;
    int error = errno;
    if (lstat(path, st) < 0) return -1;
    if (S_ISLNK(st->st_mode)) return 0;
    errno = error;
    return -1;
}

enum op { ALWAYS, NAME, INAME, LNAME, ILNAME, PATH, TYPE, SAMEFILE, INUM, LINKS,
          UID, GID, NOUSER, NOGROUP, PERM, SIZE, MTIME, MMIN, NEWER, NEWERMT, NEWERAT, NEWERCT, EMPTY,
          PRINT, PRINT0, PRUNE, NOT, AND, OR };
typedef struct expr {
    enum op op;
    union {
        const char *arg;
        struct {
            mode_t mask;
            char match;
        } perm;
        struct timespec reference;
        struct {
            dev_t dev;
            ino_t ino;
        } identity;
        struct {
            uint64_t count, unit;
            char sign;
            bool daystart;
        } number;
    };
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

static uint64_t parse_number(Expr *e, const char *arg) {
    const char *p = arg;
    if (e->op != ALWAYS && (*p == '+' || *p == '-')) e->number.sign = *p++;
    const char *digits = p;
    uint64_t value = 0;
    while (*p >= '0' && *p <= '9') {
        if (value > (UINT64_MAX - (*p - '0')) / 10) fatal("number too large", arg);
        value = value * 10 + (*p - '0');
        ++p;
    }
    if (p == digits) fatal("invalid number", arg);
    if (e->op == SIZE) {
        if (*p && p[1]) fatal("invalid size", arg);
        switch (*p) {
        case 0: case 'b': e->number.unit = 512; break;
        case 'c': e->number.unit = 1; break;
        case 'w': e->number.unit = 2; break;
        case 'k': e->number.unit = 1024; break;
        case 'M': e->number.unit = 1024 * 1024; break;
        case 'G': e->number.unit = 1024 * 1024 * 1024; break;
        default: fatal("invalid size", arg);
        }
    } else {
        if (*p) fatal("invalid number", arg);
        if (e->op == MTIME || e->op == MMIN) {
            need_clock = true;
            e->number.daystart = daystart;
            e->number.unit = e->op == MTIME ? 86400 : 60;
        }
    }
    return value;
}

static uint32_t parse_owner(Expr *e, const char *arg, bool named) {
    bool user = e->op == UID;
    if (named) {
        /* Prefer an actual account name, even when it consists of digits. */
        errno = 0;
        if (user) {
            struct passwd *pw = getpwnam(arg);
            if (pw) return pw->pw_uid;
        } else {
            struct group *gr = getgrnam(arg);
            if (gr) return gr->gr_gid;
        }
        if (errno) fatal(arg, strerror(errno));
        if (!*arg || arg[strspn(arg, "0123456789")])
            fatal(user ? "unknown user" : "unknown group", arg);
    }
    uint64_t id = parse_number(e, arg);
    if (id > UINT32_MAX) fatal(user ? "UID too large" : "GID too large", arg);
    return (uint32_t)id;
}

static void parse_perm(Expr *e, const char *arg) {
    const char *p = arg;
    if (*p == '-' || *p == '/') e->perm.match = *p++;
    if (!*p) fatal("missing permission mask", arg);
    mode_t mask = 0;
    for (; *p; ++p) {
        if (*p < '0' || *p > '7' || mask > 0777) fatal("invalid permission mask", arg);
        mask = mask * 8 + (*p - '0');
    }
    e->perm.mask = mask;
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
    if (take("-daystart")) {
        daystart = true;
        return node(ALWAYS, NULL, NULL);
    }
    if (take("-empty")) return node(EMPTY, NULL, NULL);
    if (take("-nouser")) return node(NOUSER, NULL, NULL);
    if (take("-nogroup")) return node(NOGROUP, NULL, NULL);
    const char *word = *tokens;
    if (take("-print") || take("-print0")) {
        implicit_print = false;
        return node(!strcmp(word, "-print") ? PRINT : PRINT0, NULL, NULL);
    }
    enum op op = ALWAYS;
    if (take("-name")) op = NAME;
    else if (take("-iname")) op = INAME;
    else if (take("-lname")) op = LNAME;
    else if (take("-ilname")) op = ILNAME;
    else if (take("-samefile")) op = SAMEFILE;
    else if (take("-inum")) op = INUM;
    else if (take("-links")) op = LINKS;
    else if (take("-user") || take("-uid")) op = UID;
    else if (take("-group") || take("-gid")) op = GID;
    else if (take("-perm")) op = PERM;
    else if (take("-path")) op = PATH;
    else if (take("-type")) op = TYPE;
    else if (take("-size")) op = SIZE;
    else if (take("-mtime")) op = MTIME;
    else if (take("-mmin")) op = MMIN;
    else if (take("-newer")) op = NEWER;
    else if (take("-newermt")) op = NEWERMT;
    else if (take("-newerat")) op = NEWERAT;
    else if (take("-newerct")) op = NEWERCT;
    else if (!take("-mindepth") && !take("-maxdepth")) fatal("unexpected predicate", word);
    if (!*tokens) fatal("missing argument for", word);
    const char *arg = *tokens++;
    if (op == TYPE && (!arg[0] || arg[1] || !strchr("bcdflps", arg[0]))) fatal("invalid type", arg);
    Expr *e = node(op, NULL, NULL);
    if (op == NEWER || op == SAMEFILE) {
        struct stat ref;
        if (metadata(arg, follow != 'P', &ref) < 0) fatal(arg, strerror(errno));
        if (op == NEWER) e->reference = ref.st_mtim;
        else {
            e->identity.dev = ref.st_dev;
            e->identity.ino = ref.st_ino;
        }
    } else if (op == NEWERMT || op == NEWERAT || op == NEWERCT) {
        if (!parse_date(arg, &e->reference)) fatal("invalid date", arg);
    } else if (op == UID || op == GID) {
        e->number.count = parse_owner(e, arg, !strcmp(word, "-user") || !strcmp(word, "-group"));
    } else if (op == PERM) {
        parse_perm(e, arg);
    } else if (op == ALWAYS || op == SIZE || op == MTIME || op == MMIN || op == INUM || op == LINKS) {
        e->number.count = parse_number(e, arg);
        if (!strcmp(word, "-mindepth")) min_depth = e->number.count;
        if (!strcmp(word, "-maxdepth")) max_depth = e->number.count;
    } else {
        e->arg = arg;
    }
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
    struct stat st;
    char *target;
    size_t target_capacity;
    bool target_checked;
    bool prune, logical, checked, empty;
    DIR *dir;
    const char *next;
} Entry;

static void start_directory(Entry *entry);

static bool newer(struct timespec a, struct timespec b) {
    return a.tv_sec > b.tv_sec || (a.tv_sec == b.tv_sec && a.tv_nsec > b.tv_nsec);
}

static bool compare(const Expr *e, uint64_t value) {
    if (e->number.sign == '+') return value > e->number.count;
    if (e->number.sign == '-') return value < e->number.count;
    return value == e->number.count;
}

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

static char *grow(char *buf, size_t *capacity, size_t len, size_t extra);

/* Read the stored spelling only if a link predicate is reached. Reuse the
 * buffer across visits and the same snapshot across predicates. */
static bool link_matches(const Expr *e, Entry *entry) {
    if (entry->type != 'l') return false;
    if (!entry->target_checked) {
        entry->target_checked = true;
        size_t need = 128;
        for (;;) {
            entry->target = grow(entry->target, &entry->target_capacity, need, 1);
            ssize_t n;
            do {
                n = readlink(entry->path, entry->target, entry->target_capacity);
            } while (n < 0 && errno == EINTR);
            if (n < 0) {
                report(entry->path);
                entry->target[0] = 0;
                return false;
            }
            if ((size_t)n == entry->target_capacity) {
                need = entry->target_capacity;
                continue;
            }
            if (entry->st.st_size > n) {
                fprintf(stderr, "find: %s: incomplete link target\n", entry->path);
                status = 1;
                entry->target[0] = 0;
                return false;
            }
            entry->target[n] = 0;
            break;
        }
    }
    return entry->target[0] && matches(e->arg, entry->target, e->op == ILNAME);
}

/* Native lookups scan the database from the start. Reuse consecutive IDs,
 * but never let a read failure become a match (even under negation). */
static bool missing_owner(bool user, uint32_t id) {
    static struct {
        uint32_t id;
        bool valid, missing;
    } cache[2];
    if (!cache[user].valid || cache[user].id != id) {
        errno = 0;
        bool missing = user ? getpwuid(id) == NULL : getgrgid(id) == NULL;
        if (missing && errno) fatal(user ? "user lookup" : "group lookup", strerror(errno));
        cache[user].id = id;
        cache[user].missing = missing;
        cache[user].valid = true;
    }
    return cache[user].missing;
}

static bool evaluate(const Expr *e, Entry *entry) {
    switch (e->op) {
    case AND: return evaluate(e->left, entry) && evaluate(e->right, entry);
    case OR: return evaluate(e->left, entry) || evaluate(e->right, entry);
    case NOT: return !evaluate(e->left, entry);
    case NAME: case INAME: return matches(e->arg, entry->name, e->op == INAME);
    case LNAME: case ILNAME: return link_matches(e, entry);
    case SAMEFILE:
        return entry->st.st_dev == e->identity.dev && entry->st.st_ino == e->identity.ino;
    case INUM: return compare(e, entry->st.st_ino);
    case LINKS: return compare(e, entry->st.st_nlink);
    case UID: return compare(e, entry->st.st_uid);
    case GID: return compare(e, entry->st.st_gid);
    case NOUSER: return missing_owner(true, entry->st.st_uid);
    case NOGROUP: return missing_owner(false, entry->st.st_gid);
    case PERM: {
        mode_t bits = entry->st.st_mode & 07777, mask = e->perm.mask;
        if (e->perm.match == '-') return (bits & mask) == mask;
        if (e->perm.match == '/') return !mask || (bits & mask) != 0;
        return bits == mask;
    }
    case PATH: return matches(e->arg, entry->path, false);
    case TYPE: return entry->type == *e->arg;
    case SIZE: {
        uint64_t bytes = entry->st.st_size, unit = e->number.unit;
        return compare(e, bytes / unit + (bytes % unit != 0));
    }
    case MTIME: case MMIN: {
        struct timespec modified = entry->st.st_mtim;
        if (e->number.daystart && e->op == MTIME) {
            time_t day = local_day(modified.tv_sec);
            if (day > today) return e->number.sign == '-';
            return compare(e, (today - day) / 86400);
        }
        struct timespec base = e->number.daystart ? day_end : started;
        /* Future timestamps have negative age. Count only complete units. */
        if (newer(modified, base)) return e->number.sign == '-';
        uint64_t seconds = (uint64_t)base.tv_sec - (uint64_t)modified.tv_sec;
        if (base.tv_nsec < modified.tv_nsec) --seconds;
        return compare(e, seconds / e->number.unit);
    }
    case NEWER: case NEWERMT: return newer(entry->st.st_mtim, e->reference);
    case NEWERAT: return newer(entry->st.st_atim, e->reference);
    case NEWERCT: return newer(entry->st.st_ctim, e->reference);
    case EMPTY:
        if (entry->type != 'd') return entry->type == 'f' && entry->st.st_size == 0;
        start_directory(entry);
        return entry->empty;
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

static bool close_directory(Entry *entry) {
    int result = closedir(entry->dir);
    entry->dir = NULL;
    if (result < 0) report(entry->path);
    return result == 0;
}

/* Keep the first real name in the stream's buffer until descent. Only a
 * clean EOF and successful close on the first read establish emptiness. */
static void next_name(Entry *entry) {
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(entry->dir);
        if (!de) {
            if (errno == EINTR) continue;
            bool eof = errno == 0;
            if (!eof) report(entry->path);
            bool first = !entry->next;
            entry->next = NULL;
            entry->empty = close_directory(entry) && eof && first;
            return;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        entry->next = de->d_name;
        return;
    }
}

static void start_directory(Entry *entry) {
    if (entry->checked) return;
    entry->checked = true;
    const char *path = entry->path;
    int fd = open(path, O_RDONLY | O_DIRECTORY | (entry->logical ? 0 : O_NOFOLLOW));
    if (fd < 0) {
        report(path);
        return;
    }
    struct stat actual;
    if (fstat(fd, &actual) < 0) {
        report(path);
        close(fd);
        return;
    }
    if (actual.st_dev != entry->st.st_dev || actual.st_ino != entry->st.st_ino) {
        fprintf(stderr, "find: %s: directory changed during search\n", path);
        status = 1;
        close(fd);
        return;
    }
    entry->dir = fdopendir(fd);
    if (!entry->dir) {
        report(path);
        close(fd);
        return;
    }
    next_name(entry);
}

static Frame *read_directory(Frame *parent, Entry *entry) {
    start_directory(entry);
    if (!entry->dir) return NULL;
    Frame *frame = calloc(1, sizeof(*frame));
    if (!frame) fatal(entry->path, "out of memory");
    frame->parent = parent;
    frame->dev = entry->st.st_dev;
    frame->ino = entry->st.st_ino;
    frame->path_len = entry->len;
    size_t capacity = 0;
    while (entry->next) {
        const char *name = entry->next;
        size_t n = strlen(name) + 1;
        frame->names = grow(frame->names, &capacity, frame->end, n);
        memcpy(frame->names + frame->end, name, n);
        frame->end += n;
        next_name(entry);
    }
    return frame;
}

static Frame *visit(Frame *parent, Entry *entry, size_t depth, const Expr *expr) {
    entry->logical = follow == 'L' || (follow == 'H' && !depth);
    if (metadata(entry->path, entry->logical, &entry->st) < 0) {
        report(entry->path);
        return NULL;
    }
    entry->type = file_type(entry->st.st_mode);
    if (entry->type == 'd') {
        for (Frame *f = parent; f; f = f->parent) {
            if (f->dev == entry->st.st_dev && f->ino == entry->st.st_ino) {
                fprintf(stderr, "find: %s: filesystem loop detected\n", entry->path);
                status = 1;
                return NULL;
            }
        }
    }
    entry->prune = false;
    entry->target_checked = false;
    entry->checked = entry->empty = false;
    entry->next = NULL;
    if (depth >= min_depth && evaluate(expr, entry) && implicit_print) emit(entry, '\n');
    if (entry->type == 'd' && !entry->prune && depth < max_depth) return read_directory(parent, entry);
    if (entry->dir) close_directory(entry);
    return NULL;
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
    free(entry.target);
    free(entry.path);
}

typedef struct {
    char **paths;
    size_t count;
    const char *source;
} Roots;

/* Only the command-line prefix selects roots. Predicate arguments may
 * themselves be named -files0-from. */
static char **parse_roots(char **args, Roots *roots) {
    while (*args && (!strcmp(*args, "-P") || !strcmp(*args, "-H") || !strcmp(*args, "-L"))) {
        follow = (*args++)[1];
    }
    if (*args && !strcmp(*args, "--")) ++args;
    roots->paths = args;
    while (*args && ((*args)[0] != '-' || !(*args)[1]) && strcmp(*args, "!") &&
           strcmp(*args, "(") && strcmp(*args, ")")) ++args;
    roots->count = args - roots->paths;
    if (*args && !strcmp(*args, "-files0-from")) {
        if (roots->count) fatal("cannot combine -files0-from with starting paths", *roots->paths);
        ++args;
        if (!*args || !**args) fatal("missing list file for", "-files0-from");
        roots->source = *args++;
    }
    return args;
}

/* Keep memory bounded even for a pipe with no terminating NUL. Each
 * complete record starts a fresh walk, including literal '-' and '!'. */
static void walk_list(const char *source, const Expr *expr) {
    bool from_stdin = !strcmp(source, "-");
    int fd = STDIN_FILENO;
    if (from_stdin) source = "standard input";
    else {
        do fd = open(source, O_RDONLY); while (fd < 0 && errno == EINTR);
        if (fd < 0) fatal(source, strerror(errno));
    }

    char buf[8192], path[PATH_MAX];
    size_t len = 0, record = 1;
    const char *error = NULL;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (n < 0) report(source);
            else if (len) error = "missing terminating NUL";
            break;
        }
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i]) {
                if (len == sizeof(path) - 1) {
                    error = "path too long";
                    break;
                }
                path[len++] = buf[i];
            } else {
                if (!len) {
                    error = "empty file name";
                    break;
                }
                path[len] = 0;
                walk(path, expr);
                ++record;
                len = 0;
            }
        }
        if (error) break;
    }
    if (error) {
        fprintf(stderr, "find: %s: record %zu: %s\n", source, record, error);
        status = 1;
    }
    if (!from_stdin && close(fd) < 0) report(source);
}

int main(int argc, char **argv) {
    setlocale(LC_CTYPE, "C.UTF-8");
    Roots roots = {0};
    tokens = parse_roots(argc ? argv + 1 : argv, &roots);
    Expr *expr = *tokens ? parse_or(0) : node(ALWAYS, NULL, NULL);
    if (*tokens) fatal("unexpected token", *tokens);
    if (need_clock && clock_gettime(CLOCK_REALTIME, &started) < 0) fatal("clock", strerror(errno));
    if (need_clock && daystart) {
        today = local_day(started.tv_sec);
        struct tm tomorrow;
        if (!gmtime_r(&today, &tomorrow)) fatal("-daystart", strerror(errno));
        ++tomorrow.tm_mday;
        tomorrow.tm_isdst = -1;
        errno = 0;
        time_t midnight = mktime(&tomorrow);
        if (midnight == (time_t)-1 && errno) fatal("-daystart", strerror(errno));
        day_end = (struct timespec){midnight - 1, 999999999};
    }
    if (roots.source) {
        walk_list(roots.source, expr);
    } else if (!roots.count) {
        walk(".", expr);
    } else {
        for (size_t i = 0; i < roots.count; ++i) walk(roots.paths[i], expr);
    }
    return status;
}
