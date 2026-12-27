#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    uid_t uid;
    gid_t gid;
} Ownership;

static Ownership target = { (uid_t)-1, (gid_t)-1 };
static Ownership from = { (uid_t)-1, (gid_t)-1 };
static bool recursive, no_dereference, verbose, changes, dry_run;
static char traversal = 'P';
static unsigned status, changed, unchanged, filtered;
static bool planning;
static const char *files0, *retry0;
enum { PATH_CAP = 256 };

static const char *display(const char *path) {
    static char text[4 * PATH_CAP + 1];
    if (!planning) return path;
    char *p = text;
    while (*path && p <= text + sizeof(text) - 5) {
        unsigned char c = *path++;
        if (c < 32 || c == 127 || c == '\\') {
            *p++ = '\\';
            *p++ = '0' + (c >> 6);
            *p++ = '0' + ((c >> 3) & 7);
            *p++ = '0' + (c & 7);
        } else *p++ = c;
    }
    *p = 0;
    return text;
}

static void report(const char *path, int error) {
    fprintf(stderr, "chown: %s: %s\n", display(path), strerror(error));
    ++status;
}

/* Both IDs are unsigned 32-bit values. The all-ones value is reserved
 * for a field that the caller wants to leave unchanged. */
static bool parse_id(const char *text, uint32_t *id) {
    if (!*text) return false;
    uint32_t value = 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9') return false;
        unsigned digit = *text - '0';
        if (value > (UINT32_MAX - 1 - digit) / 10) return false;
        value = value * 10 + digit;
    }
    *id = value;
    return true;
}

static bool parse_owner(char *owner, Ownership *out) {
    uid_t uid = (uid_t)-1;
    gid_t gid = (gid_t)-1;
    char *group = strchr(owner, ':');
    if (group) *group++ = '\0';
    if ((!*owner && (!group || !*group)) || (group && strchr(group, ':'))) {
        fprintf(stderr, "chown: invalid ownership specification\n");
        return false;
    }

    if (*owner) {
        struct passwd *pw = getpwnam(owner);
        if (pw) uid = pw->pw_uid;
        if ((!pw && !parse_id(owner, &uid)) || uid == (uid_t)-1) {
            fprintf(stderr, "chown: invalid user: '%s'\n", owner);
            return false;
        }
        if (group && !*group) {
            if (!pw) pw = getpwuid(uid);
            if (!pw || pw->pw_gid == (gid_t)-1) {
                fprintf(stderr, "chown: no primary group for '%s'\n", owner);
                return false;
            }
            gid = pw->pw_gid;
        }
    }
    if (group && *group) {
        struct group *gr = getgrnam(group);
        if (gr) gid = gr->gr_gid;
        if ((!gr && !parse_id(group, &gid)) || gid == (gid_t)-1) {
            fprintf(stderr, "chown: invalid group: '%s'\n", group);
            return false;
        }
    }
    *out = (Ownership){ uid, gid };
    return true;
}

typedef struct ancestor {
    dev_t dev;
    ino_t ino;
    const struct ancestor *parent;
    struct plan_item *item;
} Ancestor;

/* Only diagnostics use a concatenated path. All descendant lookups are
 * relative to the open directory containing the entry. */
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

typedef struct {
    int parent, flags;
    const char *name, *path;
    struct stat entry, expected;
} Object;

static bool same_object(const char *path, const struct stat *expected, const struct stat *st) {
    if (expected->st_dev == st->st_dev && expected->st_ino == st->st_ino &&
        !((expected->st_mode ^ st->st_mode) & S_IFMT)) return true;
    fprintf(stderr, "chown: %s: object changed during traversal\n", display(path));
    ++status;
    return false;
}

static bool matches(const struct stat *st) {
    return (from.uid == (uid_t)-1 || from.uid == st->st_uid) &&
           (from.gid == (gid_t)-1 || from.gid == st->st_gid);
}

static void skipped(const char *path, const struct stat *st, const char *reason) {
    if (verbose || dry_run)
        printf("%s: skipped (%s), %u:%u\n", display(path), reason, st->st_uid, st->st_gid);
}

/* Recheck both the directory entry and any followed target after descent.
 * Read ownership last from the pinned object, not the traversal snapshot. */
static bool verify(const Object *obj, struct stat *st) {
    if (fstatat(obj->parent, obj->name, st, AT_SYMLINK_NOFOLLOW) < 0) {
        report(obj->path, errno);
        return false;
    }
    if (!same_object(obj->path, &obj->entry, st)) return false;
    if (!obj->flags && fstatat(obj->parent, obj->name, st, 0) < 0) {
        report(obj->path, errno);
        return false;
    }
    return same_object(obj->path, &obj->expected, st);
}

