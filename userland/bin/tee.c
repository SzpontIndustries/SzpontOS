/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#define RETRY(call) ({ int rc_; do { rc_ = (call); } while (rc_ < 0 && errno == EINTR); rc_; })

typedef struct {
    const char *path, *leaf;
    int fd, dir;
    bool failed;
    struct stat file, parent;
    char *temp;
    file_version_t target, draft;
} Output;

static volatile sig_atomic_t interrupted;
static int status;

static void interrupt(int sig) {
    interrupted = sig;
}

static void fail(Output *out, const char *what, int error) {
    fprintf(stderr, "tee: %s: %s: %s\n", out->path, what, strerror(error));
    out->failed = true;
    status = 1;
}

static bool same(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static bool same_regular(const struct stat *a, const struct stat *b) {
    return S_ISREG(a->st_mode) && S_ISREG(b->st_mode) && same(a, b);
}

/* Bind both the destination snapshot and exclusive creation to this directory. */
static int snapshot(Output *out, mode_t mode) {
    const char *slash = strrchr(out->path, '/');
    out->leaf = slash ? slash + 1 : out->path;
    if (!*out->leaf || !strcmp(out->leaf, ".") || !strcmp(out->leaf, "..")) return EINVAL;
    size_t prefix = out->leaf - out->path;
    out->temp = malloc(prefix + 32);
    if (!out->temp) return ENOMEM;
    memcpy(out->temp, out->path, prefix);
    out->temp[prefix] = 0;
    out->dir = RETRY(open(prefix ? out->temp : ".", O_RDONLY | O_DIRECTORY));
    file_version_t parent;
    if (out->dir < 0 || RETRY(fstat(out->dir, &out->parent)) || RETRY(fversion(out->dir, &parent))) return errno;

    if (RETRY(fstatat(out->dir, out->leaf, &out->file, AT_SYMLINK_NOFOLLOW))) {
        if (errno != ENOENT) return errno;
        out->file.st_mode = mode;
        return 0;
    }
    if (!S_ISREG(out->file.st_mode)) return EINVAL;
    int fd = RETRY(openat(out->dir, out->leaf, O_WRONLY | O_NONBLOCK | O_NOFOLLOW));
    if (fd < 0) return errno;
    int error = 0;
    if (RETRY(fversion(fd, &out->target)) || RETRY(fstat(fd, &out->file))) error = errno;
    else if (!S_ISREG(out->file.st_mode) || out->file.st_nlink != 1) error = EINVAL;
    if (close(fd) && !error) error = errno;
    return error;
}

static int stage(Output *out, Output *files, int count) {
    char *name = out->temp + (out->leaf - out->path);
    for (int attempt = 0; attempt < 16; ++attempt) {
        unsigned long nonce;
        if (RETRY(getentropy(&nonce, sizeof(nonce)))) return errno;
        snprintf(name, 32, ".tee-%016lx", nonce);
        int i = 0;
        while (i < count && (!files[i].leaf || strcmp(name, files[i].leaf))) ++i;
        if (i != count) continue;
        out->fd = RETRY(openat(out->dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
        if (out->fd >= 0) return 0;
        if (errno != EEXIST) return errno;
    }
    return EEXIST;
}

static bool identity(file_version_t a, file_version_t b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

/* Refresh only the parent: other outputs may have published in it. Never
 * refresh the expected target, or repeat an ambiguous rename. */
static bool publish(Output *out) {
    const file_version_t *expected = out->target.filesystem ? &out->target : NULL;
    for (int tries = 0; tries < 8; ++tries) {
        unsigned long epoch = szpont_tree_epoch();
        file_version_t parent;
        if (RETRY(fversion(out->dir, &parent))) {
            fail(out, "not published", errno);
            return false;
        }
        if (interrupted) break;
        if (!szpont_publish_sibling(out->temp, out->path, &out->draft, expected, &parent, epoch)) return true;
        int error = errno;
        file_version_t now;
        if (!RETRY(szpont_lversion(out->temp, &now)) && identity(now, out->draft)) {
            if (error == EAGAIN && epoch != szpont_tree_epoch()) continue;
            fail(out, "not published", error);
            return false;
        }
        if (!RETRY(szpont_lversion(out->path, &now)) && identity(now, out->draft)) {
            fail(out, "published; durability not confirmed", error);
            return true;
        }
        fail(out, "publication unconfirmed", error);
        return false;
    }
    fail(out, "not published", interrupted ? EINTR : EAGAIN);
    return false;
}

static void finish(Output *out, bool complete) {
    if (out->fd >= 0) {
        if (out->dir >= 0) {
            if (complete && !out->failed && RETRY(fchmod(out->fd, out->file.st_mode & 0777)))
                fail(out, "not published", errno);
            /* Take the cleanup guard from our descriptor, never from the name. */
            if (RETRY(fversion(out->fd, &out->draft))) fail(out, "cannot verify staging file", errno);
            if (complete && !out->failed && RETRY(fsync(out->fd))) fail(out, "not published", errno);
        }
        if (close(out->fd)) fail(out, out->dir >= 0 ? "not published" : "close", errno);
        if (out->draft.filesystem) {
            if (complete && !out->failed && publish(out)) {
                if (RETRY(fsync(out->dir))) fail(out, "published; durability not confirmed", errno);
            } else if (szpont_publish_file(out->temp, NULL, 0, &out->draft, NULL) && errno != ENOENT) {
                fail(out, "cannot safely remove staging file", errno);
            }
        }
    }
    if (out->dir >= 0 && close(out->dir)) fail(out, "close directory", errno);
    free(out->temp);
}

static void send_bytes(Output *out, const char *buf, size_t size) {
    while (size && !out->failed && !interrupted) {
        ssize_t n = write(out->fd, buf, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            fail(out, out->dir >= 0 ? "write; not published" : "write", n ? errno : EIO);
            return;
        }
        buf += n;
        size -= n;
    }
}

static int usage(void) {
    fprintf(stderr, "Usage: tee [-ai] [--] [FILE ...]\n       tee --atomic [-i] [--] FILE ...\n");
    return 2;
}

int main(int argc, char **argv) {
    bool append = false, ignore = false, atomic = false, options = true;
    int count = 0;
    for (int i = 1; i < argc; ++i) {
        char *arg = argv[i];
        if (!options || arg[0] != '-' || !arg[1]) argv[count++] = arg;
        else if (!strcmp(arg, "--")) options = false;
        else if (!strcmp(arg, "--atomic")) atomic = true;
        else for (char *p = arg + 1; *p; ++p) {
            if (*p == 'a') append = true;
            else if (*p == 'i') ignore = true;
            else return usage();
        }
    }
    if (atomic && (append || !count)) return usage();
    struct sigaction action = {.sa_handler = interrupt};
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR || signal(SIGXFSZ, SIG_IGN) == SIG_ERR ||
        (ignore && signal(SIGINT, SIG_IGN) == SIG_ERR) ||
        (atomic && ((!ignore && sigaction(SIGINT, &action, NULL)) || sigaction(SIGTERM, &action, NULL) ||
                    sigaction(SIGHUP, &action, NULL)))) {
        perror("tee: signal");
        return 1;
    }

    Output stream = {.path = "stdout", .fd = STDOUT_FILENO, .dir = -1};
    struct stat input;
    if (RETRY(fstat(STDIN_FILENO, &input))) {
        perror("tee: stdin");
        return 1;
    }
    if (RETRY(fstat(stream.fd, &stream.file))) {
        fail(&stream, "stat", errno);
        stream.fd = -1;
    } else if (same_regular(&input, &stream.file)) {
        fprintf(stderr, "tee: stdin and stdout refer to the same file\n");
        return 1;
    }
    Output *files = calloc(count ? count : 1, sizeof(*files));
    if (!files) {
        perror("tee");
        return 1;
    }
    mode_t mask = umask(0);
    umask(mask);
    bool collision = false;
    /* Delay truncation until all open descriptions have been checked, even
     * for hard links and names reached through different directory aliases. */
    for (int i = 0; i < count; ++i) {
        Output *out = &files[i];
        out->path = argv[i];
        out->fd = out->dir = -1;
        int error = 0;
        if (atomic) error = snapshot(out, 0666 & ~mask);
        else {
            out->fd = RETRY(open(out->path, O_WRONLY | O_CREAT | (append ? O_APPEND : 0), 0666));
            if (out->fd < 0 || RETRY(fstat(out->fd, &out->file))) error = errno;
        }
        if (error) {
            fail(out, atomic ? "not published" : "open", error);
            continue;
        }
        bool alias = same_regular(&input, &out->file) || same_regular(&stream.file, &out->file);
        for (int j = 0; j < i && !alias; ++j) {
            Output *prev = &files[j];
            if (prev->failed) continue;
            alias = same_regular(&out->file, &prev->file) || !strcmp(out->path, prev->path) ||
                    (atomic && same(&out->parent, &prev->parent) && !strcmp(out->leaf, prev->leaf));
        }
        if (alias) {
            fail(out, "conflicting input or output", EINVAL);
            collision = true;
        }
    }
    for (int i = 0; i < count && !collision && !interrupted; ++i) {
        Output *out = &files[i];
        if (out->failed) continue;
        if (atomic) {
            int error = stage(out, files, count);
            if (error) fail(out, "not published", error);
        } else if (!append && S_ISREG(out->file.st_mode) && RETRY(ftruncate(out->fd, 0))) {
            fail(out, "truncate", errno);
        }
    }

    bool complete = false;
    char buf[16384];
    while (!collision && !interrupted) {
        ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            perror(atomic ? "tee: stdin; not published" : "tee: stdin");
            status = 1;
            break;
        }
        if (!n) {
            complete = true;
            break;
        }
        send_bytes(&stream, buf, n);
        bool active = !stream.failed;
        for (int i = 0; i < count; ++i) {
            send_bytes(&files[i], buf, n);
            if (!files[i].failed) active = true;
        }
        if (!active) break;
    }
    finish(&stream, complete);
    for (int i = 0; i < count; ++i) finish(&files[i], complete && !interrupted);
    free(files);
    return interrupted ? 128 + interrupted : status;
}
