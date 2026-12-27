#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include "tail_encoding.h"

#define BLOCK_SIZE 16384

struct input {
    const char *path;
    int fd;
    uint64_t skip;
    bool following;
    struct decoder decoder;
};

static uint64_t count = 10;
static bool bytes, from_start, headers;
static Encoding encoding = RAW;
static enum { ONCE, DESCRIPTOR, NAME } follow;
static const struct input *last_output;

static bool parse_count(const char *s) {
    from_start = *s == '+';
    if (*s == '-' || *s == '+') s++;
    if (!*s) return false;
    count = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return false;
        unsigned digit = *s - '0';
        if (count > (UINT64_MAX - digit) / 10) return false;
        count = count * 10 + digit;
    }
    return true;
}

static void write_all(const char *data, size_t len) {
    while (len) {
        ssize_t n = write(STDOUT_FILENO, data, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            fprintf(stderr, "tail: standard output: %s\n", strerror(n ? errno : EIO));
            exit(1);
        }
        data += n;
        len -= n;
    }
}

static const char *label(const struct input *in) {
    return in->path ? in->path : "standard input";
}

static void header(const struct input *in) {
    if (!headers || last_output == in) return;
    if (last_output) write_all("\n", 1);
    write_all("==> ", 4);
    write_all(label(in), strlen(label(in)));
    write_all(" <==\n", 5);
    last_output = in;
}

static ssize_t read_block(int fd, char *buf, size_t size) {
    ssize_t n;
    do {
        n = read(fd, buf, size);
    } while (n < 0 && errno == EINTR);
    return n;
}

static off_t seek(int fd, off_t offset, int whence) {
    off_t pos;
    do {
        pos = lseek(fd, offset, whence);
    } while (pos < 0 && errno == EINTR);
    return pos;
}

/* Allow up to three UTF-8 bytes per source byte, including the retained prefix.
 * A signature or short prefix alone is not EOF, so keep reading until output. */
#define MIN_DECODE_SPACE 12
static ssize_t read_input(struct input *in, char *out, size_t space) {
    struct decoder *d = &in->decoder;
    if (d->encoding == RAW) return read_block(in->fd, out, space);
    unsigned char raw[BLOCK_SIZE / 3];
    for (;;) {
        memcpy(raw, d->pending, d->retained);
        ssize_t n = read_block(in->fd, (char *)raw + d->retained, space / 3 - d->retained);
        if (n < 0) return -1;
        if (!n) {
            if (!d->retained || in->following) return 0;
            errno = EILSEQ;
            return -1;
        }
        int used = decode_block(d, raw, d->retained + (size_t)n, out);
        if (used < 0) errno = EILSEQ;
        if (used) return used;
    }
}

static bool copy_input(struct input *in) {
    char data[BLOCK_SIZE];
    ssize_t n;
    while ((n = read_input(in, data, sizeof(data))) > 0) {
        size_t data_len = (size_t)n;
        size_t start = 0;
        if (bytes) {
            start = in->skip < data_len ? in->skip : data_len;
            in->skip -= start;
        } else {
            while (in->skip && start < data_len)
                if (data[start++] == '\n') in->skip--;
        }
        if (start < data_len) {
            header(in);
            write_all(data + start, data_len - start);
        }
    }
    return n == 0;
}

/* Search only the unread part of a regular file, including redirected stdin. */
static bool seek_suffix(int fd, off_t begin, off_t end) {
    if (end <= begin) return true;
    if (!count || bytes) {
        off_t start = count < (uint64_t)(end - begin) ? end - (off_t)count : begin;
        return seek(fd, start, SEEK_SET) >= 0;
    }

    char buf[BLOCK_SIZE];
    uint64_t left = count;
    off_t pos = end;
    while (pos > begin) {
        size_t len = pos - begin > BLOCK_SIZE ? BLOCK_SIZE : (size_t)(pos - begin);
        pos -= len;
        if (seek(fd, pos, SEEK_SET) < 0) return false;
        size_t used = 0;
        while (used < len) {
            ssize_t n = read_block(fd, buf + used, len - used);
            if (n < 0) return false;
            if (!n) break; /* Truncated during the scan. */
            used += n;
        }
        if (used < len) end = pos + (off_t)used;
        while (used) {
            used--;
            if (buf[used] == '\n' && pos + (off_t)used != end - 1 && !--left)
                return seek(fd, pos + (off_t)used + 1, SEEK_SET) >= 0;
        }
    }
    return seek(fd, begin, SEEK_SET) >= 0;
}

struct block {
    struct block *next;
    size_t start, end;
    char data[BLOCK_SIZE];
};

