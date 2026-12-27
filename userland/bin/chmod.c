#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    mode_t who, bits;
    char op, copy;
    bool conditional_x;
} Change;

typedef struct {
    Change *changes;
    size_t count;
    mode_t numeric;
} Mode;

static Mode target, from;
static mode_t creation_mask;
static bool recursive, dry_run, conditional;
static char traversal = 'H';
static enum { QUIET, VERBOSE, CHANGED } output;
static unsigned long planned, unchanged, skipped, errors;
static const char *files0;
static unsigned long changed, conflicts;

/* Keep each collection diagnostic on one line, even for raw find -print0 names. */
static const char *display_name(const char *path) {
    static char text[4 * 256 + 1];
    if (!files0) return path;
    char *out = text;
    for (; *path && out <= text + sizeof(text) - 5; ++path) {
        unsigned char c = *path;
        if (c < 32 || c == 127 || c == '\\') {
            *out++ = '\\';
            *out++ = '0' + (c >> 6);
            *out++ = '0' + ((c >> 3) & 7);
            *out++ = '0' + (c & 7);
        } else *out++ = c;
    }
    *out = 0;
    return text;
}

static bool is_op(char c) {
    return c == '+' || c == '-' || c == '=';
}

/* Compile all clauses before touching any operand. A copy must be the
 * entire right-hand side of one operation, e.g. g=u-w,o=g. */
static bool parse_mode(Mode *spec, const char *p) {
    if (*p >= '0' && *p <= '9') {
        /* At most four permission digits, optionally prefixed by zero. */
        if (*p == '0') ++p;
        const char *digits = p;
        for (; *p; ++p) {
            if (*p < '0' || *p > '7' || p - digits >= 4) return false;
            spec->numeric = spec->numeric * 8 + (*p - '0');
        }
        return true;
    }

    spec->changes = calloc(strlen(p) + 1, sizeof(Change));
    if (!spec->changes) {
        perror("chmod: mode");
        return false;
    }
    do {
        mode_t who = 0;
        while (*p && strchr("ugoa", *p)) {
            switch (*p++) {
            case 'u': who |= 04700; break;
            case 'g': who |= 02070; break;
            case 'o': who |= 01007; break;
            case 'a': who = 07777; break;
            }
        }
        if (!is_op(*p)) return false;
        do {
            Change *c = &spec->changes[spec->count++];
            c->who = who;
            c->op = *p++;
            if (*p && strchr("ugo", *p)) {
                c->copy = *p++;
                continue;
            }
            /* Only assignment can clear a class with an empty RHS. */
            const char *start = p;
            while (*p && *p != ',' && !is_op(*p)) {
                switch (*p++) {
                case 'r': c->bits |= 0444; break;
                case 'w': c->bits |= 0222; break;
                case 'x': c->bits |= 0111; break;
                case 'X': c->conditional_x = true; break;
                case 's': c->bits |= 06000; break;
                case 't': c->bits |= 01000; break;
                default: return false;
                }
            }
            if (p == start && c->op != '=') return false;
        } while (is_op(*p));
        if (!*p) return true;
        if (*p++ != ',') return false;
    } while (*p);
    return false;
}

static mode_t evaluate(const Mode *spec, mode_t original) {
    if (!spec->count) return spec->numeric;
    mode_t mode = original & 07777;
    for (size_t i = 0; i < spec->count; ++i) {
        const Change *c = &spec->changes[i];
        mode_t bits = c->bits;
        if (c->copy) {
            int shift = c->copy == 'u' ? 6 : c->copy == 'g' ? 3 : 0;
            bits = ((mode >> shift) & 7) * 0111;
        }
        if (c->conditional_x && (S_ISDIR(original) || (mode & 0111))) bits |= 0111;
        mode_t who = c->who ? c->who : 07777;
        /* Preserve directory set-ID bits unless explicitly addressed. */
        if (S_ISDIR(original) && !(bits & 06000)) who &= ~06000;
        bits &= who;
        if (!c->who) bits &= ~creation_mask;
        if (c->op == '=') mode &= ~who;
        if (c->op == '-') mode &= ~bits;
        else mode |= bits;
    }
    return mode;
}

static void report(const char *path, int error) {
    fprintf(stderr, "chmod: %s: %s\n", display_name(path), strerror(error));
    ++errors;
}

static char *child_path(const char *path, const char *name) {
    size_t n = strlen(path), m = strlen(name);
    if (n > SIZE_MAX - m - 2) return NULL;
    char *result = malloc(n + m + 2);
    if (!result) return NULL;
    memcpy(result, path, n);
    if (n && path[n - 1] != '/') result[n++] = '/';
    memcpy(result + n, name, m + 1);
    return result;
}

