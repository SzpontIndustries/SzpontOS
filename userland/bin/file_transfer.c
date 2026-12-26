/* Native cp/mv. A new subtree is published with one guarded rename. */
#include "file_transfer.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Match the VFS path and component limits before any syscall can truncate. */
typedef char Path[256];
typedef file_version_t Version;
typedef struct Entry Entry;
struct Entry {
    Path src, dst, tmp;
    struct stat st;
    Version original, copy;
    Entry *parent, *child, *next, *previous, *owner;
};

static struct {
    const char *name;
    bool move, recursive, preserve;
    char policy;
    mode_t mask;
} opt;

#define RETRY(call) ({ __typeof__(call) rc_; do { rc_ = (call); } while (rc_ < 0 && errno == EINTR); rc_; })

/* Helpers return zero or a saved errno, including across cleanup and close. */
static int finish(int fd, int error) {
    return close(fd) && !error ? errno : error;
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

static int absolute(Path path, const char *arg) {
    if (!*arg) return ENOENT;
    if (*arg == '/') strcpy(path, "/");
    else if (!getcwd(path, sizeof(Path))) return errno;
    while (*arg) {
        if (*arg == '/') { ++arg; continue; }
        const char *end = strchr(arg, '/');
        size_t len = end ? (size_t)(end - arg) : strlen(arg);
        char part[128];
        if (len >= sizeof(part)) return ENAMETOOLONG;
        memcpy(part, arg, len);
        part[len] = 0;
        arg += len;
        if (!strcmp(part, "..")) parent_path(path);
        else if (strcmp(part, ".")) {
            int error = append(path, part);
            if (error) return error;
        }
    }
    return 0;
}

static void release(Entry *e) {
    while (e) {
        Entry *next = e->next;
        release(e->child);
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
static int snapshot(Entry *e, Version destination, Version parent) {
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
    if (!error && opt.move && e->child && RETRY(access(e->src, W_OK | X_OK))) error = errno;
    for (Entry *c = e->child; !error && c; c = c->next) {
        error = inspect(c);
        if (!error) error = snapshot(c, destination, parent);
    }
    return error ? error : verify(e->src, -1, e->original);
}

static int finalize(Entry *e, int fd) {
    struct stat st;
    int error = verify(NULL, fd, e->copy);
    if (error) return error;
    if (RETRY(fstat(fd, &st))) return errno;
    if (S_ISREG(st.st_mode) && st.st_size != e->st.st_size) return EIO;
    mode_t mode = e->st.st_mode & (opt.preserve ? 07777 : (0777 & ~opt.mask));
    if (opt.preserve && (st.st_uid != e->st.st_uid || st.st_gid != e->st.st_gid)) {
        if (!geteuid()) {
            if (RETRY(fchown(fd, e->st.st_uid, e->st.st_gid))) return errno;
            ++e->copy.changes;
        } else mode &= ~(S_ISUID | S_ISGID);
    }
    if ((st.st_mode & 07777) != mode) {
        if (RETRY(fchmod(fd, mode))) return errno;
        ++e->copy.changes;
    }
    if (opt.preserve) {
        struct timespec times[] = {e->st.st_atim, e->st.st_mtim};
        if (RETRY(futimens(fd, times))) return errno;
        ++e->copy.changes;
    }
    if (RETRY(fsync(fd))) return errno;
    return verify(NULL, fd, e->copy);
}

/* On EXDEV compare the staged data before giving up the original inode.
 * Reads on either volume may complete in different sized chunks. */
static int compare_bytes(int in, int out, off_t size) {
    char a[16384], b[sizeof(a)];
    if (RETRY(fsync(out))) return errno;
    for (off_t pos = 0; pos < size;) {
        size_t count = size - pos < (off_t)sizeof(a) ? (size_t)(size - pos) : sizeof(a);
        ssize_t n = RETRY(pread(in, a, count, pos));
        if (n <= 0) return n ? errno : EIO;
        for (ssize_t done = 0; done < n;) {
            ssize_t got = RETRY(pread(out, b + done, n - done, pos + done));
            if (got <= 0) return got ? errno : EIO;
            done += got;
        }
        if (memcmp(a, b, n)) return EIO;
        pos += n;
    }
    return 0;
}

static int copy_bytes(Entry *e) {
    int in = RETRY(open(e->src, O_RDONLY | O_NOFOLLOW));
    if (in < 0) return errno;
    int error = verify(NULL, in, e->original);
    if (error) return finish(in, error);
    int out = RETRY(open(e->tmp, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
    if (out < 0) return finish(in, errno);
    struct stat initial;
    if (RETRY(fversion(out, &e->copy)) || RETRY(fstat(out, &initial))) error = errno;
    else if (e->copy.changes || initial.st_size || initial.st_nlink != 1) {
        e->copy = (Version){0};
        error = EAGAIN;
    }
    char buffer[32768];
    off_t remaining = e->st.st_size;
    while (!error) {
        ssize_t n = RETRY(read(in, buffer, sizeof(buffer)));
        if (n < 0) { error = errno; break; }
        if (n > remaining || (!n && remaining)) { error = EAGAIN; break; }
        if (!n) break;
        remaining -= n;
        for (ssize_t done = 0; done < n;) {
            ssize_t written = RETRY(write(out, buffer + done, n - done));
            if (written <= 0) { error = written ? errno : EIO; break; }
            done += written;
            ++e->copy.changes;
        }
    }
    if (!error && opt.move) error = compare_bytes(in, out, e->st.st_size);
    if (!error) error = verify(NULL, in, e->original);
    error = finish(in, error);
    if (!error) error = finalize(e, out);
    return finish(out, error);
}

static int create(Entry *e, Entry *previous) {
    if (S_ISDIR(e->st.st_mode)) return RETRY(szpont_stage(e->tmp, NULL, &e->copy)) ? errno : 0;
    if (S_ISLNK(e->st.st_mode)) {
        Path linktext;
        unsigned long epoch = szpont_tree_epoch();
        ssize_t n = RETRY(readlink(e->src, linktext, sizeof(linktext)));
        if (n < 0) return errno;
        if (n >= (ssize_t)sizeof(linktext)) return ENAMETOOLONG;
        if (!n || n != e->st.st_size || epoch != szpont_tree_epoch()) return EAGAIN;
        linktext[n] = 0;
        return RETRY(szpont_stage(e->tmp, linktext, &e->copy)) ? errno : 0;
    }
    if (e->st.st_nlink > 1) {
        for (Entry *p = previous; p; p = p->previous) {
            if (!identical(p->original, e->original)) continue;
            int error = verify(p->tmp, -1, p->owner->copy);
            if (error) return error;
            if (!RETRY(link(p->tmp, e->tmp))) {
                e->owner = p->owner;
                ++e->owner->copy.changes;
                return verify(e->tmp, -1, e->owner->copy);
            }
            if (errno != ENOTSUP && errno != EPERM && errno != ENOSYS && errno != EMLINK) return errno;
            break;
        }
    }
    return copy_bytes(e);
}

/* Record only names actually created, including a partially written file.
 * The reverse creation chain doubles as a postorder removal plan. */
static int stage(Entry *e, Entry **last) {
    e->owner = e;
    int error = verify(e->src, -1, e->original);
    if (error) return error;
    error = create(e, *last);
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
        if (error) return error;
    }
    int fd = RETRY(open(e->tmp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return errno;
    return finish(fd, finalize(e, fd));
}

static int validate(Entry *last, bool published) {
    for (Entry *e = last; e; e = e->previous) {
        int error = verify(e->src, -1, e->original);
        if (!error) error = verify(published ? e->dst : e->tmp, -1, e->owner->copy);
        if (error) return error;
    }
    return 0;
}

static int erase(Entry *last, bool source) {
    int result = 0;
    for (Entry *e = last; e; e = e->previous) {
        Version *v = source ? &e->original : &e->owner->copy;
        Version *parent = !e->previous ? NULL : source ? &e->parent->original : &e->parent->copy;
        int error = EAGAIN;
        for (int i = 0; i < 8; ++i) {
            unsigned long epoch = source ? szpont_tree_epoch() : 0;
            if (source) {
                error = e == last ? validate(last, true) : verify(e->dst, -1, e->owner->copy);
                if (error) break;
            }
            if (!RETRY(szpont_publish_tree(source ? e->src : e->tmp, NULL, v, parent, epoch))) {
                error = 0;
                break;
            }
            error = errno;
            if (error != EAGAIN || !epoch || epoch == szpont_tree_epoch()) break;
        }
        if (error) {
            if (source) return error;
            result = error;
            continue;
        }
        if (parent) ++parent->changes;
        if (!source && e != e->owner) ++v->changes;
        if (source && S_ISREG(e->st.st_mode) && e->st.st_nlink > 1)
            for (Entry *p = e->previous; p; p = p->previous)
                if (identical(p->original, *v)) ++p->original.changes;
    }
    return result;
}

static int confirm(const char *path, bool *accept) {
    *accept = opt.policy != 'n';
    if (opt.policy != 'i') return 0;
    fprintf(stderr, "%s: overwrite '%s'? [y/N] ", opt.name, path);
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
    strcpy(path, root->dst);
    for (;;) {
        parent_path(path);
        if (!strcmp(path, "/")) return 0;
        struct stat st;
        if (RETRY(lstat(path, &st))) return errno;
        if (S_ISLNK(st.st_mode)) return ELOOP;
        if (st.st_ino == root->original.inode) {
            Version v;
            if (RETRY(szpont_lversion(path, &v))) return errno;
            if (identical(root->original, v)) return EINVAL;
        }
    }
}

static int publish(Entry *root, Entry *last, int fd, Version parent, Version dest) {
    const char *from = last ? root->tmp : root->src;
    Version *source = last ? &root->copy : &root->original;
    for (int pass = 0; pass < 8; ++pass) {
        unsigned long epoch = szpont_tree_epoch();
        Version now;
        if (RETRY(fversion(fd, &now))) return errno;
        if (!identical(parent, now)) return EAGAIN;
        int error = validate(last, false);
        if (!last && S_ISDIR(root->st.st_mode)) error = check_ancestors(root);
        if (error) return error;
        int rc;
        if (!dest.filesystem)
            rc = RETRY(szpont_publish_tree(from, root->dst, source, &now, epoch));
        else if (last)
            rc = RETRY(szpont_publish_sibling(from, root->dst, source, &dest, &now, epoch));
        else
            rc = RETRY(szpont_publish_file(from, root->dst, 0, source, &dest));
        if (!rc) return 0;
        error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) return error;
    }
    return EAGAIN;
}

static int copy_tree(Entry *root, int fd, Version parent, Version dest, Entry **last) {
    int error = EEXIST;
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        char name[64];
        snprintf(name, sizeof(name), ".szp-%d-%u", (int)getpid(), attempt);
        if (!strcmp(name, leaf(root->dst))) continue;
        strcpy(root->tmp, root->dst);
        parent_path(root->tmp);
        error = append(root->tmp, name);
        if (!error) error = stage(root, last);
        if (*last || (error != EEXIST && error != ELOOP)) break;
    }
    if (!error && RETRY(fsync(fd))) error = errno;
    if (!error) error = publish(root, *last, fd, parent, dest);
    if (error) {
        /* A late I/O error may already have moved the staging name. Only
         * remove matching temporary entries, never the published path. */
        if (*last && erase(*last, false))
            fprintf(stderr, "%s: check temporary path '%s'\n", opt.name, root->tmp);
        return error;
    }
    return RETRY(fsync(fd)) ? errno : 0;
}

static int sync_parent(const char *path) {
    Path folder;
    strcpy(folder, path);
    parent_path(folder);
    int fd = RETRY(open(folder, O_RDONLY | O_DIRECTORY));
    if (fd < 0) return errno;
    return finish(fd, RETRY(fsync(fd)) ? errno : 0);
}

static int transfer(Entry *e, Version expected_parent);

static int merge(Entry *e, Version dest) {
    int fd = RETRY(open(e->dst, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return errno;
    int error = verify(NULL, fd, dest);
    for (Entry *child = e->child; !error && child; child = child->next)
        error = transfer(child, dest);
    if (!error) error = verify(e->src, -1, e->original);
    if (!error && opt.preserve) {
        if (RETRY(fversion(fd, &e->copy))) error = errno;
        else error = finalize(e, fd);
    } else if (!error && RETRY(fsync(fd))) error = errno;
    return finish(fd, error);
}

static int transfer(Entry *e, Version expected_parent) {
    Path folder;
    strcpy(folder, e->dst);
    parent_path(folder);
    int fd = RETRY(open(folder, O_RDONLY | O_DIRECTORY));
    if (fd < 0) return errno;
    Version parent, dest = {0};
    if (RETRY(fversion(fd, &parent))) return finish(fd, errno);
    if (expected_parent.filesystem && !identical(parent, expected_parent)) return finish(fd, EAGAIN);
    bool directory = S_ISDIR(e->st.st_mode);
    if (directory && identical(parent, e->original)) return finish(fd, EINVAL);
    if (RETRY(szpont_lversion(e->dst, &dest))) {
        if (errno != ENOENT) return finish(fd, errno);
    } else {
        if (identical(dest, e->original)) return finish(fd, EINVAL);
        struct stat st;
        if (RETRY(lstat(e->dst, &st))) return finish(fd, errno);
        int error = verify(e->dst, -1, dest);
        if (error) return finish(fd, error);
        if (directory != S_ISDIR(st.st_mode)) return finish(fd, directory ? ENOTDIR : EISDIR);
        if (!directory || opt.move) {
            bool accept;
            error = confirm(e->dst, &accept);
            if (error || !accept) return finish(fd, error);
            /* The guarded overwrite ABI supports regular files only. */
            if (directory) return finish(fd, EEXIST);
            if (!S_ISREG(st.st_mode) || !S_ISREG(e->st.st_mode)) return finish(fd, ENOTSUP);
        }
    }
    int error = 0;
    if (opt.move && parent.filesystem == e->original.filesystem) {
        error = publish(e, NULL, fd, parent, dest);
        if (error != EXDEV) {
            if (!error && RETRY(fsync(fd))) error = errno;
            error = finish(fd, error);
            return error ? error : sync_parent(e->src);
        }
    }
    if (opt.move) {
        Path from;
        strcpy(from, e->src);
        parent_path(from);
        if (RETRY(access(from, W_OK | X_OK))) return finish(fd, errno);
    }
    if (!e->parent) error = snapshot(e, dest, parent);
    if (!error && directory && dest.filesystem) return finish(fd, merge(e, dest));
    Entry *last = NULL;
    if (!error) error = copy_tree(e, fd, parent, dest, &last);
    error = finish(fd, error);
    if (!error && opt.move) {
        error = erase(last, true);
        if (!error) error = sync_parent(e->src);
    }
    return error;
}

static int operand(const char *arg, const char *target, bool into) {
    Entry root = {0};
    int error = absolute(root.src, arg);
    if (error) return error;
    if (!strcmp(root.src, "/")) return EINVAL;
    error = inspect(&root);
    if (error) return error;
    if (arg[strlen(arg) - 1] == '/' && !S_ISDIR(root.st.st_mode)) return ENOTDIR;
    if (S_ISDIR(root.st.st_mode) && !opt.recursive) return EISDIR;
    strcpy(root.dst, target);
    size_t len = strlen(arg);
    while (len && arg[len - 1] == '/') --len;
    size_t start = len;
    while (start && arg[start - 1] != '/') --start;
    bool dot = (len - start == 1 && arg[start] == '.') || (len - start == 2 && !strncmp(arg + start, "..", 2));
    if (dot && opt.move) return EINVAL;
    if (into && !dot) error = append(root.dst, leaf(root.src));
    if (error) return error;
    size_t n = strlen(root.src);
    if (S_ISDIR(root.st.st_mode) && !strncmp(root.src, root.dst, n) && root.dst[n] == '/') return EINVAL;
    error = transfer(&root, (Version){0});
    release(root.child);
    return error;
}

static const char *reason(int error) {
    switch (error) {
    case EAGAIN: return "file or directory changed during transfer";
    case ELOOP: return "unsafe symbolic link in path";
    case ENAMETOOLONG: return "path or name too long";
    case ENOTSUP: return "unsupported file type or replacement";
    case EINVAL: return "same file, descendant or invalid path";
    default: return strerror(error);
    }
}

int file_transfer(int argc, char **argv, bool move) {
    opt.name = move ? "mv" : "cp";
    opt.move = opt.recursive = opt.preserve = move;
    int first = 1;
    for (; first < argc && argv[first][0] == '-' && argv[first][1]; ++first) {
        if (!strcmp(argv[first], "--")) { ++first; break; }
        for (const char *p = argv[first] + 1; *p; ++p) {
            switch (*p) {
            case 'R': case 'r': opt.recursive = true; break;
            case 'p': opt.preserve = true; break;
            case 'i': case 'f': case 'n': opt.policy = *p; break;
            default: goto usage;
            }
        }
    }
    if (argc - first < 2) goto usage;
    opt.mask = umask(0);
    umask(opt.mask);
    const char *target = argv[argc - 1];
    Path dst;
    int error = absolute(dst, target);
    struct stat st;
    bool into = false;
    if (!error) {
        if (!RETRY(stat(dst, &st))) into = S_ISDIR(st.st_mode);
        else if (errno != ENOENT) error = errno;
        if (!error && !into && (argc - first > 2 || target[strlen(target) - 1] == '/')) error = ENOTDIR;
    }
    if (error) {
        fprintf(stderr, "%s: '%s': %s\n", opt.name, target, reason(error));
        return 1;
    }
    int status = 0;
    for (int i = first; i < argc - 1; ++i) {
        error = operand(argv[i], dst, into);
        if (!error) continue;
        fprintf(stderr, "%s: '%s' -> '%s': %s\n", opt.name, argv[i], target, reason(error));
        status = 1;
    }
    return status;
usage:
    fprintf(stderr, "usage: %s [-Rrp] [-i|-f|-n] [--] source ... destination\n", opt.name);
    return 2;
}