/* Keep only the live suffix. Pack short pipe reads into the same block. */
static bool stream_suffix(struct input *in) {
    struct block *first = NULL, *last = NULL;
    uint64_t units = 0;
    int error = 0;
    /* With -n0, consume the BOM and preserve any partial scalar for follow. */
    while (count || (encoding != RAW && in->following)) {
        if (!last || BLOCK_SIZE - last->end < (encoding == RAW ? 1 : MIN_DECODE_SPACE)) {
            struct block *b = malloc(sizeof(*b));
            if (!b) {
                error = ENOMEM;
                break;
            }
            b->next = NULL;
            b->start = b->end = 0;
            if (last) last->next = b;
            else first = b;
            last = b;
        }
        char *p = last->data + last->end;
        ssize_t n = read_input(in, p, BLOCK_SIZE - last->end);
        if (n <= 0) {
            if (n < 0) error = errno;
            break;
        }
        if (!count) continue;
        last->end += n;
        if (bytes) units += n;
        else {
            for (ssize_t i = 0; i < n; i++)
                if (p[i] == '\n') units++;
        }
        /* An unterminated final record occupies one slot too. */
        uint64_t keep = count - (!bytes && p[n - 1] != '\n');
        while (units > keep) {
            size_t available = first->end - first->start;
            if (bytes) {
                size_t drop = units - keep < available ? units - keep : available;
                first->start += drop;
                units -= drop;
            } else {
                while (first->start < first->end && units > keep)
                    if (first->data[first->start++] == '\n') units--;
            }
            if (first->start == first->end) {
                struct block *next = first->next;
                free(first);
                first = next;
            }
        }
    }
    while (first) {
        struct block *next = first->next;
        if (!error) write_all(first->data + first->start, first->end - first->start);
        free(first);
        first = next;
    }
    errno = error;
    return !error;
}

