/* Native mv. A new subtree is published with one guarded rename. */
#include <stdbool.h>
#include <stdint.h>
#include <pwd.h>
#include <sys/file.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

/* Additional space at peak, excluding the already allocated destination. */
typedef struct {
    uint64_t minimum_bytes, estimated_bytes, inodes;
} TransferPeak;

/* Keep the bounded arena off the stack. List entries never
 * pass through command-line option parsing. */
enum { TRANSFER_LIST_RECORDS = 4096, TRANSFER_LIST_BYTES = 256 * 1024 };
typedef struct {
    char data[TRANSFER_LIST_BYTES];
    char *paths[TRANSFER_LIST_RECORDS];
} TransferList;
typedef enum { MOVE_LIST, MOVE_INSPECT, MOVE_RESUME, MOVE_ABORT } MoveRecovery;

/* Match the VFS path and component limits before any syscall can truncate. */
typedef char Path[256];
typedef file_version_t Version;
typedef struct Prefix Prefix;
struct Prefix {
    Path path;
    Version version;
    Prefix *parent, *child, *next;
    bool counted;
};
typedef struct Entry Entry;
typedef struct Binding Binding;
struct Binding {
    Version *version;
    const char *path;
    Entry *source_tree;
    Entry *regular;
    Binding *next;
};
struct Entry {
    Path src, dst, tmp;
    Prefix *prefix;
    struct stat st;
    Version original, copy, folder, source_folder, dest;
    mode_t dest_mode;
    uint64_t reclaim_blocks;
    bool reclaim_inode;
    bool skip, started, is_backup;
    enum { UNPUBLISHED, AMBIGUOUS, PUBLISHED } publication;
    enum { UNSYNCED, DURABLE } durability;
    enum { RETAINED, PARTIAL, REMOVAL_UNKNOWN, REMOVED, REMOVAL_SYNCED } removal;
    Entry *backup;
    Binding input, output;
    Entry *parent, *child, *next, *previous, *owner;
    Entry *space_next, *link_next, *stage_root;
    Entry *batch, *batch_next, *anchor, *alias_next;
    unsigned operand_index;
    bool copy_links;
};

typedef struct {
    Entry root;
    Path source, target; /* Resolved parents, without following leaf links. */
    bool invalid;
} Operation;

static struct {
    const char *name;
    bool inspecting;
    bool backup, numbered, dry_run, guarded, index_renames;
    Path base_path;
    Version base;
    Path source_root;
    Version source_base;
    Prefix base_prefix;

    const Entry *failed;
    char policy;
    mode_t mask;
} opt;

#define RETRY(call) ({ __typeof__(call) rc_; do { rc_ = (call); } while (rc_ < 0 && errno == EINTR); rc_; })

/* Helpers return zero or a saved errno, including across cleanup and close. */
static int finish(int fd, int error) {
    return close(fd) && !error ? errno : error;
}

static int directory_version(const char *path, Version *v) {
    int fd = RETRY(open(path, O_RDONLY | O_DIRECTORY | (opt.guarded ? O_NOFOLLOW : 0)));
    if (fd < 0) return errno;
    return finish(fd, RETRY(fversion(fd, v)) ? errno : 0);
}