typedef struct ancestor {
    dev_t dev;
    ino_t ino;
    const struct ancestor *parent;
} Ancestor;

static void replaced(const char *path) {
    if (files0) {
        fprintf(stderr, "chmod: %s: conflict (entry or permissions changed)\n", display_name(path));
        ++conflicts;
        return;
    }
    fprintf(stderr, "chmod: %s: entry changed during lookup\n", path);
    ++errors;
}

static bool matches(mode_t mode) {
    /* An exact symbolic filter starts with empty permissions, retaining
     * the file type so X can distinguish directories. */
    return !conditional || (mode & 07777) == evaluate(&from, mode & S_IFMT);
}

static void skip(const char *path, mode_t mode, const char *reason) {
    ++skipped;
    if (dry_run || output == VERBOSE)
        printf("%s: skipped (%s), %04o -> %04o\n", display_name(path), reason, mode & 07777, mode & 07777);
}

typedef struct {
    int parent;
    const char *name, *path;
    struct stat entry, expected;
} Object;

static bool same_object(const char *path, const struct stat *a, const struct stat *b) {
    if (a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
        !((a->st_mode ^ b->st_mode) & S_IFMT) &&
        (!files0 || (a->st_mode == b->st_mode && a->st_uid == b->st_uid &&
                     a->st_gid == b->st_gid && a->st_ctim.tv_sec == b->st_ctim.tv_sec &&
                     a->st_ctim.tv_nsec == b->st_ctim.tv_nsec))) return true;
    replaced(path);
    return false;
}

/* Follow only a link actually observed under the selected policy. Never
 * retry a failed descriptor operation by changing permissions by name. */
static bool lookup(Object *obj, ino_t ino, bool follow, bool require_dir) {
    const char *path = obj->path;
    if (fstatat(obj->parent, obj->name, &obj->entry, AT_SYMLINK_NOFOLLOW) < 0) {
        report(path, errno);
        return false;
    }
    if (ino && ino != obj->entry.st_ino) {
        replaced(path);
        return false;
    }
    obj->expected = obj->entry;
    if (S_ISLNK(obj->entry.st_mode)) {
        if (!follow) {
            skip(path, obj->entry.st_mode, "symbolic link");
            return false;
        }
        if (fstatat(obj->parent, obj->name, &obj->expected, 0) < 0) {
            report(path, errno);
            return false;
        }
    }
    if (require_dir && !S_ISDIR(obj->expected.st_mode)) {
        report(path, ENOTDIR);
        return false;
    }
    return true;
}

static void lookup_error(const char *path, int error);

static int open_verified(const Object *obj, struct stat *actual) {
    const char *path = obj->path;
    int flags = O_NONBLOCK | O_NOCTTY | O_CLOEXEC;
    if (!S_ISLNK(obj->entry.st_mode)) flags |= O_NOFOLLOW;
    if (S_ISDIR(obj->expected.st_mode)) flags |= O_DIRECTORY;
    int fd = openat(obj->parent, obj->name, O_RDONLY | flags);
    if (fd < 0 && errno == EACCES && S_ISREG(obj->expected.st_mode) && !dry_run)
        fd = openat(obj->parent, obj->name, O_WRONLY | flags);
    if (fd < 0) {
        lookup_error(path, errno);
        return -1;
    }
    if (fstat(fd, actual) < 0) report(path, errno);
    else if (same_object(path, &obj->expected, actual)) return fd;
    close(fd);
    return -1;
}

static void lookup_error(const char *path, int error) {
    if (files0 && (error == ENOENT || error == ENOTDIR || error == ELOOP)) replaced(path);
    else report(path, error);
}