static void apply(const Object *obj, int fd) {
    struct stat st;
    if (!verify(obj, &st)) return;
    if (fd >= 0) {
        if (fstat(fd, &st) < 0) {
            report(obj->path, errno);
            return;
        }
        if (!same_object(obj->path, &obj->expected, &st)) return;
    }
    if (!matches(&obj->expected) || !matches(&st)) {
        ++filtered;
        skipped(obj->path, &st, "--from mismatch");
        return;
    }
    if (planning && (st.st_uid != obj->expected.st_uid || st.st_gid != obj->expected.st_gid)) {
        fprintf(stderr, "chown: %s: ownership changed since planning\n", display(obj->path));
        ++status;
        return;
    }
    uid_t uid = target.uid == (uid_t)-1 ? st.st_uid : target.uid;
    gid_t gid = target.gid == (gid_t)-1 ? st.st_gid : target.gid;
    bool different = uid != st.st_uid || gid != st.st_gid;
    if (!dry_run && (!planning || different)) {
        int rc = fd >= 0 ? fchown(fd, target.uid, target.gid) :
            fchownat(obj->parent, obj->name, target.uid, target.gid, obj->flags);
        if (rc < 0) {
            report(obj->path, errno);
            return;
        }
    }
    if (!different) {
        ++unchanged;
        if (dry_run || verbose) printf("%s: unchanged %u:%u\n", display(obj->path), uid, gid);
    } else {
        ++changed;
        if (dry_run || verbose || changes)
            printf("%s: %s %u:%u -> %u:%u\n", display(obj->path), dry_run ? "would change" : "changed",
               st.st_uid, st.st_gid, uid, gid);
    }
}

static int open_object(const Object *obj) {
    bool directory = S_ISDIR(obj->expected.st_mode);
    int flags = O_NONBLOCK | O_NOCTTY | O_CLOEXEC;
    if (obj->flags) flags |= O_NOFOLLOW;
    if (directory) flags |= O_DIRECTORY;
    int fd = openat(obj->parent, obj->name, O_RDONLY | flags);
    if (fd < 0 && errno == EACCES && !directory && !dry_run)
        fd = openat(obj->parent, obj->name, O_WRONLY | flags);
    if (fd < 0) report(obj->path, errno);
    return fd;
}

/* Private two-phase traversal for chown. Directory descriptors live only for
 * a descent; retain the entry and target identities for every spelling. */
enum { MAX_ITEMS = 16384, MAX_DEPTH = 64, BUCKETS = 4096 };

typedef struct plan_item {
    Object obj;
    struct plan_item *parent, *bucket_next, *alias, *next;
    dev_t parent_dev;
    ino_t parent_ino;
    unsigned depth;
    bool queued;
    char path[];
} PlanItem;

static PlanItem *buckets[BUCKETS], *head, *tail;
static unsigned visits, duplicates, remaining;

static void visit(int parent, const char *name, const char *path, ino_t ino,
                  const Ancestor *chain, bool require_dir);

static bool reserve_visit(const char *path, const Ancestor *chain) {
    if (++visits > MAX_ITEMS || (chain && chain->item->depth >= MAX_DEPTH)) {
        fprintf(stderr, "chown: %s: collection size or depth limit exceeded\n", display(path));
        ++status;
    } else if (strlen(path) >= PATH_CAP) report(path, ENAMETOOLONG);
    else return true;
    return false;
}

static PlanItem *remember(const Object *obj, const Ancestor *chain) {
    const struct stat *st = &obj->expected;
    size_t slot = ((uint64_t)st->st_dev * 31 + st->st_ino) % BUCKETS;
    PlanItem *first = buckets[slot];
    while (first && (first->obj.expected.st_dev != st->st_dev ||
                     first->obj.expected.st_ino != st->st_ino)) first = first->bucket_next;
    if (first && !first->queued) {
        report(obj->path, ELOOP);
        return NULL;
    }
    struct stat dir;
    if (fstat(obj->parent, &dir) < 0) {
        report(obj->path, errno);
        return NULL;
    }
    PlanItem *item = calloc(1, sizeof(*item) + strlen(obj->path) + 1);
    if (!item) { report(obj->path, ENOMEM); return NULL; }
    strcpy(item->path, obj->path);
    item->obj = *obj;
    item->obj.parent = -1;
    item->obj.path = item->path;
    item->obj.name = item->path + strlen(item->path) - strlen(obj->name);
    item->parent_dev = dir.st_dev;
    item->parent_ino = dir.st_ino;
    item->parent = chain ? chain->item : NULL;
    item->depth = chain ? chain->item->depth + 1 : 1;
    if (first) {
        item->alias = first->alias;
        first->alias = item;
        ++duplicates;
        skipped(item->path, st, !strcmp(first->path, item->path) ? "duplicate path" : "same inode");
        return NULL;
    }
    item->bucket_next = buckets[slot];
    buckets[slot] = item;
    return item;
}