static bool identical(Version a, Version b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

static int verify(const char *path, int fd, Version expected) {
    Version now;
    if (RETRY(fd < 0 ? szpont_lversion(path, &now) : fversion(fd, &now))) return errno;
    return identical(now, expected) && now.changes == expected.changes ? 0 : EAGAIN;
}

static const char *leaf(const char *path) {
    return strrchr(path, '/') + 1;
}

/* Keep move records on one line, including names read from find -print0. */
typedef char DisplayPath[4 * sizeof(Path)];
static const char *display(DisplayPath out, const char *path) {
    static const char hex[] = "0123456789abcdef";
    char *p = out;
    for (; *path; ++path) {
        unsigned char ch = *path;
        if (ch < 32 || ch == 127 || ch == '\\' || ch == '\'') {
            *p++ = '\\'; *p++ = 'x';
            *p++ = hex[ch >> 4]; *p++ = hex[ch & 15];
        } else *p++ = ch;
    }
    *p = 0;
    return out;
}

static void parent_path(Path path) {
    char *slash = strrchr(path, '/');
    slash[slash == path] = 0;
}

static int append(Path path, const char *name) {
    size_t n = strlen(path), len = strlen(name);
    unsigned depth = 0;
    for (const char *p = path; *p; ++p)
        if (*p == '/' && ++depth >= 64) return ENAMETOOLONG;
    if (!len || strchr(name, '/')) return EINVAL;
    if (len >= 128 || n + (n > 1) + len >= sizeof(Path)) return ENAMETOOLONG;
    if (n > 1) path[n++] = '/';
    memcpy(path + n, name, len + 1);
    return 0;
}

static int components(Path path, const char *arg, bool beneath) {
    if (!*arg) return ENOENT;
    while (*arg) {
        if (*arg == '/') { ++arg; continue; }
        const char *end = strchr(arg, '/');
        size_t len = end ? (size_t)(end - arg) : strlen(arg);
        char part[128];
        if (len >= sizeof(part)) return ENAMETOOLONG;
        memcpy(part, arg, len);
        part[len] = 0;
        arg += len;
        if (!strcmp(part, "..")) {
            if (beneath) return EINVAL;
            parent_path(path);
        } else if (strcmp(part, ".")) {
            int error = append(path, part);
            if (error) return error;
        }
    }
    return 0;
}

static int absolute(Path path, const char *arg) {
    if (*arg == '/') strcpy(path, "/");
    else if (!getcwd(path, sizeof(Path))) return errno;
    return components(path, arg, false);
}

/* O_NOFOLLOW covers only the last component. Check every ancestor as well,
 * including those above the directory explicitly chosen by the caller. */
static int plain_directories(const char *path) {
    Path part;
    strcpy(part, path);
    for (char *p = part + 1; ; ++p) {
        if (*p && *p != '/') continue;
        char saved = *p;
        *p = 0;
        struct stat st;
        if (RETRY(lstat(part, &st))) return errno;
        if (S_ISLNK(st.st_mode)) return ELOOP;
        if (!S_ISDIR(st.st_mode)) return ENOTDIR;
        if (!saved) return 0;
        *p = saved;
    }
}

static bool contains(const char *a, const char *b);
static int absent(const char *path);

static int pinned_directory(const char *path, Version expected) {
    int error = plain_directories(path);
    Version now;
    if (error) return error;
    if (RETRY(szpont_lversion(path, &now))) return errno;
    return identical(now, expected) ? 0 : EAGAIN;
}

/* Missing prefixes use their nearest existing ancestor for planning only. */
static Prefix *existing_prefix(Prefix *p) {
    while (!p->version.filesystem) p = p->parent;
    return p;
}

static int check_prefix(Prefix *p) {
    Prefix *existing = existing_prefix(p);
    int error = pinned_directory(existing->path, existing->version);
    if (error || p == existing) return error;
    while (p->parent != existing) p = p->parent;
    return absent(p->path);
}

static const char *relative_name(const char *base, const char *path) {
    return path + strlen(base) + (strcmp(base, "/") != 0);
}

/* Existing merge directories may change counters as siblings are installed,
 * but never identity. Publication repeats this walk inside the epoch guard. */
static int check_route(const Entry *e) {
    if (!opt.guarded) return 0;
    int error = pinned_directory(opt.base_path, opt.base);
    if (!error && opt.source_base.filesystem) {
        error = pinned_directory(opt.source_root, opt.source_base);
        const char *source = e->is_backup ? opt.base_path : opt.source_root;
        if (!contains(opt.base_path, e->dst) || !strcmp(opt.base_path, e->dst) ||
            !contains(source, e->src) || !strcmp(source, e->src)) return EINVAL;
        if (!e->is_backup && strcmp(relative_name(source, e->src), relative_name(opt.base_path, e->dst)))
            return EINVAL;
        if (!error && !e->parent) {
            Path folder;
            strcpy(folder, e->dst);
            parent_path(folder);
            error = e->prefix ? check_prefix(e->prefix) : plain_directories(folder);
        }
    }
    if (!error && !e->parent) {
        Path folder;
        strcpy(folder, e->src);
        parent_path(folder);
        error = plain_directories(folder);
    }
    Version now;
    if (error) return error;
    for (const Entry *p = e->parent; p; p = p->parent) {
        if (!p->dest.filesystem) continue;
        if (RETRY(szpont_lversion(p->dst, &now))) return errno;
        if (!identical(now, p->dest)) return EAGAIN;
    }
    return 0;
}

static int check_source(const Entry *e) {
    return verify(e->src, -1, e->original);
}

static void release(Entry *e) {
    while (e) {
        Entry *next = e->next;
        release(e->child);
        free(e->backup);
        free(e);
        e = next;
    }
}

static int inspect(Entry *e) {
    if (RETRY(szpont_lversion(e->src, &e->original)) || RETRY(lstat(e->src, &e->st))) return errno;
    if (e->st.st_ino != e->original.inode) return EAGAIN;
    if (e->parent && e->original.filesystem != e->parent->original.filesystem) return EXDEV;
    if (!S_ISDIR(e->st.st_mode) && !S_ISREG(e->st.st_mode) && !S_ISLNK(e->st.st_mode)) return ENOTSUP;
    return verify(e->src, -1, e->original);
}

/* Close each directory before descending. Never enumerate a tree while
 * deleting it, or follow a symlink encountered during traversal. */
static int snapshot(Entry *e, Version destination, Version parent, bool rename) {
    if (!S_ISDIR(e->st.st_mode)) return 0;
    if (identical(e->original, parent) || identical(e->original, destination)) return EINVAL;
    int fd = RETRY(open(e->src, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return errno;
    DIR *dir = fdopendir(fd);
    if (!dir) return finish(fd, errno ? errno : ENOMEM);
    int error = verify(NULL, fd, e->original);
    Entry **tail = &e->child;
    while (!error) {
        errno = 0;
        struct dirent *d = readdir(dir);
        if (!d) {
            if (errno == EINTR) continue;
            error = errno;
            break;
        }
        if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, "..")) continue;
        Entry *child = calloc(1, sizeof(*child));
        if (!child) { error = ENOMEM; break; }
        *tail = child;
        tail = &child->next;
        child->parent = e;
        strcpy(child->src, e->src);
        strcpy(child->dst, e->dst);
        error = append(child->src, d->d_name);
        if (!error) error = append(child->dst, d->d_name);
    }
    if (closedir(dir) && !error) error = errno;
    if (!error && !rename && e->child &&
        RETRY(access(e->src, W_OK | X_OK))) error = errno;
    for (Entry *c = e->child; !error && c; c = c->next) {
        error = inspect(c);
        if (!error) error = snapshot(c, destination, parent, rename);
        if (error && !opt.failed) opt.failed = c;
    }
    return error ? error : verify(e->src, -1, e->original);
}

enum MetadataStep { SET_OWNER, SET_MODE, SET_TIMES };
static int record_metadata(Entry *e, enum MetadataStep step);

static int finalize(Entry *e, int fd) {
    struct stat st;
    int error = verify(NULL, fd, e->copy);
    if (error) return error;
    if (RETRY(fstat(fd, &st))) return errno;
    if (S_ISREG(st.st_mode) && st.st_size != e->st.st_size) return EIO;
    /* A backup belongs to the caller. Never transplant set-id bits or
     * expose the old document to a different group. */
    bool preserve = !e->is_backup;
    mode_t mode = e->is_backup ? 0600 : e->st.st_mode & (preserve ? 07777 : (0777 & ~opt.mask));
    if (preserve && (st.st_uid != e->st.st_uid || st.st_gid != e->st.st_gid)) {
        if (!geteuid()) {
            if ((error = record_metadata(e, SET_OWNER))) return error;
            if (RETRY(fchown(fd, e->st.st_uid, e->st.st_gid))) return errno;
            ++e->copy.changes;
        } else mode &= ~(S_ISUID | S_ISGID);
    }
    if ((st.st_mode & 07777) != mode) {
        if ((error = record_metadata(e, SET_MODE))) return error;
        if (RETRY(fchmod(fd, mode))) return errno;
        ++e->copy.changes;
    }
    if (preserve) {
        struct timespec times[] = {e->st.st_atim, e->st.st_mtim};
        if ((error = record_metadata(e, SET_TIMES))) return error;
        if (RETRY(futimens(fd, times))) return errno;
        ++e->copy.changes;
    }
    if (RETRY(fsync(fd))) return errno;
    return verify(NULL, fd, e->copy);
}

#include "sparse_ranges.h"

static int compare_bytes(int in, int out, off_t size, bool sync_output) {
    if (sync_output && !opt.inspecting && RETRY(fsync(out))) return errno;
    return sparse_compare(in, out, size);
}

static int write_data(Entry *e, int out, const char *data, size_t count) {
    while (count) {
        ssize_t n = RETRY(write(out, data, count));
        if (n <= 0) return n ? errno : EIO;
        ++e->copy.changes;
        data += n;
        count -= n;
    }
    return 0;
}

static const char zeros[4096];

/* Only skip bytes in the fresh, exclusive staging inode. Defer positioning
 * until data follows, so a trailing gap needs just one size change. */
static int fill_gap(Entry *e, int out, off_t start, off_t end, bool *sparse) {
    if (end == e->st.st_size) {
        if (!RETRY(ftruncate(out, end))) {
            ++e->copy.changes;
            return 0;
        }
    } else {
        off_t pos = RETRY(lseek(out, end, SEEK_SET));
        if (pos >= 0) return pos == end ? 0 : EIO;
    }
    int error = errno;
    if (error != ESPIPE && error != EINVAL && error != ENOTSUP && error != ENOSYS) return error;
    /* Neither a failed seek nor ftruncate advances the file offset. */
    *sparse = false;
    while (start < end) {
        size_t n = end - start < (off_t)sizeof(zeros) ? (size_t)(end - start) : sizeof(zeros);
        error = write_data(e, out, zeros, n);
        if (error) return error;
        start += n;
    }
    return 0;
}

static size_t sparse_probe(const Entry *e) {
    if (e->st.st_blocks < (uint64_t)e->st.st_size / 512) return 1024;
    return e->st.st_size >= (off_t)sizeof(zeros) ? sizeof(zeros) : 0;
}

/* With no output descriptor, measure the union of destination blocks touched
 * by data runs. A zero probe may occupy only part of a filesystem block. */
enum { MEASURE_BLOCKS = -1, REPLAY_PREFIX = -2 };
static int copy_stream(Entry *e, int in, int out, bool *skipped, uint64_t unit, uint64_t *blocks) {
    char buffer[32768];
    off_t size = e->st.st_size, written = 0;
    if (size < 0) return EIO;
    /* Probe at the smallest Ext2 block size for known sparse files. Even dense sources may contain whole zero pages. */
    size_t block = sparse_probe(e);
    bool sparse = block != 0;
    SparseRange range = {.fd = in, .end = sparse ? 0 : size};
    uint64_t counted = 0;
    for (off_t pos = 0; pos < size;) {
        size_t count;
        int rc = sparse_window(&range, &pos, size, buffer, sizeof(buffer), &count);
        if (rc) return rc;
        if (!count) break;
        /* Batch adjacent data blocks. A gap stays pending across buffers
         * as the difference between the next data offset and written. */
        for (size_t i = 0; i < count;) {
            size_t data = i;
            if (!sparse) i = count;
            while (i < count) {
                size_t n = count - i < block ? count - i : block;
                if (!memcmp(buffer + i, zeros, n)) break;
                i += n;
            }
            if (data == i) {
                i += block;
                continue;
            }
            off_t start = pos + (off_t)data;
            if (out == REPLAY_PREFIX) {
                /* Reconstruct the write counter at an interrupted EOF. A
                 * seek creates no bytes until the following write. */
                if ((uint64_t)start >= unit) return EAGAIN;
                ++*blocks;
                written = pos + (off_t)i;
                if ((uint64_t)written >= unit) return 0;
                continue;
            }
            if (out == MEASURE_BLOCKS) {
                uint64_t first = (uint64_t)start / unit;
                uint64_t end = ((uint64_t)pos + i - 1) / unit + 1;
                *blocks += end - (first > counted ? first : counted);
                counted = end;
                continue;
            }
            if (written < start) {
                int error = fill_gap(e, out, written, start, &sparse);
                if (error) return error;
                if (sparse) *skipped = true;
            }
            int error = write_data(e, out, buffer + data, i - data);
            if (error) return error;
            written = pos + (off_t)i;
        }
        pos += count;
    }
    ssize_t extra = RETRY(pread(in, buffer, 1, size));
    if (extra) return extra < 0 ? errno : EAGAIN;
    if (out == REPLAY_PREFIX) {
        if (unit != (uint64_t)size) return EAGAIN;
        if (written != size) ++*blocks; /* trailing ftruncate */
        return 0;
    }
    if (out < 0 || written == size) return 0;
    *skipped = true;
    return fill_gap(e, out, written, size, &sparse);
}

static int record_creation(Entry *e);

static int copy_bytes(Entry *e) {
    int in = RETRY(open(e->src, O_RDONLY | O_NOFOLLOW));
    if (in < 0) return errno;
    int error = verify(NULL, in, e->original);
    if (error) return finish(in, error);
    int flags = O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW;
    int out;
    if (opt.guarded) {
        Path path;
        strcpy(path, e->tmp);
        parent_path(path);
        int dir = RETRY(open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
        if (dir < 0) return finish(in, errno);
        Version now, expected = e->folder.filesystem ? e->folder : e->parent->copy;
        if (RETRY(fversion(dir, &now))) error = errno;
        else if (!identical(now, expected)) error = EAGAIN;
        if (error) return finish(in, finish(dir, error));
        out = RETRY(openat(dir, leaf(e->tmp), flags, 0600));
        error = finish(dir, out < 0 ? errno : 0);
        if (out < 0) return finish(in, error);
    } else out = RETRY(open(e->tmp, flags, 0600));
    if (out < 0) return finish(in, errno);
    struct stat initial;
    if (RETRY(fversion(out, &e->copy)) || RETRY(fstat(out, &initial))) error = errno;
    else if (e->copy.changes || initial.st_size || initial.st_nlink != 1) {
        e->copy = (Version){0};
        error = EAGAIN;
    }
    bool skipped = false;
    if (!error) error = record_creation(e);
    if (!error) error = copy_stream(e, in, out, &skipped, 0, NULL);
    if (!error) error = compare_bytes(in, out, e->st.st_size, true);
    if (!error) error = verify(NULL, in, e->original);
    error = finish(in, error);
    if (!error) error = finalize(e, out);
    return finish(out, error);
}

static int create(Entry *e) {
    if (S_ISDIR(e->st.st_mode)) {
        if (RETRY(szpont_stage(e->tmp, NULL, &e->copy))) return errno;
        return 0;
    }
    if (S_ISLNK(e->st.st_mode)) {
        Path linktext;
        unsigned long epoch = szpont_tree_epoch();
        ssize_t n = RETRY(readlink(e->src, linktext, sizeof(linktext)));
        if (n < 0) return errno;
        if (n >= (ssize_t)sizeof(linktext)) return ENAMETOOLONG;
        if (!n || n != e->st.st_size || epoch != szpont_tree_epoch()) return EAGAIN;
        linktext[n] = 0;
        if (RETRY(szpont_stage(e->tmp, linktext, &e->copy))) return errno;
        return 0;
    }
    return copy_bytes(e);
}

/* Record only names actually created, including a partially written file.
 * The reverse creation chain doubles as a postorder removal plan. */
static int stage(Entry *e, Entry **last) {
    e->owner = e;
    int error = check_source(e);
    if (!error) error = check_route(e);
    if (opt.guarded) {
        for (Entry *p = e->parent; !error && p && !p->dest.filesystem; p = p->parent)
            error = verify(p->tmp, -1, p->copy);
    }
    if (error) return error;
    error = create(e);
    if (e->owner->copy.filesystem) {
        if (*last) ++e->parent->copy.changes;
        e->previous = *last;
        *last = e;
    }
    if (error || !S_ISDIR(e->st.st_mode)) return error;
    for (Entry *c = e->child; c; c = c->next) {
        strcpy(c->tmp, e->tmp);
        error = append(c->tmp, leaf(c->src));
        if (!error) error = verify(e->tmp, -1, e->copy);
        if (!error) error = stage(c, last);
        if (error) {
            if (!opt.failed) opt.failed = c;
            return error;
        }
    }
    int fd = RETRY(open(e->tmp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return errno;
    return finish(fd, finalize(e, fd));
}

static int absent(const char *path) {
    Version now;
    if (!RETRY(szpont_lversion(path, &now))) return EAGAIN;
    return errno == ENOENT ? 0 : errno;
}

static int bound_parent(const char *path, Version expected, Version *now) {
    Path folder;
    strcpy(folder, path);
    parent_path(folder);
    int error = directory_version(folder, now);
    if (error) return error;
    return identical(*now, expected) ? 0 : EAGAIN;
}

static int validate(Entry *last, bool published) {
    for (Entry *e = last; e; e = e->previous) {
        int error = e->removal >= REMOVED ? absent(e->src) : check_source(e);
        if (!error) error = verify(published ? e->dst : e->tmp, -1, e->owner->copy);
        if (error) return error;
    }
    return 0;
}

/* A staged rename preserves the inode version. A direct move uses copy as
 * its expected post-rename version (including a possible '..' edit). */
static int check_names(Entry *root, Entry *last, bool published) {
    Version now;
    int error = check_route(root);
    if (!error) error = bound_parent(root->dst, root->folder, &now);
    if (!error) error = bound_parent(root->src, root->source_folder, &now);
    if (opt.guarded) {
        for (Entry *p = root->parent; !error && p; p = p->parent) {
            Version expected = p->original;
            if (published && !last && p == root->parent) ++expected.changes;
            error = verify(p->src, -1, expected);
        }
    }
    if (!error && root->backup) error = verify(root->backup->dst, -1, root->backup->copy);
    if (!error && last) error = validate(last, published);
    if (!error && published) {
        error = absent(last ? root->tmp : root->src);
        if (!error && !last) error = verify(root->dst, -1, root->copy);
    } else if (!error) {
        if (!last) error = verify(root->src, -1, root->original);
        if (!error) error = root->dest.filesystem ? verify(root->dst, -1, root->dest) : absent(root->dst);
    }
    return error;
}

/* Never replay an interrupted mutation. Only a coherent snapshot can prove
 * either that the old names survived or that the rename took effect. */
static int reconcile(Entry *root, Entry *last, int failure) {
    int error = EAGAIN;
    for (int pass = 0; pass < 8; ++pass) {
        unsigned long epoch = szpont_tree_epoch();
        error = check_names(root, last, true);
        bool unchanged = failure && error && !check_names(root, last, false);
        if (epoch != szpont_tree_epoch() || error == EINTR || error == EIO) continue;
        if (!error) {
            root->publication = PUBLISHED;
            if (!last) root->removal = REMOVED;
            return 0;
        }
        if (unchanged) {
            root->publication = UNPUBLISHED;
            return failure;
        }
        break;
    }
    root->publication = AMBIGUOUS;
    return error ? error : EAGAIN;
}

static int erase(Entry *last, Entry *root) {
    for (Entry *e = last; e; e = e->previous) {
        const char *path = e->tmp;
        Version *v = &e->owner->copy;
        Version outer;
        Version *parent = e == root ? &outer : &e->parent->copy;
        int error = EAGAIN;
        for (int i = 0; i < 8; ++i) {
            unsigned long epoch = szpont_tree_epoch();
            error = check_route(root);
            if (!error) error = bound_parent(root->tmp, root->folder, &outer);

            if (error) break;
            if (!szpont_publish_tree(path, NULL, v, parent, epoch)) {
                break;
            }
            error = errno;
            if (error == EIO || error == EINTR) {
                Version after;
                unsigned long observed = szpont_tree_epoch();
                if (!bound_parent(path, *parent, &after) && after.changes == parent->changes + 1 &&
                    !absent(path) && observed == szpont_tree_epoch()) {
                    error = 0;
                }
                break;
            }
            if (error != EAGAIN || !epoch || epoch == szpont_tree_epoch()) break;
        }
        if (error) return error;
        ++parent->changes;
        if (e != e->owner) ++v->changes;
    }
    return 0;
}

static int confirm(const char *path, bool *accept) {
    *accept = opt.policy != 'n';
    if (opt.policy != 'i' || opt.dry_run) return 0;
    DisplayPath shown;
    fprintf(stderr, "%s: overwrite '%s'? [y/N] ", opt.name, display(shown, path));
    fflush(stderr);
    *accept = false;
    for (bool first = true;; first = false) {
        char ch;
        ssize_t n = RETRY(read(STDIN_FILENO, &ch, 1));
        if (n < 0) return errno;
        if (!n || ch == '\n') return 0;
        if (first) *accept = ch == 'y' || ch == 'Y' || ch == 't' || ch == 'T';
    }
}

/* Tree publication is a no-replace rename. Replacements must instead bind
 * both file versions, including the one seen before the interactive prompt. */
static int check_ancestors(const Entry *root) {
    /* A lexical prefix test misses aliases. Refuse indirect directory
     * moves when a symlink could hide a descendant from the walk. */
    Path path;
    if (root->prefix) strcpy(path, existing_prefix(root->prefix)->path);
    else {
        strcpy(path, root->dst);
        parent_path(path);
    }
    for (;;) {
        if (!strcmp(path, "/")) return 0;
        struct stat st;
        if (RETRY(lstat(path, &st))) return errno;
        if (S_ISLNK(st.st_mode)) return ELOOP;
        if (st.st_ino == root->original.inode) {
            Version v;
            if (RETRY(szpont_lversion(path, &v))) return errno;
            if (identical(root->original, v)) return EINVAL;
        }
        parent_path(path);
    }
}

/* A rename of the root does not change when a deeper directory is edited.
 * Check the indexed descendants within the same epoch as publication. */
static int check_descendants(Entry *root, bool fallback) {
    if (fallback && root->child && RETRY(access(root->src, W_OK | X_OK))) return errno;
    for (Entry *c = root->child; c; c = c->next) {
        int error = check_source(c);
        if (!error && fallback && S_ISREG(c->st.st_mode) && RETRY(access(c->src, R_OK))) error = errno;
        if (!error && c->child) error = check_descendants(c, fallback);
        if (error) return error;
    }
    return 0;
}

static int publish(Entry *root, Entry *last, int fd) {
    const char *from = last ? root->tmp : root->src;
    Version *source = last ? &root->owner->copy : &root->original;
    bool sibling = last || identical(root->source_folder, root->folder);
    if (!last) {
        root->copy = root->original;
        if (!sibling && S_ISDIR(root->st.st_mode)) {
            struct statfs fs;
            if (RETRY(fstatfs(fd, &fs))) return errno;
            if (fs.f_type == 0xef53) ++root->copy.changes; /* Ext2 updates '..'. */
        }
    }
    for (int pass = 0; pass < 8; ++pass) {
        unsigned long epoch = szpont_tree_epoch();
        Version now;
        if (RETRY(fversion(fd, &now))) return errno;
        if (!identical(root->folder, now)) return EAGAIN;
        int error = check_names(root, last, false);
        if (!error && !last && S_ISDIR(root->st.st_mode)) error = check_ancestors(root);
        if (!error && !last && root->child) error = check_descendants(root, false);
        if (error) return error;
        if (epoch != szpont_tree_epoch()) continue;
        int rc;
        if (!root->dest.filesystem)
            rc = szpont_publish_tree(from, root->dst, source, &now, epoch);
        else if (sibling && root->st.st_nlink > 1)
            rc = szpont_publish_link(from, root->dst, source, &root->dest, &now, epoch);
        else if (sibling)
            rc = szpont_publish_sibling(from, root->dst, source, &root->dest, &now, epoch);
        else
            rc = szpont_publish_file(from, root->dst, 0, source, &root->dest);
        error = rc ? errno : 0;
        int result = reconcile(root, last, error);
        if (result == EAGAIN && root->publication == UNPUBLISHED && epoch != szpont_tree_epoch()) continue;
        return result;
    }
    return EAGAIN;
}

static int save_backup(Entry *e, int fd);

static int copy_tree(Entry *root, int fd, Entry **last) {
    int error = EEXIST;
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        char name[64];
        snprintf(name, sizeof(name), ".szp-%d-%u", (int)getpid(), attempt);
        if (!strcmp(name, leaf(root->dst))) continue;
        if (root->backup && root->backup->tmp[0] && !strcmp(name, leaf(root->backup->tmp))) continue;
        strcpy(root->tmp, root->dst);
        parent_path(root->tmp);
        error = append(root->tmp, name);
        if (!error) error = stage(root, last);
        if (*last || (error != EEXIST && error != ELOOP)) break;
    }
    if (!error && RETRY(fsync(fd))) error = errno;
    if (!error && root->backup) error = save_backup(root, fd);
    if (!error) error = publish(root, *last, fd);
    if (error) {
        /* A late I/O error may already have moved the staging name. Only
         * remove matching temporary entries, never the published path. */
        if (*last && (root->publication == AMBIGUOUS || erase(*last, root)))
            fprintf(stderr, "%s: check temporary path '%s'\n", opt.name, root->tmp);
        return error;
    }
    return 0;
}

static int sync_parent(const char *path, Version expected) {
    Path folder;
    strcpy(folder, path);
    parent_path(folder);
    int fd = RETRY(open(folder, O_RDONLY | O_DIRECTORY));
    if (fd < 0) return errno;
    Version now;
    if (RETRY(fversion(fd, &now))) return finish(fd, errno);
    if (!identical(now, expected)) return finish(fd, EAGAIN);
    return finish(fd, RETRY(fsync(fd)) ? errno : 0);
}

/* Retry only the durability barrier, with fresh descriptors. Never retry
 * close on a possibly recycled descriptor or repeat the rename/backup. */
static int sync_publication(Entry *root, Entry *last) {
    int error = EIO;
    for (int pass = 0; pass < 3; ++pass) {
        error = reconcile(root, last, 0);
        if (error) return error;
        if (root->durability != DURABLE) error = sync_parent(root->dst, root->folder);
        if (!error && root->removal == REMOVED &&
            (last || !identical(root->folder, root->source_folder)))
            error = sync_parent(root->src, root->source_folder);
        int check = reconcile(root, last, 0);
        if (check) return check;
        if (!error) {
            root->durability = DURABLE;
            if (root->removal == REMOVED) root->removal = REMOVAL_SYNCED;
            return 0;
        }
        if (error != EIO && error != EINTR) break;
    }
    return error;
}

/* Publish a private, independent copy with the no-replace tree guard.
 * Keep it on late failures, including a failed parent sync. A rename that
 * falls back to EXDEV must reuse the already published backup. */
static int save_backup(Entry *e, int fd) {
    Entry *b = e->backup, *last = NULL;
    int error = 0;
    if (!b->started) {
        b->started = true;
        error = copy_tree(b, fd, &last);
    } else if (b->publication == PUBLISHED) last = b;
    else error = EAGAIN;
    if (!error) error = sync_publication(b, last);
    if (error) opt.failed = b;
    return error;
}

static int recheck(Entry *e) {
    int error = check_route(e);
    if (!error) error = check_source(e);
    if (error || !e->folder.filesystem) return error;
    Path folder;
    strcpy(folder, e->dst);
    parent_path(folder);
    Version now;
    error = bound_parent(e->src, e->source_folder, &now);
    if (error) return error;
    if (e->prefix && !e->prefix->version.filesystem) return check_prefix(e->prefix);
    error = directory_version(folder, &now);
    if (error) return error;
    /* Earlier siblings may legitimately have changed the directory counter. */
    if (!identical(e->folder, now)) return EAGAIN;
    if (e->dest.filesystem) return verify(e->dst, -1, e->dest);
    if (!RETRY(szpont_lversion(e->dst, &now))) return EAGAIN;
    return errno == ENOENT ? 0 : errno;
}

static int capacity(Operation *plan, int count, Entry *fallback);
static int journal_move(Entry *root);

static bool merging(const Entry *e) {
    return e->dest.filesystem && S_ISDIR(e->st.st_mode);
}

/* The guarded cross-directory overwrite syscall accepts only single-link
 * files. Stage a new reference beside the destination for this case. */
static bool local_link(const Entry *e) {
    return !e->is_backup && S_ISREG(e->st.st_mode) && e->st.st_nlink > 1 && e->dest.filesystem &&
           e->folder.filesystem == e->original.filesystem && !identical(e->folder, e->source_folder);
}

static int transfer(Entry *e);

static int rename_merge(Entry *e) {
    bool retained = false;
    for (Entry *c = e->child; c; c = c->next) {
        int error = check_source(e);
        if (!error) error = transfer(c);
        if (error) return error;
        if (c->removal == REMOVAL_SYNCED) {
            ++e->original.changes;
            e->removal = PARTIAL;
        } else retained = true;
    }
    e->durability = DURABLE;
    if (retained) return 0;
    unsigned long epoch = szpont_tree_epoch();
    Version parent, dest;
    int error = bound_parent(e->src, e->source_folder, &parent);
    if (!error) error = check_route(e);
    if (!error && RETRY(szpont_lversion(e->dst, &dest))) error = errno;
    if (error || !identical(dest, e->dest)) return error ? error : EAGAIN;
    if (szpont_publish_tree(e->src, NULL, &e->original, &parent, epoch)) return errno;
    e->removal = REMOVED;
    error = sync_parent(e->src, parent);
    if (!error) e->removal = REMOVAL_SYNCED;
    return error;
}

static int close_publication(Entry *e, Entry *last, int fd, int error) {
    error = finish(fd, error);
    if (e->publication != PUBLISHED) return error;
    /* A late close error requires the same fresh, checked barrier. */
    return sync_publication(e, last);
}

static int execute_entry(Entry *e) {
    int error = recheck(e);
    if (error) return error;
    if (merging(e) && e->folder.filesystem == e->original.filesystem) return rename_merge(e);
    if (local_link(e)) {
        error = journal_move(e);
        /* One link and one source unlink changed the surviving inode. */
        if (!error) for (Entry *p = e->alias_next; p && p != e; p = p->alias_next)
            p->original.changes += 2;
        return error;
    }
    Path folder;
    strcpy(folder, e->dst);
    parent_path(folder);
    int fd = RETRY(open(folder, O_RDONLY | O_DIRECTORY));
    if (fd < 0) return errno;
    Version parent;
    if (RETRY(fversion(fd, &parent))) return finish(fd, errno);
    if (!identical(parent, e->folder)) return finish(fd, EAGAIN);
    if (parent.filesystem == e->original.filesystem) {
        if (e->backup && (error = save_backup(e, fd))) return finish(fd, error);
        error = publish(e, NULL, fd);
        if (error != EXDEV || e->publication != UNPUBLISHED) return close_publication(e, NULL, fd, error);
        /* A driver may still decline a same-volume rename. */
        e->copy = (Version){0};
        /* The fallback needs write access inside the tree, unlike rename. */
        error = opt.guarded || e->child ? check_descendants(e, true) : snapshot(e, e->dest, parent, false);
        if (!error) error = capacity(NULL, 0, e);
    }
    error = finish(fd, error);
    return error ? error : journal_move(e);
}

static int transfer(Entry *e) {
    if (e->skip) return 0;
    e->started = true;
    int error = execute_entry(e);
    if (error && !opt.failed) opt.failed = e;
    return error;
}

/* Resolve aliases in ancestors only: the final component may itself be a
 * dangling symlink, or a name which does not exist yet. */
static int resolve_parent(Path result, const char *path) {
    if (!strcmp(path, "/")) { strcpy(result, path); return 0; }
    Path folder;
    strcpy(folder, path);
    parent_path(folder);
    char *resolved = realpath(folder, NULL);
    if (!resolved) return errno;
    int error = absolute(result, resolved);
    free(resolved);
    return error ? error : append(result, leaf(path));
}

/* Intern shared destination parents without creating them during preflight. */
static int plan_prefix(Entry *e) {
    Prefix *parent = &opt.base_prefix;
    Path path;
    strcpy(path, e->dst);
    char *relative = path + (relative_name(opt.base_path, e->dst) - e->dst);
    for (char *p = relative; (p = strchr(p, '/')) != NULL; ++p) {
        *p = 0;
        Prefix *dir = parent->child;
        while (dir && strcmp(dir->path, path)) dir = dir->next;
        if (!dir) {
            dir = calloc(1, sizeof(*dir));
            if (!dir) return ENOMEM;
            dir->next = parent->child;
            parent->child = dir;
            dir->parent = parent;
            strcpy(dir->path, path);
            if (parent->version.filesystem) {
                int error = directory_version(path, &dir->version);
                if (error && error != ENOENT) return error;
                if (!error && (error = pinned_directory(path, dir->version))) return error;
            }
        }
        parent = dir;
        *p = '/';
    }
    e->prefix = parent;
    e->folder = existing_prefix(parent)->version;
    return check_prefix(parent);
}

static void free_prefixes(Prefix *p) {
    while (p) {
        Prefix *next = p->next;
        free_prefixes(p->child);
        free(p);
        p = next;
    }
}

static int make_prefix(Prefix *p) {
    if (p->version.filesystem) return check_prefix(p);
    Prefix *parent = p->parent;
    int error = make_prefix(parent);
    if (!error) error = pinned_directory(opt.source_root, opt.source_base);
    if (!error) error = pinned_directory(opt.base_path, opt.base);
    if (error) return error;
    int fd = RETRY(open(parent->path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return errno;
    Version now;
    if (RETRY(fversion(fd, &now))) error = errno;
    else if (!identical(now, parent->version)) error = EAGAIN;
    else if (mkdirat(fd, leaf(p->path), 0777)) error = errno;
    if (!error) {
        int child = RETRY(openat(fd, leaf(p->path), O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
        if (child < 0) error = errno;
        else error = finish(child, RETRY(fversion(child, &p->version)) ? errno : 0);
    }
    if (!error && p->version.filesystem != parent->version.filesystem) error = EAGAIN;
    if (!error) error = check_prefix(p);
    if (!error && RETRY(fsync(fd))) error = errno;
    return finish(fd, error);
}

static int operand(Operation *op, const char *arg, const char *target, bool into, Version base) {
    Entry *root = &op->root;
    strcpy(root->dst, target);
    int error;
    if (opt.source_base.filesystem) {
        strcpy(root->src, opt.source_root);
        error = components(root->src, arg, true);
        if (!error) error = components(root->dst, arg, true);
    } else error = absolute(root->src, arg);
    if (error) return error;
    if (!strcmp(root->src, "/")) return EINVAL;
    if (opt.guarded) {
        Path folder;
        strcpy(folder, root->src);
        parent_path(folder);
        error = plain_directories(folder);
        if (error) return error;
    }
    error = inspect(root);
    if (error) return error;
    if (arg[strlen(arg) - 1] == '/' && !S_ISDIR(root->st.st_mode)) return ENOTDIR;
    size_t len = strlen(arg);
    while (len && arg[len - 1] == '/') --len;
    size_t start = len;
    while (start && arg[start - 1] != '/') --start;
    bool dot = (len - start == 1 && arg[start] == '.') || (len - start == 2 && !strncmp(arg + start, "..", 2));
    if (dot) return EINVAL;
    if (opt.source_base.filesystem) {
        strcpy(op->source, root->src);
        strcpy(op->target, root->dst);
        return plan_prefix(root);
    }
    if (into && !dot) error = append(root->dst, leaf(root->src));
    if (!error) error = resolve_parent(op->source, root->src);
    if (!error) error = resolve_parent(op->target, root->dst);
    if (error) return error;
    if (into && !dot) root->folder = base;
    else {
        Path folder;
        strcpy(folder, root->dst);
        parent_path(folder);
        error = directory_version(folder, &root->folder);
    }
    return error;
}

static bool contains(const char *a, const char *b) {
    size_t n = strlen(a);
    return !strncmp(a, b, n) && (n == 1 || !b[n] || b[n] == '/');
}

static bool overlaps(const char *a, const char *b) {
    return contains(a, b) || contains(b, a);
}

static int conflict(const char *a, const char *b) {
    DisplayPath first, second;
    fprintf(stderr, "%s: conflicting paths '%s' and '%s'\n", opt.name, display(first, a), display(second, b));
    return EINVAL;
}

static int protect_path(const Entry *e, const char *path) {
    if (!*path) return 0;
    if (overlaps(e->src, path)) return conflict(e->src, path);
    if (overlaps(e->dst, path)) return conflict(e->dst, path);
    return 0;
}

static int check_paths(Operation *plan, int i) {
    Operation *a = &plan[i];
    for (int j = 0; j <= i; ++j) {
        Operation *b = &plan[j];
        if (b->invalid) continue;
        if (i != j) {
            if (overlaps(a->target, b->target) || overlaps(a->root.dst, b->root.dst))
                return conflict(a->root.dst, b->root.dst);
            if (overlaps(a->source, b->source) ||
                overlaps(a->root.src, b->root.src)) return conflict(a->root.src, b->root.src);
        }
        if (overlaps(a->source, b->target) || overlaps(a->root.src, b->root.dst))
            return conflict(a->root.src, b->root.dst);
        if (overlaps(b->source, a->target) || overlaps(b->root.src, a->root.dst))
            return conflict(b->root.src, a->root.dst);
    }
    return 0;
}

/* Connected cross-device operands need one removal barrier and journal,
 * even when two groups are connected only through a third directory. */
static Entry *batch_head(Entry *e) {
    while (e->batch != e) {
        e->batch = e->batch->batch;
        e = e->batch;
    }
    return e;
}

enum { BUCKETS = 1024 };
static int bind_name(Binding **index, Binding *item, Version *v, const char *path, Entry *tree, Entry *regular) {
    Binding **head = &index[(v->filesystem ^ v->inode) % BUCKETS];
    for (Binding *b = *head; b; b = b->next) {
        if (!identical(*b->version, *v)) continue;
        if (tree && b->source_tree && regular && b->regular && strcmp(path, b->path)) {
            if (v->changes != b->version->changes) return EAGAIN;
            regular->alias_next = b->regular->alias_next;
            b->regular->alias_next = regular;
            if (!opt.source_base.filesystem && tree->folder.filesystem != tree->original.filesystem) {
                Entry *a = batch_head(tree), *other = batch_head(b->source_tree);
                if (a != other) {
                    if (a->operand_index < other->operand_index) other->batch = a;
                    else a->batch = other;
                }
            }
            return 0;
        }
        return conflict(path, b->path);
    }
    if (regular) regular->alias_next = regular;
    *item = (Binding){v, path, tree, regular, *head};
    *head = item;
    return 0;
}

/* Only children of an existing merge directory have separate publication
 * points. A new subtree is covered by its root's no-replace guard. */
static int prepare(Entry *e, Entry *tree, Binding **index) {
    int error = check_route(e);
    if (!e->parent) e->batch = e;
    if (!error) error = bind_name(index, &e->input, &e->original, e->src, tree, S_ISREG(e->st.st_mode) ? e : NULL);
    if (error) return error;
    bool directory = S_ISDIR(e->st.st_mode);
    if (e->folder.filesystem) {
        if (e->parent) e->source_folder = e->parent->original;
        else {
            Path folder;
            strcpy(folder, e->src);
            parent_path(folder);
            error = directory_version(folder, &e->source_folder);
            if (error) return error;
        }
        if (RETRY(szpont_lversion(e->dst, &e->dest))) {
            if (errno != ENOENT) return errno;
            e->dest = (Version){0};
        } else {
            struct stat st;
            if (RETRY(lstat(e->dst, &st))) return errno;
            if (opt.guarded && st.st_ino != e->dest.inode) return EAGAIN;
            if (opt.guarded && directory && S_ISLNK(st.st_mode)) return ELOOP;
            e->dest_mode = st.st_mode;
            if (S_ISREG(st.st_mode) && st.st_nlink == 1 && e->dest.filesystem == e->folder.filesystem) {
                e->reclaim_inode = true;
                e->reclaim_blocks = st.st_blocks;
            }
            if (directory != S_ISDIR(st.st_mode)) return directory ? ENOTDIR : EISDIR;
            error = bind_name(index, &e->output, &e->dest, e->dst, NULL, NULL);
            if (error) return error;
        }
        error = recheck(e);
        if (error) return error;
    }
    if (!e->parent && directory) {
        bool rename = e->folder.filesystem == e->original.filesystem;
        if (rename) {
            error = check_ancestors(e);
            /* A direct rename also moves every nested name, including a
             * redirected list or a hard link to another selected source. */
            if (error || (!opt.guarded && !opt.index_renames && !merging(e))) return error;
        }
        error = snapshot(e, e->dest, e->folder, rename);
        if (error) return error;
    }
    for (Entry *c = e->child; c; c = c->next) {
        c->folder = e->dest;
        error = prepare(c, tree, index);
        if (error) {
            if (!opt.failed) opt.failed = c;
            return error;
        }
    }
    return 0;
}

/* A currently absent name may be the destination of a later operand or
 * merge child. Match by parent identity so aliases cannot hide it. */
static bool reserved(const Entry *other, Version folder, const char *name) {
    /* The planning ancestor is not the final parent of a missing branch. */
    if (other->prefix && !other->prefix->version.filesystem) return false;
    return identical(other->folder, folder) &&
           (!strcmp(leaf(other->dst), name) ||
            (other->backup && other->backup->dst[0] && !strcmp(leaf(other->backup->dst), name)));
}

static int plan_backup(Entry *e, Operation *plan, int count) {
    Entry *b = calloc(1, sizeof(*b));
    if (!b) return ENOMEM;
    e->backup = b;
    b->is_backup = true;
    if (opt.guarded) b->parent = e->parent;
    b->source_folder = b->folder = e->folder;
    b->original = e->dest;
    strcpy(b->src, e->dst);
    if (RETRY(lstat(b->src, &b->st))) return errno;
    if (!S_ISREG(b->st.st_mode) || b->st.st_ino != b->original.inode) return EAGAIN;
    if (RETRY(access(b->src, R_OK))) return errno;

    for (unsigned n = opt.numbered ? 1 : 0;; ++n) {
        char name[128];
        int len = n ? snprintf(name, sizeof(name), "%s.~%u~", leaf(e->dst), n)
                    : snprintf(name, sizeof(name), "%s~", leaf(e->dst));
        if (len < 0 || (size_t)len >= sizeof(name)) return ENAMETOOLONG;
        strcpy(b->dst, e->dst);
        parent_path(b->dst);
        int error = append(b->dst, name);
        if (error) return error;
        Version occupied;
        if (RETRY(szpont_lversion(b->dst, &occupied))) {
            if (errno != ENOENT) return errno;
            bool taken = false;
            if (e->parent) {
                for (Entry *c = e->parent->child; c && !taken; c = c->next)
                    if (c != e) taken = reserved(c, b->folder, name);
            } else {
                for (int i = 0; i < count && !taken; ++i)
                    if (&plan[i].root != e) taken = reserved(&plan[i].root, b->folder, name);
            }
            if (opt.source_base.filesystem)
                for (int i = 0; i < count && !taken; ++i)
                    taken = contains(b->dst, plan[i].root.dst);
            if (!taken) return 0;
        }
        if (n == (unsigned)-1) return EEXIST;
    }
}

static int approve(Entry *e, Operation *plan, int count) {
    opt.failed = e;
    bool merge_dir = merging(e);
    if (e->dest.filesystem && !merge_dir) {
        bool accept;
        int error = confirm(e->dst, &accept);
        if (error) return error;
        if (!accept) { e->skip = true; return 0; }
        if (S_ISDIR(e->st.st_mode)) return EEXIST;
        if (!S_ISREG(e->dest_mode) || !S_ISREG(e->st.st_mode)) return ENOTSUP;
        if (opt.backup) {
            error = plan_backup(e, plan, count);
            if (error) return error;
        }
    }
    Path folder;
    strcpy(folder, e->src);
    parent_path(folder);
    if (RETRY(access(folder, W_OK | X_OK))) return errno;
    if (!merge_dir) {
        if (e->prefix && !e->prefix->version.filesystem)
            return RETRY(access(existing_prefix(e->prefix)->path, W_OK | X_OK)) ? errno : 0;
        strcpy(folder, e->dst);
        parent_path(folder);
        return RETRY(access(folder, W_OK | X_OK)) ? errno : 0;
    }
    for (Entry *c = e->child; c; c = c->next) {
        int error = approve(c, plan, count);
        if (error) return error;
    }
    return 0;
}

static int validate_plan(Entry *e) {
    if (e->skip) return 0;
    opt.failed = e;
    int error = recheck(e);
    if (!error && e->backup) {
        opt.failed = e->backup;
        error = recheck(e->backup);
        if (error) return error;
        opt.failed = e;
    }
    if (!error && !merging(e) && e->folder.filesystem == e->original.filesystem)
        return check_descendants(e, false);
    if (!error && S_ISREG(e->st.st_mode) && (e->folder.filesystem != e->original.filesystem)
        && RETRY(access(e->src, R_OK))) return errno;
    for (Entry *c = e->child; !error && c; c = c->next) error = validate_plan(c);
    return error;
}

typedef struct Volume Volume;
struct Volume {
    Version folder;
    Path path;
    struct statvfs stats;
    bool dense, copy_links;
    uint64_t unit, logical, directories;
    Entry *first, *last;
    Volume *next;
};

static uint64_t add_size(uint64_t a, uint64_t b) {
    return b > UINT64_MAX - a ? UINT64_MAX : a + b;
}

static uint64_t bytes(uint64_t blocks, uint64_t unit) {
    return blocks > UINT64_MAX / unit ? UINT64_MAX : blocks * unit;
}

static uint64_t rounded(uint64_t n, uint64_t unit) {
    return bytes(n / unit + (n % unit != 0), unit);
}

/* The version filesystem identifies the live mount, even for aliases and
 * filesystems with a zero or cloned on-disk UUID. Probe one bound fd per pool. */
static int volume_for(Volume **list, Version folder, const char *path, Volume **result) {
    for (Volume *v = *list; v; v = v->next) {
        if (v->folder.filesystem == folder.filesystem) { *result = v; return 0; }
    }
    int fd = RETRY(open(path, O_RDONLY | O_DIRECTORY));
    if (fd < 0) return errno;
    Version now;
    if (RETRY(fversion(fd, &now))) return finish(fd, errno);
    if (!identical(now, folder)) return finish(fd, EAGAIN);
    Volume *v = calloc(1, sizeof(*v));
    if (!v) return finish(fd, ENOMEM);
    v->folder = folder;
    strcpy(v->path, path);
    v->next = *list;
    *result = *list = v;
    if (RETRY(fstatvfs(fd, &v->stats))) {
        if (errno != ENOSYS && errno != ENOTSUP) return finish(fd, errno);
        v->stats = (struct statvfs){0};
    }
    v->unit = v->stats.f_frsize ? v->stats.f_frsize : v->stats.f_bsize;
    if (!v->unit) { v->stats.f_blocks = 0; v->unit = 1; }
    /* Native tmpfs charges all pages through EOF, even after ftruncate. */
    struct statfs fs;
    if (!RETRY(fstatfs(fd, &fs))) {
        v->dense = fs.f_type == 0x01021994;
        v->copy_links = fs.f_type == 0x858458f6; /* initramfs emulates link by copying */
    }
    return finish(fd, 0);
}

/* Rebuild the same first-name index from the manifest on every replay.
 * The publication root selects the volume, not the identity of the group. */
static Entry *index_link(Entry **links, Entry *e, Entry *root) {
    e->stage_root = root;
    if (e->skip || e->is_backup || e->copy_links || !S_ISREG(e->st.st_mode) || e->st.st_nlink < 2)
        return NULL;
    Entry **head = &links[e->original.inode % BUCKETS];
    for (Entry *p = *head; p; p = p->link_next)
        if (p->stage_root->folder.filesystem == root->folder.filesystem && identical(p->original, e->original))
            return p;
    e->link_next = *head;
    *head = e;
    return NULL;
}

static int queue_space(Volume *v, Entry *e, Entry *root, Entry **links) {
    e->stage_root = root; /* NULL denotes a direct rename. */
    if (S_ISREG(e->st.st_mode) && root) {
        if (e->st.st_size < 0) { opt.failed = e; return EIO; }
        e->copy_links = v->copy_links;
        e->anchor = index_link(links, e, root);
        if (!e->anchor) v->logical = add_size(v->logical, rounded(e->st.st_size, v->unit));
    }
    e->space_next = NULL;
    if (v->last) v->last->space_next = e;
    else v->first = e;
    v->last = e;
    for (Entry *c = e->child; root && c; c = c->next) {
        int error = queue_space(v, c, root, links);
        if (error) return error;
    }
    return 0;
}

static void prefix_space(Volume *v, Prefix *p) {
    if (p->version.filesystem || p->counted) return;
    prefix_space(v, p->parent);
    p->counted = true;
    ++v->directories;
    DisplayPath path;
    if (opt.dry_run) printf("mv: mkdir '%s'\n", display(path, p->path));
}

static int plan_space(Volume **list, Entry *e, Entry **links, bool fallback) {
    opt.failed = e;
    bool merge_dir = merging(e);
    bool rename = !fallback && e->folder.filesystem == e->original.filesystem;
    Path path;
    strcpy(path, e->dst);
    if (!merge_dir && e->prefix) strcpy(path, existing_prefix(e->prefix)->path);
    else if (!merge_dir) parent_path(path);
    Volume *v = NULL;
    int error = volume_for(list, merge_dir ? e->dest : e->folder, path, &v);
    if (error) return error;
    if (!e->skip && !merge_dir) {
        if (e->prefix) prefix_space(v, e->prefix);
        if (e->backup && e->backup->publication == UNPUBLISHED)
            error = queue_space(v, e->backup, e->backup, links);
        if (!error) error = queue_space(v, e, rename ? NULL : e, links);
        if (error) return error;
    }
    if (opt.dry_run) {
        DisplayPath src, dst, backup;
        const char *action = e->skip ? "skip" : merge_dir ? "merge" :
                             local_link(e) || e->anchor ? "link then remove" : rename ? "rename" : "copy then remove";
        printf("%s: %s '%s' -> '%s' (volume %lu)%s\n", opt.name, action, display(src, e->src), display(dst, e->dst),
               (unsigned long)v->folder.filesystem, !e->dest.filesystem || merge_dir ? "" :
               e->skip ? " [exists]" :
               opt.policy == 'i' ? " [overwrite if confirmed]" : " [replace]");
        if (e->backup) printf("  backup '%s' -> '%s'\n", display(dst, e->dst), display(backup, e->backup->dst));
    }
    if (e->skip) return 0;
    if (merge_dir) {
        for (Entry *c = e->child; c; c = c->next) {
            error = plan_space(list, c, links, false);
            if (error) return error;
        }
        return 0;
    }
    return 0;
}

static int measure_file(Volume *v, Entry *e, bool probe, uint64_t *minimum, uint64_t *estimate) {
    uint64_t size = rounded(e->st.st_size, v->unit);
    if (v->dense || !sparse_probe(e)) {
        *minimum = *estimate = size;
        return 0;
    }
    uint64_t allocated = rounded(bytes(e->st.st_blocks, 512), v->unit);
    *estimate = allocated < size ? allocated : size;
    if (!probe || !allocated) return 0;
    int fd = RETRY(open(e->src, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (fd < 0) return errno;
    uint64_t blocks = 0;
    int error = verify(NULL, fd, e->original);
    if (!error) error = copy_stream(e, fd, MEASURE_BLOCKS, NULL, v->unit, &blocks);
    if (!error) error = verify(NULL, fd, e->original);
    *minimum = *estimate = bytes(blocks, v->unit);
    return finish(fd, error);
}

static void update_peak(uint64_t *peak, uint64_t total, uint64_t released) {
    if (total > released && total - released > *peak) *peak = total - released;
}

static int check_volume(Volume *v) {
    struct statvfs *s = &v->stats;
    uint64_t available = bytes(s->f_bavail, v->unit), free_bytes = bytes(s->f_bfree, v->unit);
    bool probe = (s->f_blocks && v->logical > available) || opt.dry_run || opt.inspecting;
    TransferPeak total = {.inodes = v->directories,
                          .estimated_bytes = v->dense ? 0 : bytes(v->directories, v->unit)};
    TransferPeak peak = total;
    uint64_t released = 0, removed = 0;
    for (Entry *e = v->first; e; e = e->space_next) {
        if (e->stage_root && !e->anchor) {
            uint64_t minimum = 0, estimate = v->dense && S_ISDIR(e->st.st_mode) ? 0 : v->unit;
            if (S_ISREG(e->st.st_mode)) {
                int error = measure_file(v, e, probe, &minimum, &estimate);
                if (error) { opt.failed = e; return error; }
            }
            /* Recovery discards a verified partial file before retrying it. */
            if (opt.inspecting && e->copy.filesystem) {
                struct stat st;
                if (RETRY(lstat(e->tmp, &st))) return errno;
                int error = verify(e->tmp, -1, e->copy);
                if (error) return error;
                released = add_size(released, bytes(st.st_blocks, 512));
                ++removed;
            }
            total.minimum_bytes = add_size(total.minimum_bytes, minimum);
            total.estimated_bytes = add_size(total.estimated_bytes, estimate);
            ++total.inodes;
            update_peak(&peak.minimum_bytes, total.minimum_bytes, released);
            update_peak(&peak.estimated_bytes, total.estimated_bytes, released);
            update_peak(&peak.inodes, total.inodes, removed);
        }
        /* Old bytes are already absent from bavail. Credit a last link only
         * AFTER the temporary file and its backup coexist with the old name.
         * Open descriptors can delay reclamation, so this is optimistic. */
        if (e->reclaim_inode) {
            released = add_size(released, bytes(e->reclaim_blocks, 512));
            ++removed;
        }
    }
    /* Reserve eligibility depends on mount-specific uid/gid settings. */
    bool shortage = (s->f_blocks && peak.minimum_bytes > free_bytes) ||
                    (s->f_files && peak.inodes > s->f_ffree);
    bool risk = s->f_blocks && peak.estimated_bytes > available;
    if (opt.inspecting || opt.dry_run || shortage || risk) {
        FILE *out = opt.inspecting || opt.dry_run ? stdout : stderr;
        DisplayPath shown;
        fprintf(out, "%s: volume %lu '%s': minimum %lu bytes, estimated peak %lu bytes, available ",
                opt.name, (unsigned long)v->folder.filesystem, display(shown, v->path), peak.minimum_bytes, peak.estimated_bytes);
        if (s->f_blocks) fprintf(out, "%lu bytes", available);
        else fprintf(out, "unknown");
        fprintf(out, "; inodes %lu, available ", peak.inodes);
        if (s->f_files) fprintf(out, "%lu", s->f_favail);
        else fprintf(out, "unknown");
        fprintf(out, "%s\n", shortage ? "; no space left on device" : risk ? "; warning: estimated shortage" : "");
    }
    return shortage ? ENOSPC : 0;
}

static int capacity(Operation *plan, int count, Entry *fallback) {
    Volume *list = NULL;
    Entry *links[BUCKETS] = {0};
    int error = 0;
    if (fallback) error = plan_space(&list, fallback, links, true);
    for (int i = 0; !error && i < count; ++i) {
        Entry *head = &plan[i].root;
        if (plan[i].invalid || head->batch != head) continue;
        for (Entry *p = head; p && !error; p = p->batch_next)
            error = plan_space(&list, p, links, false);
    }
    if (!error) {
        for (Volume *v = list; v; v = v->next) {
            int rc = check_volume(v);
            if (rc == ENOSPC && !error) { opt.failed = v->first; error = rc; }
            if (rc && rc != ENOSPC) { error = rc; break; }
        }
    }
    while (list) {
        Volume *next = list->next;
        free(list);
        list = next;
    }
    if (!error) opt.failed = NULL;
    return error;
}

/* The replay array is already in publication order. Charge only entries
 * requiring a fresh inode, using the existing parent of each staging root. */
static int remaining_entry(Volume **list, Entry *e, Entry *root) {
    Path dir;
    strcpy(dir, root->dst);
    parent_path(dir);
    Volume *v;
    int error = volume_for(list, root->folder, dir, &v);
    if (error) return error;
    if (S_ISREG(e->st.st_mode)) {
        if (e->st.st_size < 0) return EIO;
        v->logical = add_size(v->logical, rounded(e->st.st_size, v->unit));
    }
    e->stage_root = root;
    if (v->last) v->last->space_next = e;
    else v->first = e;
    v->last = e;
    return 0;
}

static const char *reason(int error) {
    switch (error) {
    case EAGAIN: return "file or directory changed during transfer";
    case ELOOP: return "unsafe symbolic link in path";
    case ENAMETOOLONG: return "path or name too long";
    case ENOTSUP: return "unsupported file type or replacement";
    case EINVAL: return "same file, descendant or invalid path";
    case ENOSPC: return "no space left on device";
    case EACCES: return "permission denied";
    default: return strerror(error);
    }
}


/* The immutable preorder
 * plan is followed by a checksummed chain of transitions. Never serialize an
 * Entry: its pointers, descriptors and planning indexes are process-local. */

typedef struct {
    uint64_t magic, id, count;
    uint32_t format, record_size, uid, mask;
} MoveHeader;

/* Format 5: the first publication parent may be several levels below
 * the destination, and other records may have different parents. */
typedef struct {
    Path source, target;
    Version source_version, target_version;
} MoveRoots;

typedef struct {
    Path src, dst, tmp;
    struct stat st;
    Version original, folder, source_folder, dest, saved_backup;
    uint32_t parent, root, backup, flags;
} MoveRecord;

enum { MOVE_SKIP = 1, MOVE_COPY_LINKS = 2 };

enum MoveStep {
    CREATED, READY, PUBLISHING, COMMITTED, UNLINKING, UNLINKED,
    DISCARDING, DISCARDED, ABORTING, CANCELLED, CHECKED,
    OWNER_INTENT, MODE_INTENT, TIMES_INTENT, LINKING,
    REDIRECT, CLEANING_OLD, CLEANED_OLD
};
typedef struct {
    Version version;
    uint32_t index, step;
    uint64_t checksum;
} MoveEvent;

typedef struct {
    Entry e;
    unsigned root, end, parent, metadata;
    bool ready, keep, frozen;
} MoveNode;

typedef struct Residue Residue;
struct Residue {
    Path tmp, dst, base;
    Version copy, parent, volume, cleaning, link_parent;
    unsigned index, metadata;
    bool uncertain, partial;
    Residue *next;
};

typedef struct {
    Path dir, path;
    char id[24];
    int lock, fd;
    MoveNode *nodes;
    unsigned count, current;
    uint64_t checksum;
    Version manifest;
    MoveEvent intent;
    bool pending, aborting, irreversible;
    unsigned route;
    Residue *old;
} Journal;

#define MOVE_MAGIC 0x535a504d4f564531ULL
#define MOVE_LIMIT 1000000U
static Journal *writing;

static uint64_t digest(uint64_t hash, const void *bytes, size_t length) {
    const unsigned char *p = bytes;
    while (length--) hash = (hash ^ *p++) * 1099511628211ULL;
    return hash;
}

static int journal_io(int fd, void *data, size_t length, bool save) {
    char *p = data;
    while (length) {
        ssize_t n = RETRY(save ? write(fd, p, length) : read(fd, p, length));
        if (n <= 0) return n ? errno : EIO;
        p += n;
        length -= n;
    }
    return 0;
}

static int journal_close(Journal *j, int error) {
    while (j->old) {
        Residue *r = j->old;
        j->old = r->next;
        free(r);
    }
    free(j->nodes);
    if (j->fd >= 0) error = finish(j->fd, error);
    return j->lock < 0 ? error : finish(j->lock, error);
}

static int recovery_path(Path dir) {
    struct passwd *pw = getpwuid(geteuid());
    if (!pw || !pw->pw_dir || pw->pw_dir[0] != '/') return EACCES;
    int error = absolute(dir, pw->pw_dir);
    return error ? error : append(dir, ".szpont-mv");
}

/* Lock the stable directory inode, not a PID file that survives a crash. */
static int journal_directory(Journal *j, bool create_dir) {
    *j = (Journal){.fd = -1, .lock = -1};
    int error = recovery_path(j->dir);
    if (error) return error;
    if (create_dir) {
        mode_t mask = umask(0077);
        error = mkdir(j->dir, 0700) ? errno : 0;
        umask(mask);
        if (error && error != EEXIST) return error;
    }
    j->lock = RETRY(open(j->dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (j->lock < 0) return errno;
    struct stat st;
    if (fstat(j->lock, &st)) return errno;
    if (st.st_uid != geteuid() || (st.st_mode & 0777) != 0700) return EACCES;
    if (RETRY(flock(j->lock, LOCK_EX | LOCK_NB))) return errno == EAGAIN ? EBUSY : errno;
    if (create_dir) {
        Version home;
        Path parent;
        strcpy(parent, j->dir);
        parent_path(parent);
        error = directory_version(parent, &home);
        if (!error) error = sync_parent(j->dir, home);
    }
    return error;
}

static bool valid_id(const char *id) {
    return strlen(id) == 16 && strspn(id, "0123456789abcdef") == 16;
}

static int journal_path(Journal *j, const char *id) {
    if (!valid_id(id)) return EINVAL;
    strcpy(j->path, j->dir);
    return append(j->path, id);
}

static unsigned node_count(Entry *e) {
    unsigned n = 1 + !!e->backup;
    for (Entry *c = e->child; c && n <= MOVE_LIMIT; c = c->next) n += node_count(c);
    return n;
}

/* Backups precede their replacement and have their own publication point.
 * Descendants of a new directory all share its single guarded rename. */
static int save_plan(Journal *j, Entry *e, unsigned parent, unsigned root, bool skip) {
    int error = 0;
    if (e->backup) error = save_plan(j, e->backup, parent, UINT32_MAX, false);
    if (error) return error;
    unsigned i = j->current++;
    if (root == UINT32_MAX) root = i;
    MoveRecord r = {.st = e->st, .original = e->original, .folder = e->folder,
                    .source_folder = e->source_folder, .dest = e->dest, .parent = parent,
                    .root = root, .backup = e->is_backup, .flags = (skip || e->skip) ? MOVE_SKIP : 0};
    strcpy(r.src, e->src);
    strcpy(r.dst, e->dst);
    if (e->is_backup && e->publication == PUBLISHED) r.saved_backup = e->copy;
    if (!r.flags && !merging(e) && !r.saved_backup.filesystem) {
        if (root == i) {
            char name[48];
            snprintf(name, sizeof(name), ".szp-%s-%u", j->id, i);
            strcpy(r.tmp, e->dst);
            parent_path(r.tmp);
            error = append(r.tmp, name);
            if (!error) error = absent(r.tmp);
        } else {
            strcpy(r.tmp, e->parent->tmp);
            error = append(r.tmp, leaf(e->src));
        }
        if (error) return error;
        strcpy(e->tmp, r.tmp);
    }
    if (e->copy_links) r.flags |= MOVE_COPY_LINKS;
    j->checksum = digest(j->checksum, &r, sizeof(r));
    error = journal_io(j->fd, &r, sizeof(r), true);
    for (Entry *c = e->child; !error && c; c = c->next)
        error = save_plan(j, c, i, merging(e) ? UINT32_MAX : root, r.flags & MOVE_SKIP);
    return error;
}

static int journal_draft(Journal *j, uint64_t *id, Path draft) {
    if (RETRY(getrandom(id, sizeof(*id), 0)) != sizeof(*id)) return EIO;
    snprintf(j->id, sizeof(j->id), "%016lx", (unsigned long)*id);
    int error = journal_path(j, j->id);
    if (error) return error;
    /* A failed initial write must not expose a half-plan as recoverable. */
    strcpy(draft, j->dir);
    char name[32];
    snprintf(name, sizeof(name), ".%s.new", j->id);
    if ((error = append(draft, name))) return error;
    mode_t mask = umask(0077);
    j->fd = RETRY(open(draft, O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW, 0600));
    error = j->fd < 0 ? errno : 0;
    umask(mask);
    return error;
}

static int publish_draft(Journal *j, const char *draft, int error) {
    if (!error && RETRY(fsync(j->fd))) error = errno;
    Version dir, file;
    unsigned long epoch = szpont_tree_epoch();
    if (fversion(j->fd, &file) || fversion(j->lock, &dir)) return error ? error : errno;
    if (error) {
        szpont_publish_tree(draft, NULL, &file, &dir, epoch);
        return error;
    }
    if (szpont_publish_tree(draft, j->path, &file, &dir, epoch)) return errno;
    return RETRY(fsync(j->lock)) ? errno : 0;
}

static int start_plan(Journal *j, Entry *root) {
    MoveHeader h = {.magic = MOVE_MAGIC, .format = opt.source_base.filesystem ? 5 : opt.guarded ? 4 : 3,
                    .record_size = sizeof(MoveRecord),
                    .uid = geteuid(), .mask = opt.mask};
    for (Entry *p = root; p; p = p->batch_next) h.count += node_count(p);
    if (h.count > MOVE_LIMIT) return E2BIG;
    Path draft;
    int error = journal_draft(j, &h.id, draft);
    if (error) return error;
    j->checksum = digest(MOVE_MAGIC, &h, sizeof(h));
    error = journal_io(j->fd, &h, sizeof(h), true);
    if (!error && h.format == 5) {
        MoveRoots roots = {.source_version = opt.source_base, .target_version = opt.base};
        strcpy(roots.source, opt.source_root);
        strcpy(roots.target, opt.base_path);
        j->checksum = digest(j->checksum, &roots, sizeof(roots));
        error = journal_io(j->fd, &roots, sizeof(roots), true);
    }
    for (Entry *p = root; !error && p; p = p->batch_next)
        error = save_plan(j, p, UINT32_MAX, UINT32_MAX, false);
    if (!error) error = journal_io(j->fd, &j->checksum, sizeof(j->checksum), true);
    return publish_draft(j, draft, error);
}

static bool safe_path(const char *p) {
    Path normalized;
    return memchr(p, 0, sizeof(Path)) && p[0] == '/' && p[1] &&
           !absolute(normalized, p) && !strcmp(normalized, p);
}

static int restore_node(Journal *j, unsigned i, MoveRecord *r) {
    if (!safe_path(r->src) || !safe_path(r->dst) || (r->tmp[0] && !safe_path(r->tmp)) ||
        r->root > i || (r->parent != UINT32_MAX && r->parent >= i) ||
        !r->original.filesystem || r->backup > 1 || (r->flags & ~(MOVE_SKIP | MOVE_COPY_LINKS)) ||
        (r->backup && i + 1 == j->count)) return EINVAL;
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e;
    n->root = r->root;
    n->parent = r->parent;
    n->end = i + 1;
    j->nodes[n->root].end = i + 1;
    e->owner = e;
    e->st = r->st;
    e->original = r->original;
    e->source_folder = r->source_folder;
    e->folder = r->folder;
    e->dest = r->dest;
    e->is_backup = r->backup;
    e->skip = n->keep = r->flags & MOVE_SKIP;
    e->copy_links = r->flags & MOVE_COPY_LINKS;
    strcpy(e->src, r->src);
    strcpy(e->dst, r->dst);
    strcpy(e->tmp, r->tmp);
    if (r->parent != UINT32_MAX) {
        e->parent = &j->nodes[r->parent].e;
        if (!S_ISDIR(e->parent->st.st_mode)) return EINVAL;
    }
    if (i && j->nodes[i-1].e.is_backup) e->backup = &j->nodes[i-1].e;
    if (i != n->root) {
        if (!e->parent || j->nodes[n->root].root != n->root) return EINVAL;
        e->previous = &j->nodes[i-1].e;
    }
    if (r->saved_backup.filesystem) {
        if (!e->is_backup) return EINVAL;
        e->copy = r->saved_backup;
        e->publication = PUBLISHED;
        e->durability = DURABLE;
        n->ready = true;
    }
    return 0;
}

static Version *output_parent(MoveNode *n, unsigned i) {
    Entry *p = n->e.parent;
    if (!p) return NULL;
    return n->root == i ? &p->dest : &p->copy;
}

/* The same reducer runs after a barrier and during replay. In particular,
 * unlinking one hard link advances the version of every surviving name. */
static int apply_event(Journal *j, MoveEvent ev) {
    unsigned i = ev.index;
    if (i >= j->count) return EINVAL;
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e;
    Version *parent = output_parent(n, i);
    switch (ev.step) {
    case CLEANING_OLD:
    case CLEANED_OLD: {
        Residue *r = j->old;
        if (!r || r->index != i) return EINVAL;
        if (ev.step == CLEANING_OLD) {
            if (!identical(r->parent, ev.version)) return EINVAL;
            r->cleaning = ev.version;
            break;
        }
        if (r->cleaning.filesystem) {
            for (Residue *p = r->next; p; p = p->next)
                if (identical(p->copy, r->parent) || identical(p->copy, r->copy))
                    p->copy.changes += 1 + !!r->link_parent.filesystem;
            for (unsigned k = 0; k < j->count; ++k)
                if (identical(j->nodes[k].e.copy, r->copy))
                    j->nodes[k].e.copy.changes += 1 + !!r->link_parent.filesystem;
        }
        j->old = r->next;
        free(r);
        break;
    }
    case CREATED:
        e->copy = ev.version;
        if (parent) ++parent->changes;
        break;
    case READY:
        if (j->pending) {
            if (j->intent.step != LINKING || j->intent.index != i) return EINVAL;
            Version prior = local_link(e) ? e->original : e->anchor->copy;
            if (!identical(prior, ev.version) || ev.version.changes != prior.changes + 1) return EINVAL;
            if (local_link(e)) e->original = ev.version;
            else e->owner = e->anchor;
            j->pending = false;
        } else if (S_ISREG(e->st.st_mode) && !e->copy.filesystem) {
            /* Legacy journals recorded intra-tree links with READY alone. */
            for (Entry *p = e->previous; p; p = p->previous)
                if (identical(p->owner->copy, ev.version)) { e->owner = p->owner; break; }
            if (e->owner == e) return EINVAL;
        }
        if (!e->copy.filesystem && parent) ++parent->changes;
        e->owner->copy = ev.version;
        n->ready = true;
        n->metadata = 0;
        break;
    case LINKING:
        if ((!local_link(e) && (!e->anchor || !e->anchor->copy.filesystem)) || e->copy.filesystem || n->ready)
            return EINVAL;
        /* fall through */
    case PUBLISHING:
    case UNLINKING:
    case DISCARDING:
        if (j->pending) return EINVAL;
        j->pending = true;
        j->intent = ev;
        break;
    case COMMITTED:
        if (!j->pending || j->intent.step != PUBLISHING || j->intent.index != i) return EINVAL;
        if (parent) *parent = ev.version;
        e->publication = PUBLISHED;
        e->durability = DURABLE;
        if (!e->is_backup) j->irreversible = true;
        j->pending = false;
        break;
    case UNLINKED:
        if (!j->pending || j->intent.step != UNLINKING || j->intent.index != i) return EINVAL;
        e->removal = REMOVAL_SYNCED;
        if (identical(e->copy, e->original)) ++e->copy.changes;
        if (n->parent != UINT32_MAX) ++j->nodes[n->parent].e.original.changes;
        if (S_ISREG(e->st.st_mode) && e->st.st_nlink > 1)
            for (unsigned k = 0; k < j->count; ++k) {
                Entry *alias = &j->nodes[k].e;
                if (alias->removal != REMOVAL_SYNCED && !alias->is_backup && identical(alias->original, e->original))
                    ++alias->original.changes;
            }
        j->irreversible = true;
        j->pending = false;
        break;
    case DISCARDED:
        if (!j->pending || j->intent.step != DISCARDING || j->intent.index != i) return EINVAL;
        if (parent) ++parent->changes;
        if (e->owner != e) ++e->owner->copy.changes;
        if (identical(e->copy, e->original)) ++e->original.changes;
        e->owner = e;
        e->copy = (Version){0};
        e->publication = UNPUBLISHED;
        n->ready = j->pending = false;
        n->metadata = 0;
        break;
    case ABORTING:
        j->aborting = true;
        break;
    case CANCELLED:
        if (!j->pending || j->intent.index != i) return EINVAL;
        j->pending = false;
        break;
    case OWNER_INTENT:
    case MODE_INTENT:
    case TIMES_INTENT:
    case CHECKED:
        if (!identical(ev.version, e->copy)) return EINVAL;
        e->copy = ev.version;
        n->metadata = ev.step;
        break;
    default: return EINVAL;
    }
    return 0;
}

static int log_step(Journal *j, unsigned i, enum MoveStep step, Version v) {
    MoveEvent ev = {.index = i, .step = step, .version = v};
    if (opt.inspecting) return apply_event(j, ev);
    ev.checksum = digest(j->checksum, &ev, sizeof(ev));
    int error = verify(j->path, -1, j->manifest);
    if (error) return error;
    ssize_t written = RETRY(write(j->fd, &ev, sizeof(ev)));
    if (written != sizeof(ev)) return written < 0 ? errno : EIO;
    ++j->manifest.changes;
    if (RETRY(fsync(j->fd))) return errno;
    if ((error = verify(j->path, -1, j->manifest))) return error;
    j->checksum = ev.checksum;
    return apply_event(j, ev);
}

static int record_creation(Entry *e) {
    if (!writing) return 0;
    return log_step(writing, writing->current, CREATED, e->copy);
}

static int record_metadata(Entry *e, enum MetadataStep step) {
    if (!writing) return 0;
    enum MoveStep intent = step == SET_OWNER ? OWNER_INTENT : step == SET_MODE ? MODE_INTENT : TIMES_INTENT;
    return log_step(writing, writing->current, intent, e->copy);
}

static int read_redirect(Journal *j, uint64_t *size, uint64_t limit);

static int load_plan(Journal *j) {
    struct stat st;
    if (fversion(j->fd, &j->manifest) || fstat(j->fd, &st)) return errno;
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) || st.st_nlink != 1)
        return EACCES;
    if (RETRY(lseek(j->fd, 0, SEEK_SET)) < 0) return errno;
    MoveHeader h;
    int error = journal_io(j->fd, &h, sizeof(h), false);
    if (error) return error;
    snprintf(j->id, sizeof(j->id), "%016lx", (unsigned long)h.id);
    if (h.magic != MOVE_MAGIC || !h.format || h.format > 5 || h.record_size != sizeof(MoveRecord) ||
        h.uid != geteuid() || !h.count || h.count > MOVE_LIMIT || strcmp(j->id, leaf(j->path)))
        return EINVAL;
    uint64_t size = sizeof(h) + h.count * sizeof(MoveRecord) + sizeof(uint64_t);
    if (h.format == 5) size += sizeof(MoveRoots);
    if (st.st_size < 0 || (uint64_t)st.st_size < size) return EINVAL;
    j->count = h.count;
    j->nodes = calloc(j->count, sizeof(*j->nodes));
    if (!j->nodes) return ENOMEM;
    j->checksum = digest(MOVE_MAGIC, &h, sizeof(h));
    MoveRoots roots = {0};
    if (h.format == 5) {
        error = journal_io(j->fd, &roots, sizeof(roots), false);
        if (error) return error;
        j->checksum = digest(j->checksum, &roots, sizeof(roots));
    }
    opt.mask = h.mask;
    Entry *links[BUCKETS] = {0};
    for (unsigned i = 0; i < j->count; ++i) {
        MoveRecord r;
        error = journal_io(j->fd, &r, sizeof(r), false);
        if (error) return error;
        j->checksum = digest(j->checksum, &r, sizeof(r));
        if ((error = restore_node(j, i, &r))) return error;
        Entry *e = &j->nodes[i].e;
        e->anchor = index_link(links, e, &j->nodes[r.root].e);
        if (e->skip)
            for (unsigned k = r.parent; k != UINT32_MAX; k = j->nodes[k].parent) j->nodes[k].keep = true;
    }
    for (unsigned i = j->count; i-- > 0;) {
        MoveNode *n = &j->nodes[i];
        if (n->root != i && j->nodes[n->parent].end < n->end) j->nodes[n->parent].end = n->end;
    }
    uint64_t checksum;
    error = journal_io(j->fd, &checksum, sizeof(checksum), false);
    if (error || checksum != j->checksum) return EIO;
    if (h.format == 5) {
        if ((!safe_path(roots.source) && memcmp(roots.source, "/", 2)) ||
            (!safe_path(roots.target) && memcmp(roots.target, "/", 2)) ||
            !roots.source_version.filesystem || !roots.target_version.filesystem) return EINVAL;
        if (opt.guarded && (!identical(opt.base, roots.target_version) ||
                            !identical(opt.source_base, roots.source_version))) return EAGAIN;
        strcpy(opt.source_root, roots.source);
        strcpy(opt.base_path, roots.target);
        opt.source_base = roots.source_version;
        opt.base = roots.target_version;
    } else if (!(h.format & 1)) {
        /* Older list formats published directly under the selected base. */
        Entry *first = &j->nodes[0].e;
        if (!first->folder.filesystem || first->parent) return EINVAL;
        if (opt.guarded && !identical(opt.base, first->folder)) return EAGAIN;
        opt.base = first->folder;
        strcpy(opt.base_path, first->dst);
        parent_path(opt.base_path);
    }
    if (h.format != 5) opt.source_base = (Version){0};
    opt.guarded = h.format == 5 || !(h.format & 1);
    while (size < (uint64_t)st.st_size) {
        MoveEvent ev;
        error = journal_io(j->fd, &ev, sizeof(ev), false);
        if (error) return error;
        checksum = ev.checksum;
        ev.checksum = 0;
        if (checksum != digest(j->checksum, &ev, sizeof(ev))) return EIO;
        j->checksum = checksum;
        size += sizeof(ev);
        if (ev.step == REDIRECT) error = read_redirect(j, &size, st.st_size);
        else error = apply_event(j, ev);
        if (error) return error;
    }
    return verify(j->path, -1, j->manifest);
}

static const char *discard_path(Entry *e) {
    return e->is_backup && e->publication == PUBLISHED ? e->dst : e->tmp;
}

static const char *anchor_path(const Entry *e) {
    if (local_link(e)) return e->src;
    Entry *a = e->anchor;
    return a->stage_root->publication == PUBLISHED ? a->dst : a->tmp;
}

/* A durable intent spans exactly one namespace operation. Resolve its two
 * possible outcomes before making any new change. A missing name alone is
 * never evidence that this process removed or published it. */
static int settle(Journal *j) {
    if (!j->pending) return 0;
    unsigned i = j->intent.index;
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e;
    Version parent = j->intent.version, now;
    bool rename = j->intent.step == PUBLISHING;
    bool source = j->intent.step == UNLINKING;
    const char *path = source ? e->src : rename ? e->tmp : discard_path(e);
    unsigned long epoch = szpont_tree_epoch();
    int error = bound_parent(path, parent, &now);
    if (error) return error;
    bool unchanged = now.changes == parent.changes;
    if (j->intent.step == LINKING) {
        Version linked = local_link(e) ? e->original : e->anchor->copy;
        if (!unchanged) {
            if (now.changes != parent.changes + 1) return EAGAIN;
            ++linked.changes;
        }
        error = verify(anchor_path(e), -1, linked);
        if (!error) error = unchanged ? absent(path) : verify(path, -1, linked);
        if (error || epoch != szpont_tree_epoch()) return error ? error : EAGAIN;
        if (!unchanged && !opt.inspecting && (error = sync_parent(path, parent))) return error;
        return log_step(j, i, unchanged ? CANCELLED : READY, linked);
    }
    Entry *last = &j->nodes[n->end-1].e;
    if (rename) {
        error = check_names(e, last, true);
        unchanged = error != 0;
        if (unchanged) error = check_names(e, last, false);
        /* A replacement on initramfs accounts separately for detaching
         * the previous entry. Never absorb unrelated merge edits. */
        if (e->parent && now.changes != parent.changes + !unchanged &&
            (unchanged || !e->dest.filesystem || now.changes != parent.changes + 2)) return EAGAIN;
    } else if (unchanged) error = verify(path, -1, source ? e->original : e->owner->copy);
    else if (now.changes != parent.changes + 1) return EAGAIN;
    else error = absent(path);
    if (error || epoch != szpont_tree_epoch()) return error ? error : EAGAIN;
    if (unchanged) return log_step(j, i, CANCELLED, parent);
    if (!opt.inspecting) error = sync_parent(path, parent);
    if (error) return error;
    return log_step(j, i, rename ? COMMITTED : source ? UNLINKED : DISCARDED, now);
}

/* Only the single recorded metadata operation may advance this counter. */
static int recover_metadata(Entry *e, unsigned step, Version *version) {
    Version now;
    struct stat st;
    if (szpont_lversion(e->tmp, &now) || lstat(e->tmp, &st)) return errno;
    if (!identical(now, e->copy)) return EAGAIN;
    *version = now;
    if (now.changes == e->copy.changes) return 0;
    if (now.changes != e->copy.changes + 1) return EAGAIN;
    switch (step) {
    case OWNER_INTENT:
        if (st.st_uid != e->st.st_uid || st.st_gid != e->st.st_gid) return EAGAIN;
        break;
    case MODE_INTENT: {
        bool preserve = !e->is_backup;
        mode_t mode = e->is_backup ? 0600 : e->st.st_mode & (preserve ? 07777 : (0777 & ~opt.mask));
        if (preserve && geteuid() && (st.st_uid != e->st.st_uid || st.st_gid != e->st.st_gid)) mode &= ~(S_ISUID | S_ISGID);
        if ((st.st_mode & 07777) != mode) return EAGAIN;
        break;
    }
    case TIMES_INTENT:
        if (st.st_mtime != e->st.st_mtime || (st.st_mtim.tv_nsec && st.st_mtim.tv_nsec != e->st.st_mtim.tv_nsec))
            return EAGAIN;
        break;
    default: return EAGAIN;
    }
    return 0;
}

/* Only an exclusive, journaled inode may be retried. Compare a killed
 * writer's prefix and replay its sparse write count before cleanup. */
static int recover_prefix(Entry *e, bool metadata, Version *version) {
    int in = RETRY(open(e->src, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (in < 0) return errno;
    int out = RETRY(open(e->tmp, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (out < 0) return finish(in, errno);
    struct stat st;
    Version now;
    int error = verify(NULL, in, e->original);
    if (!error && (fversion(out, &now) || fstat(out, &st))) error = errno;
    if (!error && (!identical(now, e->copy) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
                   st.st_size < 0 || st.st_size > e->st.st_size)) error = EAGAIN;
    if (!error) error = compare_bytes(in, out, st.st_size, true);
    uint64_t changes = 0;
    if (!error && !metadata && st.st_size)
        error = copy_stream(e, in, REPLAY_PREFIX, NULL, st.st_size, &changes);
    if (!error && now.changes != e->copy.changes + changes) error = EAGAIN;
    if (!error) error = verify(NULL, in, e->original);
    if (!error) error = verify(NULL, out, now);
    if (!error) *version = now;
    return finish(out, finish(in, error));
}

static int project_source(Journal *j, unsigned i) {
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e;
    if (e->is_backup || e->skip) return 0;
    if (!contains(opt.source_root, e->src) || !strcmp(opt.source_root, e->src)) return EINVAL;
    if (e->removal == REMOVAL_SYNCED) return absent(e->src);
    Path parent;
    strcpy(parent, e->src);
    parent_path(parent);
    Version expected = n->parent == UINT32_MAX ? e->source_folder : j->nodes[n->parent].e.original;
    int error = pinned_directory(parent, expected);
    return error ? error : check_source(e);
}

static int check_move_entry(Journal *j, unsigned i, const char **problem) {
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e, *root = &j->nodes[n->root].e;
    Version now;
    if (n->frozen) {
        *problem = e->src;
        return project_source(j, i);
    }
    *problem = e->dst;
    int error = n->root == i ? check_route(e) : 0;
    if (error) return error;
    *problem = e->src;
    if (!e->is_backup)
        error = e->removal == REMOVAL_SYNCED ? absent(e->src) : verify(e->src, -1, e->original);
    if (!error && !e->parent) error = bound_parent(e->src, e->source_folder, &now);
    if (error) return error;
    *problem = e->dst;
    if (n->root == i && (error = bound_parent(e->dst, e->folder, &now))) return error;
    if (root->publication == PUBLISHED) {
        error = verify(e->dst, -1, e->owner->copy);
        if (error || root != e || !e->tmp[0]) return error;
        *problem = e->tmp;
        return absent(e->tmp);
    }
    if (root == e) error = e->dest.filesystem ? verify(e->dst, -1, e->dest) : absent(e->dst);
    if (error || !e->tmp[0]) return error;
    *problem = e->tmp;
    return e->owner->copy.filesystem ? verify(e->tmp, -1, e->owner->copy) : absent(e->tmp);
}

static int check_move(Journal *j) {
    int error = verify(j->path, -1, j->manifest);
    const char *problem;
    for (unsigned i = 0; !error && i < j->count; ++i) error = check_move_entry(j, i, &problem);
    return error;
}

static int frozen_copy(Journal *j, unsigned i) {
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e, *root = &j->nodes[n->root].e;
    if (S_ISDIR(e->st.st_mode)) {
        bool children = false;
        for (unsigned k = i + 1; k < j->count; ++k)
            if (j->nodes[k].parent == i && !j->nodes[k].e.is_backup) {
                children = true;
                if (j->nodes[k].e.removal != REMOVAL_SYNCED) return EBUSY;
            }
        if (merging(e)) return children ? 0 : pinned_directory(e->dst, e->dest);
    }
    Path dir;
    strcpy(dir, root->dst);
    parent_path(dir);
    int error = pinned_directory(dir, root->folder);
    for (Entry *p = e->parent; !error && p && !merging(p); p = p->parent)
        error = verify(p->dst, -1, p->copy);
    if (!error) error = verify(e->dst, -1, e->owner->copy);
    return error;
}

static int remove_node(Journal *j, unsigned i, bool source) {
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e;
    Entry *root = &j->nodes[n->root].e;
    if (source && !merging(root) && (root->publication != PUBLISHED || root->durability != DURABLE)) return EIO;
    const char *path = source ? e->src : discard_path(e);
    Version expected = source ? (e->parent ? e->parent->original : e->source_folder) :
                       e->parent ? *output_parent(n, i) : e->folder;
    Version parent;
    int error = bound_parent(path, expected, &parent);
    if (error) return error;
    if (e->parent && parent.changes != expected.changes) return EAGAIN;
    error = log_step(j, i, source ? UNLINKING : DISCARDING, parent);
    if (error) return error;
    unsigned long epoch = szpont_tree_epoch();
    error = check_move(j);
    if (!error && n->frozen) error = frozen_copy(j, i);
    if (error) return error;
    Version *v = source ? &e->original : &e->owner->copy;
    if (szpont_publish_tree(path, NULL, v, &parent, epoch)) return errno;
    return settle(j);
}

static int stage_link(Journal *j, unsigned i) {
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e;
    Version parent, expected = e->parent ? *output_parent(n, i) : e->folder;
    int error = bound_parent(e->tmp, expected, &parent);
    if (error || (e->parent && parent.changes != expected.changes)) return error ? error : EAGAIN;
    if ((error = log_step(j, i, LINKING, parent))) return error;
    if ((error = check_move(j))) return error;
    /* Never retry an ambiguous link: the parent and both names must agree
     * on exactly one new reference, including after a crash before READY. */
    int failure = link(anchor_path(e), e->tmp) ? errno : 0;
    if ((error = settle(j))) return error;
    return n->ready ? 0 : failure ? failure : EIO;
}

static int stage_node(Journal *j, unsigned i) {
    MoveNode *n = &j->nodes[i];
    Entry *e = &n->e;
    if (n->ready) return 0;
    int error = verify(e->src, -1, e->original);
    if (error) return error;
    if (e->copy.filesystem && S_ISREG(e->st.st_mode)) {
        error = remove_node(j, i, false);
        if (error) return error;
    }
    if (!e->copy.filesystem) {
        if (e->anchor || local_link(e)) return stage_link(j, i);
        if (e->parent) {
            Version now, expected = *output_parent(n, i);
            error = bound_parent(e->tmp, expected, &now);
            if (error || now.changes != expected.changes) return error ? error : EAGAIN;
        }
        writing = j;
        j->current = i;
        error = create(e);
        writing = NULL;
        if (error) return error;
        /* Regular files are registered by copy_bytes before the first write. */
        if (S_ISDIR(e->st.st_mode)) {
            error = log_step(j, i, CREATED, e->copy);
            if (error) return error;
        } else if (S_ISLNK(e->st.st_mode)) {
            Version v = e->copy;
            e->copy = (Version){0};
            return log_step(j, i, READY, v);
        }
    }
    if (S_ISDIR(e->st.st_mode)) {
        for (unsigned k = i + 1; k < n->end; k = j->nodes[k].end) {
            error = stage_node(j, k);
            if (error) return error;
        }
        int fd = RETRY(open(e->tmp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
        if (fd < 0) return errno;
        writing = j;
        j->current = i;
        error = finish(fd, finalize(e, fd));
        writing = NULL;
        if (error) return error;
    }
    return log_step(j, i, READY, e->owner->copy);
}

static int publish_node(Journal *j, unsigned i) {
    Entry *e = &j->nodes[i].e;
    int error = stage_node(j, i);
    if (!error) error = sync_parent(e->tmp, e->folder);
    Version parent;
    if (!error) error = bound_parent(e->tmp, e->folder, &parent);
    if (!error) error = log_step(j, i, PUBLISHING, parent);
    if (error) return error;
    unsigned long epoch = szpont_tree_epoch();
    error = check_move(j);
    if (error) return error;
    Version *copy = &e->owner->copy;
    int rc;
    if (!e->dest.filesystem) rc = szpont_publish_tree(e->tmp, e->dst, copy, &parent, epoch);
    else if (e->owner != e || local_link(e)) rc = szpont_publish_link(e->tmp, e->dst, copy, &e->dest, &parent, epoch);
    else rc = szpont_publish_sibling(e->tmp, e->dst, copy, &e->dest, &parent, epoch);
    if (rc) return errno;
    error = settle(j);
    return error ? error : e->publication == PUBLISHED ? 0 : EIO;
}

static int finish_plan(Journal *j) {
    Version dir;
    unsigned long epoch = szpont_tree_epoch();
    int error = check_move(j);
    if (error) return error;
    if (fversion(j->lock, &dir)) return errno;
    if (szpont_publish_tree(j->path, NULL, &j->manifest, &dir, epoch)) return errno;
    return RETRY(fsync(j->lock)) ? errno : 0;
}

static int move_partial(Journal *j, unsigned i) {
    int error = 0;
    MoveNode *n = &j->nodes[i];
    Version now;
    if (n->metadata) {
        error = recover_metadata(&n->e, n->metadata, &now);
        if (!error && now.changes != n->e.copy.changes) error = log_step(j, i, CHECKED, now);
        if (error) return error;
    }
    if (!n->ready && n->e.copy.filesystem && S_ISREG(n->e.st.st_mode)) {
        error = recover_prefix(&n->e, n->metadata != 0, &now);
        if (!error) error = log_step(j, i, CHECKED, now);
        if (error) return error;
    }
    return 0;
}

/* Compare through the published names, including on replay. The subsequent
 * epoch-guarded check_move pins these versions through each unlink. */
static int verify_published(Entry *e) {
    if (S_ISDIR(e->st.st_mode)) return 0;
    if (S_ISLNK(e->st.st_mode)) {
        Path src, dst;
        ssize_t a = RETRY(readlink(e->src, src, sizeof(src)));
        if (a < 0) return errno;
        ssize_t b = RETRY(readlink(e->dst, dst, sizeof(dst)));
        if (b < 0) return errno;
        return a == b && a == e->st.st_size && a < (ssize_t)sizeof(src) && !memcmp(src, dst, a) ? 0 : EIO;
    }
    int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK;
    int in = RETRY(open(e->src, flags));
    if (in < 0) return errno;
    int out = RETRY(open(e->dst, flags));
    if (out < 0) return finish(in, errno);
    int error = verify(NULL, in, e->original);
    if (!error) error = verify(NULL, out, e->owner->copy);
    struct stat st;
    if (!error && RETRY(fstat(out, &st))) error = errno;
    if (!error && (!S_ISREG(st.st_mode) || st.st_size != e->st.st_size)) error = EIO;
    if (!error) error = compare_bytes(in, out, st.st_size, false);
    return finish(in, finish(out, error));
}

static int run_plan(Journal *j, bool abort_move) {
    int error = 0;
    if (opt.source_base.filesystem) {
        error = pinned_directory(opt.source_root, opt.source_base);
        if (!error) error = pinned_directory(opt.base_path, opt.base);
        if (error) return error;
    }
    error = settle(j);
    if (error) return error;
    if (abort_move && j->irreversible) {
        fprintf(stderr, "mv: already published or removing sources; finish recovery with mv --resume %s\n", j->id);
        return EBUSY;
    }
    for (unsigned i = 0; i < j->count; ++i) {
        if (!j->nodes[i].frozen && (error = move_partial(j, i))) return error;
    }
    error = check_move(j);
    if (error) return error;
    if (abort_move && !j->aborting) {
        error = log_step(j, 0, ABORTING, (Version){0});
        if (error) return error;
    }
    if (j->aborting) {
        for (unsigned i = j->count; i-- > 0;) {
            Entry *e = &j->nodes[i].e;
            if (e->owner->copy.filesystem && (error = remove_node(j, i, false))) return error;
        }
        return finish_plan(j);
    }
    /* No source is removed until every publication point of a merge is
     * durable. Existing directories retain their own metadata and contents. */
    for (unsigned i = 0; i < j->count; i = j->nodes[i].end) {
        Entry *e = &j->nodes[i].e;
        if (j->nodes[i].frozen || e->skip || merging(e) || e->publication == PUBLISHED) continue;
        error = publish_node(j, i);
        if (error) return error;
    }
    if (opt.source_base.filesystem) {
        if ((error = check_move(j))) return error;
        for (unsigned i = 0; i < j->count; ++i) {
            MoveNode *n = &j->nodes[i];
            if (n->frozen || n->keep || n->e.is_backup || n->e.removal == REMOVAL_SYNCED) continue;
            Entry *root = &j->nodes[n->root].e;
            if (merging(root)) continue;
            if (root->publication != PUBLISHED || root->durability != DURABLE) return EIO;
            if ((error = verify_published(&n->e))) return error;
        }
    }
    int deferred = 0;
    for (unsigned i = j->count; i-- > 0;) {
        MoveNode *n = &j->nodes[i];
        if (n->keep || n->e.is_backup || n->e.removal == REMOVAL_SYNCED) continue;
        if (n->frozen) {
            error = frozen_copy(j, i);
            if (!error && !merging(&n->e)) error = verify_published(&n->e);
            if (error) {
                DisplayPath path;
                fprintf(stderr, "mv: retained source; recheck '%s': %s\n", display(path, n->e.dst), reason(error));
                deferred = error;
                continue;
            }
        }
        if ((error = remove_node(j, i, true))) return error;
    }
    if (j->old) fprintf(stderr, "mv: old destination pending; use mv --cleanup-old %s\n", j->id);
    if (deferred || j->old) return deferred ? deferred : EBUSY;
    return finish_plan(j);
}

/* Project replay state back onto the original preorder plan. Merge roots
 * have no publication event of their own; report their children separately. */
static unsigned move_status(Journal *j, Entry *e, unsigned i, bool complete) {
    if (e->backup) i = move_status(j, e->backup, i, complete);
    MoveNode *n = &j->nodes[i];
    e->started = e->started || n->ready || n->e.copy.filesystem || merging(e);
    e->publication = n->e.publication;
    e->removal = n->e.removal;
    e->durability = complete && merging(e) ? DURABLE : n->e.durability;
    if (j->pending && j->intent.index == i) {
        if (j->intent.step == PUBLISHING) e->publication = AMBIGUOUS;
        if (j->intent.step == UNLINKING) e->removal = REMOVAL_UNKNOWN;
    }
    ++i;
    for (Entry *c = e->child; c; c = c->next) {
        i = move_status(j, c, i, complete);
        if (e->removal == RETAINED && c->removal != RETAINED) e->removal = PARTIAL;
    }
    return i;
}

static int journal_move(Entry *root) {
    Journal j;
    Version base = opt.base;
    Path base_path;
    strcpy(base_path, opt.base_path);
    int error = journal_directory(&j, true);
    for (Entry *p = root; !error && p; p = p->batch_next)
        if (overlaps(p->src, j.dir) || overlaps(p->dst, j.dir)) error = EINVAL;
    if (!error) error = start_plan(&j, root);
    if (!error && opt.guarded && !opt.source_base.filesystem && root->parent) opt.base = root->folder;
    if (!error) error = load_plan(&j);
    if (!error && j.count != j.current) error = EINVAL;
    if (!error) {
        error = run_plan(&j, false);
        unsigned i = 0;
        for (Entry *p = root; p; p = p->batch_next) i = move_status(&j, p, i, !error);
    }
    if (error && j.fd >= 0 && absent(j.path) == EAGAIN) {
        DisplayPath src, dst;
        fprintf(stderr, "mv: pending %s: '%s' -> '%s'; use mv --resume %s\n", j.id,
                display(src, root->src), display(dst, root->dst), j.id);
    }
    opt.base = base;
    strcpy(opt.base_path, base_path);
    return journal_close(&j, error);
}

static int open_plan(Journal *j, const char *id, bool list) {
    int error = journal_path(j, id);
    if (error) return error;
    j->fd = RETRY(open(j->path, (list ? O_RDONLY : O_RDWR) | O_NOFOLLOW | O_NONBLOCK));
    if (j->fd < 0) return errno;
    return load_plan(j);
}

static int list_plans(Journal *j) {
    DIR *dir = opendir(j->dir);
    if (!dir) return errno;
    int error = 0;
    for (;;) {
        errno = 0;
        struct dirent *d = readdir(dir);
        if (!d) {
            if (errno == EINTR) continue;
            if (errno) error = errno;
            break;
        }
        if (!valid_id(d->d_name)) continue;
        Journal item = {.fd = -1, .lock = -1};
        strcpy(item.dir, j->dir);
        opt.guarded = false; /* Each pending move has its own base. */
        int rc = open_plan(&item, d->d_name, true);
        if (rc) printf("%s\tunreadable or corrupt manifest\n", d->d_name);
        else {
            DisplayPath src, dst;
            Entry *root = &item.nodes[item.nodes[0].e.is_backup].e;
            printf("%s\t%s\t%s -> %s\n", item.id, item.aborting ? "aborting" :
                   item.pending ? "unconfirmed" : item.old ? "old destination pending" :
                   item.route ? "redirected" : item.irreversible ? "published" : "staging",
                   display(src, root->src), display(dst, root->dst));
        }
        rc = journal_close(&item, rc);
        if (rc) error = rc;
    }
    if (closedir(dir) && !error) error = errno;
    return error;
}

static int remaining_space(Volume *list, int error) {
    printf("remaining staging space:%s\n", !list && !error ? " 0 bytes, 0 inodes" : "");
    while (list) {
        Volume *next = list->next;
        int rc = check_volume(list);
        if (!error) error = rc;
        free(list);
        list = next;
    }
    if (error) printf("space check: %s\n", reason(error));
    return error;
}

#include "mv_retarget.h"

static int inspect_move(Journal *j) {
    unsigned long epoch = szpont_tree_epoch();
    printf("mv: %s (%s)\n", j->id, j->aborting ? "aborting" : "move");
    if (opt.source_base.filesystem) {
        DisplayPath src, dst;
        printf("roots: '%s' -> '%s'\n", display(src, opt.source_root), display(dst, opt.base_path));
    }
    /* settle and move_partial project transitions onto the in-memory
     * plan. No publication, source removal or journal append is attempted. */
    show_residues(j);
    int conflict = opt.source_base.filesystem && j->pending && j->intent.step == PUBLISHING ? EAGAIN : settle(j);
    if (conflict) printf("namespace conflict: %s\n", reason(conflict));
    Volume *list = NULL;
    int space = 0;
    for (unsigned i = 0; i < j->count; ++i) {
        MoveNode *n = &j->nodes[i];
        Entry *e = &n->e, *root = &j->nodes[n->root].e;
        bool published = root->publication == PUBLISHED;
        bool uncertain = j->pending && j->nodes[j->intent.index].root == n->root;
        int error = uncertain ? EAGAIN : n->frozen ? 0 : move_partial(j, i);
        const char *problem = NULL;
        if (!error) error = check_move_entry(j, i, &problem);
        if (!error && opt.source_base.filesystem && published && !n->keep && !e->is_backup &&
            e->removal != REMOVAL_SYNCED) {
            problem = e->dst;
            if (n->frozen && !S_ISDIR(e->st.st_mode)) error = frozen_copy(j, i);
            if (!error) error = verify_published(e);
        }
        DisplayPath src, dst;
        const char *state = uncertain ? "unconfirmed" : e->skip ? "skipped" :
            published ? "published" : merging(e) ? "merge" : n->frozen ? "superseded" :
            j->aborting ? (e->owner->copy.filesystem ? "cleanup pending" : "not staged") :
            n->ready ? "pending (staged)" :
            e->copy.filesystem ? "pending (partial)" : "pending";
        const char *source = e->is_backup ? "backup" : e->removal == REMOVAL_SYNCED ? "source removed" :
            n->keep || j->aborting ? "source retained" : "source removal pending";
        printf("%s, %s\t%s -> %s\n", state, source, display(src, e->src), display(dst, e->dst));
        if (error) {
            DisplayPath path;
            printf("  conflict: %s: %s\n", problem ? display(path, problem) :
                   uncertain ? "namespace intent" : "partial stage", reason(error));
            conflict = error;
        }
        if (n->frozen || j->aborting || published || !e->tmp[0] || e->skip) continue;
        if (e->anchor || local_link(e)) continue;
        if (n->ready || (e->copy.filesystem && S_ISDIR(e->st.st_mode))) continue;
        int rc = remaining_entry(&list, e, root);
        if (rc) space = rc;
    }
    space = remaining_space(list, space);
    if (verify(j->path, -1, j->manifest) || epoch != szpont_tree_epoch()) {
        printf("conflict: state changed during inspection\n");
        conflict = EAGAIN;
    }
    printf("resume: %s; abort: %s\n", conflict || space || j->aborting ? "no" : "yes",
           j->irreversible ? "no (publication or source removal committed)" : conflict ? "no" : "yes");
    return 0;
}

static int move_recovery(MoveRecovery action, const char *id) {
    opt.name = "mv";
    Journal j;
    int error = journal_directory(&j, false);
    if (action == MOVE_LIST) {
        if (!error) error = list_plans(&j);
        else if (error == ENOENT) error = 0;
    } else if (!error) {
        opt.inspecting = action == MOVE_INSPECT;
        error = open_plan(&j, id, opt.inspecting);
        if (!error && opt.inspecting) error = inspect_move(&j);
        else if (!error) {
            if (RETRY(fsync(j.fd)) || RETRY(fsync(j.lock))) error = errno;
            else error = run_plan(&j, action == MOVE_ABORT);
        }
    }
    error = journal_close(&j, error);
    if (error) fprintf(stderr, "mv: recovery %s: %s\n", id ? id : "list", reason(error));
    return error ? 1 : 0;
}

static void report(const Entry *e) {
    DisplayPath src, dst;
    if (e->backup && e->backup->started) {
        const Entry *b = e->backup;
        const char *status = b->publication == AMBIGUOUS ? "publication uncertain" :
                             b->publication == UNPUBLISHED ? "not published" :
                             b->durability == DURABLE ? "saved" : "published; durability not confirmed";
        fprintf(stderr, "%s: backup '%s': %s\n", opt.name, display(dst, b->dst), status);
    }
    const char *state;
    if (e->skip) state = "skipped";
    else if (!e->started) state = "not started";
    else if (merging(e)) {
        for (const Entry *c = e->child; c; c = c->next) report(c);
        state = e->durability == DURABLE ? "merge completed" : "merge incomplete";
        if (e->removal == REMOVAL_SYNCED) state = "merged; source removed";
        else if (e->removal == REMOVAL_UNKNOWN) state = "merged; source removal uncertain";
    }
    else if (e->publication == AMBIGUOUS) {
        if (e->removal == PARTIAL) state = "publication uncertain; source partly removed";
        else if (e->removal == REMOVED) state = "publication uncertain; source removed";
        else state = "publication uncertain; check both paths";
    }
    else if (e->publication == PUBLISHED) {
        if (e->removal == REMOVAL_SYNCED) state = "moved";
        else if (e->removal == REMOVED) state = "moved; durability not confirmed";
        else if (e->removal == PARTIAL) state = "published; source partly removed";
        else if (e->removal == REMOVAL_UNKNOWN) state = "published; source removal uncertain";
        else if (e->durability != DURABLE) state = "published; durability not confirmed; source retained";
        else state = "published; source removal not completed";
    }
    else state = "not published";
    fprintf(stderr, "%s: '%s' -> '%s': %s\n", opt.name, display(src, e->src), display(dst, e->dst), state);
}

/* A list names entries below the source base, never the base itself.
 * Allow find's leading ./ but reject a final dot, which
 * otherwise has special merge-into-destination semantics in operand(). */
static int list_path(const char *path) {
    if (*path == '/') return EINVAL;
    Path normalized = "/";
    int error = components(normalized, path, true);
    if (error) return error;
    size_t n = strlen(path);
    while (n && path[n - 1] == '/') --n;
    if (!n || (path[n - 1] == '.' && (n == 1 || path[n - 2] == '/'))) return EINVAL;
    return 0;
}

static int read_list(TransferList *list, const char *file, int *count, Version *manifest) {
    bool stream = !strcmp(file, "-");
    if (strlen(file) >= sizeof(Path)) {
        fprintf(stderr, "%s: file list path too long; nothing changed\n", opt.name);
        return 1;
    }
    int fd = stream ? STDIN_FILENO : RETRY(open(file, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    int error = fd < 0 ? errno : 0;
    if (!error) {
        struct stat st;
        if (RETRY(fstat(fd, &st))) error = errno;
        else if (S_ISREG(st.st_mode)) {
            if (RETRY(fversion(fd, manifest))) error = errno;
        } else if (!stream || S_ISDIR(st.st_mode)) error = EINVAL;
    }
    const char *problem = NULL;
    size_t start = 0, used = 0;
    *count = 0;
    while (!error && !problem) {
        char buf[4096];
        ssize_t n = RETRY(read(fd, buf, sizeof(buf)));
        if (n < 0) { error = errno; break; }
        if (!n) {
            if (used != start) problem = "missing terminating NUL";
            break;
        }
        for (ssize_t i = 0; i < n; ++i) {
            if (*count == TRANSFER_LIST_RECORDS) { problem = "record limit exceeded"; break; }
            if (used == sizeof(list->data)) { problem = "byte limit exceeded"; break; }
            if (used - start >= sizeof(Path) - 1 && buf[i]) { error = ENAMETOOLONG; break; }
            list->data[used++] = buf[i];
            if (buf[i]) continue;
            char *path = list->data + start;
            if (!*path) { problem = "empty path"; break; }
            error = list_path(path);
            if (error == EINVAL) problem = "expected a relative entry without '..' or a final '.'";
            if (error) break;
            list->paths[(*count)++] = path;
            start = used;
        }
    }
    if (!problem && !error && manifest->filesystem) error = verify(NULL, fd, *manifest);
    if (!stream && fd >= 0) error = finish(fd, error);
    if (!problem && !error) return 0;
    fprintf(stderr, "%s: file list '%s', record %d: %s; nothing changed\n",
            opt.name, file, *count + 1, problem ? problem : reason(error));
    return 1;
}

static int run_transfer(int argc, char **argv, TransferList *list) {
    const char *list_file = NULL, *source_root = NULL;
    opt.name = "mv";
    int first = 1;
    for (; first < argc && argv[first][0] == '-' && argv[first][1]; ++first) {
        if (!strcmp(argv[first], "--")) { ++first; break; }
        if (!strncmp(argv[first], "--files0-from=", 14)) {
            if (list_file || !argv[first][14]) goto usage;
            list_file = argv[first] + 14;
            continue;
        }
        if (!strncmp(argv[first], "--files0-from-root=", 19)) {
            if (source_root || !argv[first][19]) goto usage;
            source_root = argv[first] + 19;
            continue;
        }
        if (!strcmp(argv[first], "--dry-run")) { opt.dry_run = true; continue; }
        if (!strcmp(argv[first], "--backup=numbered")) {
            opt.backup = opt.numbered = true;
            continue;
        }
        for (const char *p = argv[first] + 1; *p; ++p) {
            switch (*p) {
            case 'R': case 'r': case 'p': break;
            case 'b': opt.backup = true; break;
            case 'i': case 'f': case 'n': opt.policy = *p; break;
            default: goto usage;
            }
        }
    }
    if (source_root && !list_file) goto usage;
    if (list_file ? argc - first != 1 : argc - first < 2) goto usage;
    if (list_file && !strcmp(list_file, "-") && opt.policy == 'i' && !opt.dry_run) {
        fprintf(stderr, "%s: -i and --files0-from=- cannot share standard input; nothing changed\n", opt.name);
        return 2;
    }
    opt.guarded = list_file != NULL;
    opt.mask = umask(0);
    umask(opt.mask);
    const char *target = argv[argc - 1];
    /* Bind before a potentially blocking read from --files0-from=-. */
    if (source_root) {
        int rc = absolute(opt.source_root, source_root);
        if (!rc) rc = plain_directories(opt.source_root);
        if (!rc) rc = directory_version(opt.source_root, &opt.source_base);
        if (rc) {
            fprintf(stderr, "mv: source root '%s': %s; nothing changed\n", source_root, reason(rc));
            return 1;
        }
    }
    Path dst;
    int error = absolute(dst, target);
    struct stat st;
    bool into = false;
    if (!error && opt.guarded) error = plain_directories(dst);
    if (!error) {
        if (!RETRY(stat(dst, &st))) into = S_ISDIR(st.st_mode);
        else if (errno != ENOENT) error = errno;
        if (!error && !into && (opt.guarded || argc - first > 2 || target[strlen(target) - 1] == '/')) error = ENOTDIR;
    }
    Version base = {0};
    if (!error && into) error = directory_version(dst, &base);
    if (!error && opt.guarded) {
        strcpy(opt.base_path, dst);
        opt.base = base;
        strcpy(opt.base_prefix.path, dst);
        opt.base_prefix.version = base;
    }
    int count = argc - first - 1;
    char **sources = argv + first;
    Version manifest = {0};
    Path journal = "", list_pathname = "";
    if (!error && list_file) {
        if (read_list(list, list_file, &count, &manifest)) return 1;
        if (source_root && (error = pinned_directory(opt.source_root, opt.source_base))) {
            fprintf(stderr, "mv: source root '%s': %s; nothing changed\n", source_root, reason(error));
            return 1;
        }
        if (!count) return 0;
        sources = list->paths;
        {
            error = recovery_path(journal);
            if (!error && strcmp(list_file, "-")) {
                error = absolute(list_pathname, list_file);
                if (!error) {
                    Path folder;
                    strcpy(folder, list_pathname);
                    parent_path(folder);
                    error = plain_directories(folder);
                }
                if (!error) error = verify(list_pathname, -1, manifest);
                if (!error && overlaps(list_pathname, journal)) error = conflict(list_pathname, journal);
            }
            if (error) {
                fprintf(stderr, "%s: planning file list '%s': %s; nothing changed\n", opt.name, list_file, reason(error));
                return 1;
            }
        }
    }
    Operation *plan = error ? NULL : calloc(count, sizeof(*plan));
    if (!plan) {
        fprintf(stderr, "%s: planning '%s': %s; nothing changed\n", opt.name, target, reason(error ? error : ENOMEM));
        return 1;
    }
    Binding *index[BUCKETS] = {0};
    Binding input_list;
    if (manifest.filesystem)
        bind_name(index, &input_list, &manifest, list_file, NULL, NULL);
    bool conflicts = false;
    /* Keep phase barriers across operands, including a full recheck after
     * interactive prompts. Previews can continue with independent operands. */
    for (enum { PATHS, PREPARE, APPROVE, VALIDATE } phase = PATHS; phase <= VALIDATE; ++phase) {
        for (int i = 0; i < count; ++i) {
            if (plan[i].invalid) continue;
            Entry *e = &plan[i].root;
            opt.failed = NULL;
            switch (phase) {
            case PATHS:
                e->operand_index = i;
                error = operand(&plan[i], sources[i], dst, into, base);
                if (!error) error = check_paths(plan, i);
                if (!error) error = protect_path(e, journal);
                if (!error) error = protect_path(e, list_pathname);
                /* An overwrite in another operand can target an alias inside
                 * an otherwise opaque same-volume directory rename. */
                if (!error && count > 1 && !opt.index_renames && e->original.filesystem == base.filesystem) {
                    Version existing;
                    if (!RETRY(szpont_lversion(e->dst, &existing))) opt.index_renames = true;
                    else if (errno != ENOENT) error = errno;
                }
                break;
            case PREPARE: error = prepare(e, e, index); break;
            case APPROVE: error = approve(e, plan, count); break;
            case VALIDATE: error = validate_plan(e); break;
            }
            if (!error) continue;
            const char *from = opt.failed ? opt.failed->src : phase == PATHS ? sources[i] : e->src;
            const char *to = opt.failed ? opt.failed->dst : e->dst[0] ? e->dst : target;
            DisplayPath src, dest;
            fprintf(stderr, "%s: planning '%s' -> '%s': %s; nothing changed\n", opt.name,
                    list_file ? display(src, from) : from, list_file ? display(dest, to) : to, reason(error));
            if (!opt.dry_run) goto done;
            conflicts = plan[i].invalid = true;
        }
    }
    /* A rooted cross-volume collection shares one recovery ID and one
     * publication barrier, even for unrelated files in different parents. */
    if (source_root && !conflicts) {
        Entry *batch = NULL;
        for (int i = 0; i < count; ++i) {
            Entry *e = &plan[i].root;
            if (e->skip || e->folder.filesystem == e->original.filesystem) continue;
            if (!batch) batch = e;
            e->batch = batch;
        }
    }
    for (int i = count; i-- > 0;) {
        /* A failed preview may have indexed only part of an operand. */
        if (conflicts) {
            plan[i].root.batch = &plan[i].root;
            continue;
        }
        Entry *e = &plan[i].root, *head = batch_head(e);
        if (head == e) continue;
        e->batch_next = head->batch_next;
        head->batch_next = e;
    }
    error = capacity(plan, count, NULL);
    if (error) {
        const Entry *failed = opt.failed ? opt.failed : &plan[0].root;
        fprintf(stderr, "%s: planning '%s' -> '%s': %s; nothing changed\n", opt.name,
                 failed->src, failed->dst, reason(error));
        goto done;
    }
    if (manifest.filesystem) {
        error = verify(list_file, !strcmp(list_file, "-") ? STDIN_FILENO : -1, manifest);
        if (error) {
            fprintf(stderr, "%s: file list '%s': %s; nothing changed\n", opt.name, list_file, reason(error));
            goto done;
        }
    }
    if (opt.dry_run) { error = conflicts ? EINVAL : 0; goto done; }
    if (source_root) {
        /* Bind all new parents before allowing the first rename. Never
         * adopt a directory that appeared since the planning pass. */
        for (int i = 0; i < count; ++i) {
            Entry *e = &plan[i].root;
            error = make_prefix(e->prefix);
            if (error) {
                DisplayPath path;
                fprintf(stderr, "mv: preparing '%s': %s; no sources moved\n",
                        display(path, e->prefix->path), reason(error));
                goto done;
            }
            e->folder = e->prefix->version;
        }
        for (int i = 0; i < count; ++i) {
            error = validate_plan(&plan[i].root);
            if (error) {
                DisplayPath path;
                fprintf(stderr, "mv: rechecking '%s': %s; no sources moved\n",
                        display(path, opt.failed->src), reason(error));
                goto done;
            }
        }
    }
    opt.failed = NULL;
    for (int i = 0; i < count; ++i) {
        Entry *head = &plan[i].root;
        if (head->batch != head) continue;
        if (head->batch_next) {
            error = journal_move(head);
            if (error) opt.failed = head;
        } else error = transfer(head);
        if (!error) continue;
        const Entry *e = opt.failed;
        DisplayPath src, dest;
        fprintf(stderr, "%s: transfer stopped at '%s' -> '%s': %s\n", opt.name,
                display(src, e->src), display(dest, e->dst), reason(error));
        for (int j = 0; j < count; ++j) {
            if (list_file) fprintf(stderr, "record %d/%d: ", j + 1, count);
            report(&plan[j].root);
        }
        break;
    }
done:
    for (int j = 0; j < count; ++j) {
        release(plan[j].root.child);
        free(plan[j].root.backup);
    }
    free(plan);
    free_prefixes(opt.base_prefix.child);
    return error ? 1 : 0;
usage:
    fprintf(stderr, "usage: mv --list-pending | --inspect ID | --resume ID | --abort ID\n");
    fprintf(stderr, "       mv --review-retarget ID DIR | --retarget ID DIR REVIEW | --cleanup-old ID\n"
                    "       Review unresolved rooted moves, then supply the printed review token.\n");
    fprintf(stderr, "usage: %s [options] --files0-from=FILE [--files0-from-root=DIR] [--] existing-directory\n"
                              "  --files0-from-root=DIR anchors source paths there and preserves their relative hierarchy.\n"
                              "  Read up to %d NUL-terminated relative paths (%d bytes total); no '..' or symlink ancestors.\n"
                              "  FILE=- reads standard input and cannot prompt with -i.\n",
                      opt.name, TRANSFER_LIST_RECORDS, TRANSFER_LIST_BYTES);
    fprintf(stderr, "usage: %s [--dry-run] [-Rrp] [-i|-f|-n] [-b|--backup=numbered] [--] source ... destination\n"
                    "  --dry-run previews operations, conflicts and space without writing or prompting.\n"
                    "  -b saves replaced files as name~ or the first free name.~N~;\n"
                    "  --backup=numbered always uses name.~N~. Skipped files have no backup.\n",
            opt.name);
    return 2;
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "--review-retarget")) return retarget(argv[2], argv[3], NULL);
    if (argc == 5 && !strcmp(argv[1], "--retarget")) return retarget(argv[2], argv[3], argv[4]);
    if (argc == 3 && !strcmp(argv[1], "--cleanup-old")) return retarget(argv[2], NULL, NULL);
    if (argc == 2 && !strcmp(argv[1], "--list-pending")) return move_recovery(MOVE_LIST, NULL);
    if (argc == 3 && !strcmp(argv[1], "--inspect")) return move_recovery(MOVE_INSPECT, argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--resume")) return move_recovery(MOVE_RESUME, argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--abort")) return move_recovery(MOVE_ABORT, argv[2]);
    static TransferList list;
    return run_transfer(argc, argv, &list);
}