static bool verify_name(const Object *obj, struct stat *actual) {
    const char *path = obj->path;
    struct stat st;
    /* Descent may have taken arbitrarily long. Verify the entry as well
     * as any followed target, then read permissions from the pinned fd. */
    if (fstatat(obj->parent, obj->name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
        lookup_error(path, errno);
        return false;
    }
    if (!same_object(path, &obj->entry, &st)) return false;
    if (S_ISLNK(st.st_mode) && fstatat(obj->parent, obj->name, &st, 0) < 0) {
        lookup_error(path, errno);
        return false;
    }
    *actual = st;
    return same_object(path, &obj->expected, &st);
}

static void apply_mode(const Object *obj, int fd) {
    const char *path = obj->path;
    struct stat st;
    if (!verify_name(obj, &st)) return;
    if (fd >= 0) {
        if (fstat(fd, &st) < 0) {
            report(path, errno);
            return;
        }
        if (!same_object(path, &obj->expected, &st)) return;
    }
    if (!matches(obj->expected.st_mode) || !matches(st.st_mode)) {
        skip(path, st.st_mode, "--from mismatch");
        return;
    }
    unsigned before = st.st_mode & 07777;
    unsigned requested = evaluate(&target, st.st_mode);
    if (dry_run || (files0 && before == requested)) {
        if (before == requested) ++unchanged;
        else ++planned;
        if (dry_run || output == VERBOSE)
            printf("%s: %s %04o -> %04o\n", display_name(path),
                   before == requested ? "unchanged" : "would change", before, requested);
        return;
    }
    if (fchmod(fd, requested) < 0) {
        report(path, errno);
        return;
    }
    if (!files0 && output == QUIET) return;
    if (fstat(fd, &st) < 0) {
        report(path, errno);
        return;
    }
    unsigned after = st.st_mode & 07777;
    if (files0 && after != requested) {
        fprintf(stderr, "chmod: %s: conflict (requested %04o, got %04o)\n",
                display_name(path), requested, after);
        ++conflicts;
        return;
    }
    ++changed;
    if (output == VERBOSE || (output == CHANGED && before != after))
        printf("%s: %04o -> %04o\n", display_name(path), before, after);
}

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

static void visit(int parent, const char *name, const char *path, ino_t ino,
                  const Ancestor *chain, bool require_dir) {
    if (files0 && !reserve_visit(path)) return;
    bool follow = !recursive || traversal == 'L' || (traversal == 'H' && !chain);
    Object obj = { .parent = parent, .name = name, .path = path };
    if (!lookup(&obj, ino, follow, require_dir)) {
        if (files0 && errors) ++unperformed;
        return;
    }
    bool descend = recursive && S_ISDIR(obj.expected.st_mode);
    PlanItem *item = NULL;
    if (files0) {
        item = remember(&obj);
        if (!item) return;
        if (!descend) {
            enqueue(item);
            return;
        }
    }
    if (!descend && !matches(obj.expected.st_mode)) {
        skip(path, obj.expected.st_mode, "--from mismatch");
        return;
    }
    /* Metadata suffices for preview; even opening a device can affect it. */
    if (!descend && dry_run) {
        apply_mode(&obj, -1);
        return;
    }
    struct stat st;
    int fd = open_verified(&obj, &st);
    if (fd < 0) return;
    if (!descend) {
        apply_mode(&obj, fd);
        if (close(fd) < 0) report(path, errno);
        return;
    }
    for (const Ancestor *a = chain; a; a = a->parent) {
        if (a->dev == st.st_dev && a->ino == st.st_ino) {
            report(path, ELOOP);
            close(fd);
            return;
        }
    }
    Ancestor here = { st.st_dev, st.st_ino, chain };
    /* An owner may read names but need the new search bit to resolve them. */
    bool early = !files0 && st.st_uid == geteuid() && !(st.st_mode & 0100) &&
                 (evaluate(&target, st.st_mode) & 0100);
    if (early) {
        unsigned long prior_errors = errors;
        apply_mode(&obj, fd);
        if (errors != prior_errors) {
            close(fd);
            return;
        }
    }
    DIR *dir = fdopendir(fd);
    if (!dir) report(path, errno);
    if (files0) ++depth;
    while (dir && !(files0 && (errors || conflicts))) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno == EINTR) continue;
            if (errno) report(path, errno);
            break;
        }
        const char *child = entry->d_name;
        if (!strcmp(child, ".") || !strcmp(child, "..")) continue;
        if (!*child || strchr(child, '/')) {
            report(path, EIO);
            continue;
        }
        char *display = child_path(path, child);
        if (!display) {
            report(path, ENOMEM);
            continue;
        }
        visit(fd, child, display, entry->d_ino, &here, false);
        free(display);
    }
    /* Keep search permission until the last child has been visited. */
    if (files0) {
        --depth;
        enqueue(item);
    } else if (!early) apply_mode(&obj, fd);
    if ((dir ? closedir(dir) : close(fd)) < 0) report(path, errno);
}