static void enqueue(PlanItem *item) {
    item->queued = true;
    if (tail) tail->next = item;
    else head = item;
    tail = item;
}

static int root_parent(const char *path, const char *name) {
    char dir[PATH_CAP];
    size_t n = name - path;
    memcpy(dir, path, n);
    dir[n] = 0;
    int fd = open(n ? dir : (*path == '/' ? "/" : "."), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) report(path, errno);
    return fd;
}

static void plan_root(const char *input) {
    char path[PATH_CAP];
    size_t n = strlen(input);
    if (!n || n >= sizeof(path)) { report(input, n ? ENAMETOOLONG : ENOENT); return; }
    strcpy(path, input);
    bool require_dir = path[n - 1] == '/';
    while (n > 1 && path[n - 1] == '/') path[--n] = 0;
    const char *slash = strrchr(path, '/');
    const char *name = slash && slash[1] ? slash + 1 : path;
    int fd = root_parent(path, name);
    if (fd < 0) return;
    visit(fd, name, path, 0, NULL, require_dir);
    if (close(fd) < 0) report(path, errno);
}

static void read_manifest(void) {
    bool stream = !strcmp(files0, "-");
    int fd = stream ? STDIN_FILENO : open(files0, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { report(files0, errno); return; }
    char buf[4096], path[PATH_CAP];
    size_t len = 0;
    unsigned record = 1;
    const char *problem = NULL;
    while (!status && !problem) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { report(files0, errno); break; }
        if (!n) {
            if (len) problem = "missing terminating NUL";
            break;
        }
        for (ssize_t i = 0; i < n && !status; ++i) {
            if (buf[i]) {
                if (len == sizeof(path) - 1) { problem = "path too long"; break; }
                path[len++] = buf[i];
            } else {
                if (!len) { problem = "empty path"; break; }
                path[len] = 0;
                plan_root(path);
                ++record;
                len = 0;
            }
        }
    }
    if (problem) {
        fprintf(stderr, "chown: %s: record %u: %s\n", display(files0), record, problem);
        ++status;
    }
    if (!stream && close(fd) < 0) report(files0, errno);
}

/* Reopen from the root, checking even followed directory links. Only the
 * final parent descriptor is needed by the caller for the *at operations. */
static int reopen_parent(const PlanItem *item) {
    int fd;
    struct stat st;
    if (item->parent) {
        Object dir = item->parent->obj;
        dir.parent = reopen_parent(item->parent);
        if (dir.parent < 0) return -1;
        fd = verify(&dir, &st) ? open_object(&dir) : -1;
        close(dir.parent);
    } else fd = root_parent(item->path, item->obj.name);
    if (fd < 0) return -1;
    if (fstat(fd, &st) < 0) report(item->path, errno);
    else if (st.st_dev == item->parent_dev && st.st_ino == item->parent_ino) return fd;
    else {
        fprintf(stderr, "chown: %s: parent directory changed\n", display(item->path));
        ++status;
    }
    close(fd);
    return -1;
}

static void execute_item(const PlanItem *item) {
    struct stat st;
    for (const PlanItem *p = item->alias; p; p = p->alias) {
        Object alias = p->obj;
        alias.parent = reopen_parent(p);
        if (alias.parent < 0) return;
        bool valid = verify(&alias, &st);
        close(alias.parent);
        if (!valid) return;
    }
    Object obj = item->obj;
    obj.parent = reopen_parent(item);
    if (obj.parent < 0) return;
    if (verify(&obj, &st)) {
        if (!matches(&obj.expected) || !matches(&st)) {
            ++filtered;
            skipped(obj.path, &st, "--from mismatch");
        } else if (!dry_run && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) {
            int fd = open_object(&obj);
            if (fd >= 0) {
                apply(&obj, fd);
                if (close(fd) < 0) report(item->path, errno);
            }
        } else apply(&obj, -1);
    }
    if (close(obj.parent) < 0) report(item->path, errno);
}