static int open_input(const char *path) {
    int fd;
    do {
        fd = open(path, O_RDONLY, 0);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

static bool metadata(int fd, struct stat *st) {
    while (fstat(fd, st) < 0)
        if (errno != EINTR) return false;
    return true;
}

static bool initial(struct input *in) {
    struct stat st;
    if (!metadata(in->fd, &st)) return false;
    if (S_ISDIR(st.st_mode)) {
        errno = EISDIR;
        return false;
    }
    header(in);
    /* SzpontOS also accepts SEEK_CUR on pipes. Check the type first. */
    off_t pos = S_ISREG(st.st_mode) ? seek(in->fd, 0, SEEK_CUR) : -1;
    in->following = follow && pos >= 0;
    in->decoder.encoding = encoding;
    if (from_start) {
        in->skip = count ? count - 1 : 0;
        if (bytes && pos >= 0 && st.st_size > pos) {
            uint64_t available = st.st_size - pos;
            off_t skip = in->skip < available ? in->skip : available;
            if (seek(in->fd, skip, SEEK_CUR) < 0) return false;
            in->skip -= skip;
        }
    } else {
        /* Some virtual files report size zero but still supply data. */
        if (encoding != RAW || pos < 0 || !st.st_size) return stream_suffix(in);
        if (!seek_suffix(in->fd, pos, st.st_size)) return false;
    }
    return copy_input(in);
}

static bool refresh(struct input *in) {
    struct stat current, named;
    if (in->fd >= 0) {
        if (!metadata(in->fd, &current)) return false;
        off_t pos = seek(in->fd, 0, SEEK_CUR);
        if (pos < 0) return false;
        if (current.st_size < pos) {
            if (seek(in->fd, 0, SEEK_SET) < 0) return false;
            in->skip = 0;
            in->decoder = (struct decoder){.encoding = encoding};
        }
        if (current.st_size != pos && !copy_input(in)) return false;
    }
    if (follow != NAME || !in->path) return true;

    /* Keep the old descriptor through gaps between unlink and recreate. */
    if (stat(in->path, &named) < 0 || !S_ISREG(named.st_mode)) return true;
    if (in->fd >= 0 && named.st_dev == current.st_dev && named.st_ino == current.st_ino)
        return true;
    int fd = open_input(in->path);
    if (fd < 0) return true;
    /* The pathname may have changed again between stat and open. */
    if (!metadata(fd, &named) || !S_ISREG(named.st_mode) ||
        (in->fd >= 0 && named.st_dev == current.st_dev && named.st_ino == current.st_ino)) {
        close(fd);
        return true;
    }
    if (in->fd >= 0) close(in->fd);
    in->fd = fd;
    in->skip = 0;
    in->decoder = (struct decoder){.encoding = encoding};
    return copy_input(in);
}

static void watch_input(int events, const char *path) {
    if (events < 0 || !path) return;
    if (follow == DESCRIPTOR) {
        inotify_add_watch(events, path, IN_MODIFY | IN_ATTRIB | IN_MOVE_SELF | IN_DELETE_SELF);
        return;
    }
    /* A directory watch survives atomic saves that replace the file inode. */
    char *dir = strdup(path);
    if (!dir) return;
    char *slash = strrchr(dir, '/');
    if (slash) slash[slash == dir ? 1 : 0] = '\0';
    inotify_add_watch(events, slash ? dir : ".", IN_MODIFY | IN_ATTRIB | IN_CREATE |
                      IN_DELETE | IN_MOVE | IN_CLOSE_WRITE);
    free(dir);
}

static int wait_for_change(int events) {
    /* Periodically recheck even after missed events or an unavailable watch. */
    if (events < 0) {
        usleep(500000);
        return -1;
    }
    struct pollfd pfd = {.fd = events, .events = POLLIN};
    int rc = poll(&pfd, 1, 500);
    if (!rc || (rc < 0 && errno == EINTR)) return events;
    if (rc > 0 && (pfd.revents & POLLIN)) {
        char buf[4096];
        if (read_block(events, buf, sizeof(buf)) > 0) return events;
    }
    close(events);
    return -1;
}

static const char usage[] =
    "Usage: tail [-f | -F] [-n COUNT | -c COUNT] [--encoding=NAME] [--] [FILE ...]\n"
    "  -f follows the descriptor; -F follows the file name.\n"
    "  --encoding=NAME  Decode to UTF-8 and strip the initial BOM per document.\n"
    "    auto (UTF BOM, otherwise UTF-8), UTF-8, UTF-16LE, UTF-16BE,\n"
    "    Windows-1250 (cp1250), ISO-8859-2 (latin2).\n"
    "  Input is raw by default. -c is incompatible with --encoding.\n";

int main(int argc, char **argv) {
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        if (!strcmp(argv[i], "--help")) {
            write_all(usage, sizeof(usage) - 1);
            return 0;
        }
        if (!strncmp(argv[i], "--encoding=", 11) || !strcmp(argv[i], "--encoding")) {
            const char *name = argv[i][10] ? argv[i] + 11 : (i + 1 < argc ? argv[++i] : NULL);
            if (!name || !parse_encoding(name, &encoding)) {
                fprintf(stderr, "tail: invalid --encoding: %s\n", name ? name : "missing argument");
                return 1;
            }
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            if (*p == 'f' || *p == 'F') {
                follow = *p == 'F' ? NAME : DESCRIPTOR;
                continue;
            }
            if (*p != 'n' && *p != 'c') {
                fputs(usage, stderr);
                return 1;
            }
            bytes = *p == 'c';
            const char *arg = p[1] ? p + 1 : argv[++i];
            if (!arg || !parse_count(arg)) {
                fprintf(stderr, "tail: invalid count for -%c: '%s'\n", *p, arg ? arg : "");
                return 1;
            }
            break;
        }
    }

    if (encoding != RAW && bytes) {
        fprintf(stderr, "tail: -c cannot be combined with --encoding\n");
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);
    int total = i < argc ? argc - i : 1;
    headers = total > 1;
    struct input *inputs = calloc(total, sizeof(*inputs));
    if (!inputs) {
        perror("tail");
        return 1;
    }
    int events = follow ? inotify_init1(IN_NONBLOCK | IN_CLOEXEC) : -1;
    int status = 0, active = 0;
    for (int j = 0; j < total; j++) {
        struct input *in = &inputs[j];
        if (i < argc && strcmp(argv[i + j], "-")) in->path = argv[i + j];
        watch_input(events, in->path);
        in->fd = in->path ? open_input(in->path) : STDIN_FILENO;
        if (in->fd < 0 || !initial(in)) {
            fprintf(stderr, "tail: %s: %s\n", label(in), strerror(errno));
            status = 1;
            in->following = in->fd < 0 && follow == NAME;
        }
        if (in->following) active++;
        else if (in->path && in->fd >= 0) close(in->fd);
    }
    while (active) {
        events = wait_for_change(events);
        for (int j = 0; j < total; j++) {
            struct input *in = &inputs[j];
            if (!in->following || refresh(in)) continue;
            fprintf(stderr, "tail: %s: %s\n", label(in), strerror(errno));
            status = 1;
            if (in->path && in->fd >= 0) close(in->fd);
            in->following = false;
            active--;
        }
    }
    if (events >= 0) close(events);
    free(inputs);
    return status;
}