int main(int argc, char **argv) {
    const char *reference = NULL, *filter = NULL;
    bool end_options = false;
    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        if (!strcmp(argv[i], "--")) {
            end_options = true;
            ++i;
            break;
        }
        if (!strcmp(argv[i], "--dry-run")) {
            dry_run = true;
            ++i;
            continue;
        }
        if (!strncmp(argv[i], "--files0-from=", 14)) {
            if (files0 || !argv[i][14]) {
                fprintf(stderr, "chmod: expected one nonempty --files0-from path\n");
                return 1;
            }
            files0 = argv[i++] + 14;
            continue;
        }
        if (!strncmp(argv[i], "--from=", 7)) {
            if (filter || !argv[i][7]) {
                fprintf(stderr, "chmod: expected one nonempty --from mode\n");
                return 1;
            }
            filter = argv[i++] + 7;
            continue;
        }
        if (!strncmp(argv[i], "--reference=", 12)) {
            if (reference || !argv[i][12]) {
                fprintf(stderr, "chmod: expected one nonempty reference path\n");
                return 1;
            }
            reference = argv[i++] + 12;
            continue;
        }
        if (!strcmp(argv[i], "--changes")) {
            output = CHANGED;
            ++i;
            continue;
        }
        const char *opt = argv[i] + 1;
        if (!reference && *opt && strchr("rwxXstugo", *opt)) break; /* e.g. -w */
        if (!*opt) break;
        for (; *opt; ++opt) {
            if (*opt == 'R') recursive = true;
            else if (*opt == 'v') output = VERBOSE;
            else if (*opt == 'c') output = CHANGED;
            else if (strchr("HLP", *opt)) traversal = *opt;
            else {
                fprintf(stderr, "chmod: invalid option: -%c\n", *opt);
                return 1;
            }
        }
        ++i;
    }
    /* Also accept MODE --files0-from=FILE, unless -- made it a literal name. */
    if (!end_options && !reference && i + 1 < argc && !strncmp(argv[i + 1], "--files0-from=", 14)) {
        if (files0 || !argv[i + 1][14] || argc - i != 2) {
            fprintf(stderr, "chmod: expected a single file list and no path operands\n");
            return 1;
        }
        files0 = argv[i + 1] + 14;
        --argc;
    }
    if (files0 ? argc - i != (reference ? 0 : 1) : argc - i < (reference ? 1 : 2)) {
        fprintf(stderr, "Usage: chmod [-R] [-H|-L|-P] [-v|-c|--changes] [--dry-run] [--from=MODE] [--] MODE FILE...\n"
                        "       chmod [options] --reference=FILE [--] FILE...\n"
                        "       chmod [options] --files0-from=FILE (MODE | --reference=FILE)\n"
                        "Read NUL-terminated paths from FILE (- for stdin); max 4096 paths, 256 KiB.\n"
                        "--from matches exact permissions (symbolic modes start at 0000).\n"
                        "With -R: -H follows operand links only (default), -L all links, -P none.\n");
        return 1;
    }
    conditional = filter != NULL;
    if (filter && !parse_mode(&from, filter)) {
        fprintf(stderr, "chmod: invalid --from mode: '%s'\n", filter);
        free(from.changes);
        return 1;
    }
    Object ref = { .parent = AT_FDCWD, .name = reference, .path = reference };
    if (reference) {
        if (!lookup(&ref, 0, true, false)) goto done;
        struct stat st = ref.expected;
        if (!dry_run) {
            int fd = open_verified(&ref, &st);
            if (fd < 0) goto done;
            if (close(fd) < 0) {
                report(reference, errno);
                goto done;
            }
        }
        target.numeric = st.st_mode & 07777;
    } else if (!parse_mode(&target, argv[i++])) {
        fprintf(stderr, "chmod: invalid mode: '%s'\n", argv[i - 1]);
        ++errors;
        goto done;
    }
    creation_mask = umask(0);
    umask(creation_mask);
    if (files0) {
        run_collection(reference ? &ref : NULL);
        goto done;
    }
    for (; i < argc; ++i) {
        char *path = argv[i];
        size_t n = strlen(path);
        /* A trailing slash would otherwise dereference a link before -P
         * can inspect it. Retain the directory requirement on open. */
        bool require_dir = n && path[n - 1] == '/';
        if (recursive && traversal == 'P')
            while (n > 1 && path[n - 1] == '/') path[--n] = '\0';
        visit(AT_FDCWD, path, path, 0, NULL, require_dir);
    }
done:
    if (files0) collection_summary();
    else if (dry_run)
        printf("chmod: dry-run: would change=%lu unchanged=%lu skipped=%lu errors=%lu\n",
               planned, unchanged, skipped, errors);
    if ((files0 || dry_run || output != QUIET) && (fflush(stdout) == EOF || ferror(stdout)))
        report("stdout", errno ? errno : EIO);
    free(from.changes);
    free(target.changes);
    return errors != 0 || conflicts != 0;
}