static bool write_retry(int fd, const char *path) {
    size_t left = strlen(path) + 1;
    while (left) {
        ssize_t n = write(fd, path, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { report(retry0, n ? errno : EIO); return false; }
        path += n;
        left -= n;
    }
    return true;
}

static void run_plan(int count, char **paths, const Object *reference) {
    if (files0) read_manifest();
    else for (int i = 0; i < count && !status; ++i) plan_root(paths[i]);
    struct stat st;
    if (!status && reference && verify(reference, &st) &&
        (st.st_uid != target.uid || st.st_gid != target.gid)) {
        fprintf(stderr, "chown: reference ownership changed during planning\n");
        ++status;
    }
    int retry = -1;
    if (!status && retry0) {
        retry = open(retry0, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (retry < 0) report(retry0, errno);
    }
    if (status) fprintf(stderr, "chown: planning failed; nothing changed\n");
    else {
        bool writable = retry >= 0;
        /* Leaves across all roots first; recursive directories in postorder. */
        for (int dirs = 0; dirs <= 1; ++dirs) {
            for (PlanItem *p = head; p; p = p->next) {
                if (S_ISDIR(p->obj.expected.st_mode) != (dirs != 0)) continue;
                unsigned before = changed + unchanged + filtered;
                execute_item(p);
                if (before == changed + unchanged + filtered) {
                    ++remaining;
                    if (writable) writable = write_retry(retry, p->path);
                }
            }
        }
        if (retry >= 0 && close(retry) < 0) {
            report(retry0, errno);
            writable = false;
        }
        if (retry >= 0 && !writable) fprintf(stderr, "chown: retry list incomplete\n");
        printf("chown: %s=%u unchanged=%u skipped=%u duplicates=%u remaining=%u errors=%u\n",
               dry_run ? "would change" : "changed", changed, unchanged, filtered, duplicates, remaining, status);
    }
    for (unsigned i = 0; i < BUCKETS; ++i) {
        while (buckets[i]) {
            PlanItem *p = buckets[i];
            buckets[i] = p->bucket_next;
            while (p) {
                PlanItem *next = p->alias;
                free(p);
                p = next;
            }
        }
    }
}

static void visit(int parent, const char *name, const char *path, ino_t ino, const Ancestor *chain,
                  bool require_dir) {
    if (planning && !reserve_visit(path, chain)) return;
    bool follow = !no_dereference && (!recursive || traversal == 'L' ||
                                      (traversal == 'H' && !chain));
    Object obj = { .parent = parent, .name = name, .path = path, .flags = AT_SYMLINK_NOFOLLOW };
    if (fstatat(parent, name, &obj.entry, AT_SYMLINK_NOFOLLOW) < 0) {
        report(path, errno);
        return;
    }
    /* A mount point can legitimately differ from its parent filesystem's dirent. */
    if (chain && chain->dev == obj.entry.st_dev && ino && ino != obj.entry.st_ino) {
        fprintf(stderr, "chown: %s: object changed during lookup\n", display(path));
        ++status;
        return;
    }
    obj.expected = obj.entry;
    if (follow && S_ISLNK(obj.entry.st_mode)) {
        obj.flags = 0;
        if (fstatat(parent, name, &obj.expected, 0) < 0) {
            report(path, errno);
            return;
        }
    }
    bool directory = S_ISDIR(obj.expected.st_mode);
    PlanItem *item = NULL;
    if (planning) {
        if (require_dir && !directory) { report(path, ENOTDIR); return; }
        item = remember(&obj, chain);
        if (!item) return;
        if (!recursive || !directory) {
            enqueue(item);
            return;
        }
    }
    if (!(recursive && directory) && !matches(&obj.expected)) {
        skipped(path, &obj.expected, "--from mismatch");
        return;
    }
    /* SzpontOS cannot open a symlink itself; opening devices may have side effects. */
    if (!directory && !S_ISREG(obj.expected.st_mode)) {
        apply(&obj, -1);
        return;
    }
    int fd = open_object(&obj);
    if (fd < 0) return;
    if (!recursive || !directory) {
        apply(&obj, fd);
        if (close(fd) < 0) report(path, errno);
        return;
    }
    struct stat actual;
    if (fstat(fd, &actual) < 0) {
        report(path, errno);
        close(fd);
        return;
    }
    if (!same_object(path, &obj.expected, &actual)) {
        close(fd);
        return;
    }
    for (const Ancestor *a = chain; a; a = a->parent) {
        if (a->dev == actual.st_dev && a->ino == actual.st_ino) {
            fprintf(stderr, "chown: %s: directory cycle\n", display(path));
            ++status;
            close(fd);
            return;
        }
    }

    Ancestor here = { actual.st_dev, actual.st_ino, chain, item };
    DIR *dir = fdopendir(fd);
    if (!dir) report(path, errno);
    while (dir && !(planning && status)) {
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
    if (planning) enqueue(item);
    else apply(&obj, fd);
    if ((dir ? closedir(dir) : close(fd)) < 0) report(path, errno);
}

static int usage(FILE *out) {
    fprintf(out, "Usage: chown [-Rhv] [-H|-L|-P] [-c|--changes] [--dry-run] [--plan]\n"
                 "             [--from=OWNER[:GROUP]|--from=:GROUP] [--retry0=FILE]\n"
                 "             [--files0-from=FILE] {--reference=FILE | [--] OWNER[:[GROUP]]|:GROUP} [FILE...]\n"
                 "  --plan              check all operands and deduplicate before changing ownership\n"
                 "  --files0-from=FILE  plan NUL-terminated paths instead of operands (- for stdin)\n"
                 "  --retry0=FILE       create a new NUL list of failed plan items (implies --plan)\n"
                 "  --dry-run           preview without changing ownership or writing a retry list\n"
                 "  -R                  recurse; -H follows operand links, -L all, -P none (default)\n"
                 "  -h                  change links themselves, overriding traversal options\n"
                 "Plans accept up to %d visits, %d bytes per path and %d levels.\n",
            MAX_ITEMS, PATH_CAP - 1, MAX_DEPTH);
    return out == stderr;
}

int main(int argc, char **argv) {
    int i = 1;
    const char *reference = NULL;
    bool end_options = false, have_from = false;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        char *opt = argv[i++] + 1;
        if (!strcmp(opt, "-")) { end_options = true; break; }
        if (*opt == '-') {
            if (!strcmp(opt, "-help")) return usage(stdout);
            if (!strcmp(opt, "-plan")) planning = true;
            else if (!strncmp(opt, "-files0-from=", 13)) {
                if (files0 || !opt[13]) return usage(stderr);
                files0 = opt + 13;
            } else if (!strncmp(opt, "-retry0=", 8)) {
                if (retry0 || !opt[8]) return usage(stderr);
                retry0 = opt + 8;
            } else if (!strncmp(opt, "-reference=", 11)) {
                if (reference || !opt[11]) return usage(stderr);
                reference = opt + 11;
            } else if (!strncmp(opt, "-from=", 6)) {
                if (have_from) return usage(stderr);
                have_from = true;
                if (!parse_owner(opt + 6, &from)) return 1;
            } else if (!strcmp(opt, "-dry-run")) dry_run = true;
            else if (!strcmp(opt, "-changes")) { changes = true; verbose = false; }
            else {
                fprintf(stderr, "chown: invalid option: -%s\n", opt);
                return 1;
            }
            continue;
        }
        for (; *opt; ++opt) {
            switch (*opt) {
            case 'R': recursive = true; break;
            case 'h': no_dereference = true; break;
            case 'H': case 'L': case 'P': traversal = *opt; break;
            case 'v': verbose = true; changes = false; break;
            case 'c': changes = true; verbose = false; break;
            default:
                fprintf(stderr, "chown: invalid option: -%c\n", *opt);
                return 1;
            }
        }
    }
    if (!end_options && !reference && i + 1 < argc && !strncmp(argv[i + 1], "--files0-from=", 14)) {
        if (files0 || !argv[i + 1][14] || argc - i != 2) return usage(stderr);
        files0 = argv[i + 1] + 14;
        --argc;
    }
    if (files0 || retry0) planning = true;
    if (retry0 && dry_run) return usage(stderr);
    if (files0 ? argc - i != (reference ? 0 : 1) : argc - i < (reference ? 1 : 2))
        return usage(stderr);
    Object ref = { .parent = AT_FDCWD, .path = reference, .name = reference };
    if (reference) {
        if (lstat(reference, &ref.entry) < 0 || stat(reference, &ref.expected) < 0) {
            report(reference, errno);
            return 1;
        }
        struct stat st = ref.expected;
        if (st.st_uid == (uid_t)-1 || st.st_gid == (gid_t)-1) {
            fprintf(stderr, "chown: invalid ownership on reference '%s'\n", reference);
            return 1;
        }
        target = (Ownership){ st.st_uid, st.st_gid };
    } else if (!parse_owner(argv[i++], &target)) return 1;
    if (planning) run_plan(argc - i, argv + i, reference ? &ref : NULL);
    else for (; i < argc; ++i) visit(AT_FDCWD, argv[i], argv[i], 0, NULL, false);
    if ((planning || dry_run || verbose || changes) && (fflush(stdout) == EOF || ferror(stdout)))
        report("stdout", errno ? errno : EIO);
    return status != 0;
}
