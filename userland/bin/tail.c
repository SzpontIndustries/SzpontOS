#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

typedef enum { AUTO, RAW, UTF8, UTF16LE, UTF16BE, WINDOWS1250, ISO88592 } Encoding;

static bool parse_encoding(const char *name, Encoding *encoding) {
    static const struct { const char *name; Encoding encoding; } names[] = {
        {"auto", AUTO}, {"utf-8", UTF8}, {"utf8", UTF8},
        {"utf-16le", UTF16LE}, {"utf16le", UTF16LE},
        {"utf-16be", UTF16BE}, {"utf16be", UTF16BE},
        {"windows-1250", WINDOWS1250}, {"cp1250", WINDOWS1250},
        {"iso-8859-2", ISO88592}, {"iso8859-2", ISO88592}, {"latin2", ISO88592}
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (!strcasecmp(name, names[i].name)) {
            *encoding = names[i].encoding;
            return true;
        }
    }
    return false;
}

/* Same printable repertoire as SzpontDesktop::LegacyText::CodePage.
 * Zero marks undefined bytes and controls rejected by SzpontEdit. */
static unsigned legacy_scalar(Encoding encoding, unsigned byte) {
    static const unsigned windows[] = U"€\0‚\0„…†‡\0‰Š‹ŚŤŽŹ\0‘’“”•–—\0™š›śťžź"
                                      U"\u00a0ˇ˘Ł¤Ą¦§¨©Ş«¬\u00ad®Ż°±˛ł´µ¶·¸ąş»Ľ˝ľż";
    static const unsigned iso[] = U"\u00a0Ą˘Ł¤ĽŚ§¨ŠŞŤŹ\u00adŽŻ°ą˛ł´ľśˇ¸šşťź˝žż";
    static const unsigned common[] = U"ŔÁÂĂÄĹĆÇČÉĘËĚÍÎĎĐŃŇÓÔŐÖ×ŘŮÚŰÜÝŢß"
                                     U"ŕáâăäĺćçčéęëěíîďđńňóôőö÷řůúűüýţ˙";
    if (byte < 128) return (byte >= 32 && byte < 127) || byte == '\t' || byte == '\n' ||
                           byte == '\r' || byte == '\f' ? byte : 0;
    if (byte >= 192) return common[byte - 192];
    if (encoding == WINDOWS1250) return windows[byte - 128];
    return byte < 160 ? 0 : iso[byte - 160];
}

static size_t encode_utf8(char *out, unsigned c) {
    if (c < 128) {
        out[0] = c;
        return 1;
    }
    size_t n = c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    for (size_t i = n - 1; i; --i) {
        out[i] = 0x80 | (c & 63);
        c >>= 6;
    }
    out[0] = (n == 2 ? 0xc0 : n == 3 ? 0xe0 : 0xf0) | c;
    return n;
}

struct decoder {
    Encoding encoding;
    bool started;
    unsigned char pending[3];
    size_t retained;
};

static unsigned unit16(const unsigned char *p, Encoding enc) {
    return enc == UTF16LE ? p[0] | (p[1] << 8) : (p[0] << 8) | p[1];
}

/* Return the byte width, zero for an unfinished scalar, or -1 on bad input. */
static int decode_scalar(Encoding enc, const unsigned char *p, size_t len, unsigned *out) {
    unsigned c = p[0];
    if (enc == WINDOWS1250 || enc == ISO88592) {
        *out = legacy_scalar(enc, c);
        return *out ? 1 : -1;
    }
    if (enc == UTF16LE || enc == UTF16BE) {
        if (len < 2) return 0;
        c = unit16(p, enc);
        if (c >= 0xdc00 && c <= 0xdfff) return -1;
        if (c >= 0xd800 && c < 0xdc00) {
            if (len < 4) return 0;
            unsigned low = unit16(p + 2, enc);
            if (low < 0xdc00 || low > 0xdfff) return -1;
            *out = 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00);
            return 4;
        }
        *out = c;
        return 2;
    }
    if (c < 128) {
        *out = c;
        return 1;
    }
    if (c < 0xc2 || c > 0xf4) return -1;
    size_t width = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    if (len >= 2 && ((c == 0xe0 && p[1] < 0xa0) || (c == 0xed && p[1] >= 0xa0) ||
                     (c == 0xf0 && p[1] < 0x90) || (c == 0xf4 && p[1] >= 0x90))) return -1;
    c &= 0x7f >> width;
    for (size_t i = 1; i < width; i++) {
        if (i >= len) return 0;
        if ((p[i] & 0xc0) != 0x80) return -1;
        c = (c << 6) | (p[i] & 63);
    }
    *out = c;
    return (int)width;
}

/* The caller prepends the retained prefix and reserves 3 * len output bytes. */
static int decode_block(struct decoder *d, const unsigned char *p, size_t len, char *out) {
    if (d->encoding == AUTO) {
        if (len == 1 && (p[0] == 0xff || p[0] == 0xfe)) {
            d->pending[0] = p[0];
            d->retained = 1;
            return 0;
        }
        if (p[0] == 0xff && p[1] == 0xfe) d->encoding = UTF16LE;
        else if (p[0] == 0xfe && p[1] == 0xff) d->encoding = UTF16BE;
        else d->encoding = UTF8;
    }
    int used = 0;
    while (len) {
        unsigned scalar;
        int width = decode_scalar(d->encoding, p, len, &scalar);
        if (!width) break;
        if (width < 0 || (!d->started && scalar == 0xfffe &&
                          (d->encoding == UTF16LE || d->encoding == UTF16BE))) return -1;
        if (d->started || scalar != 0xfeff) used += encode_utf8(out + used, scalar);
        d->started = true;
        p += width;
        len -= width;
    }
    d->retained = len;
    for (size_t i = 0; i < len; i++) d->pending[i] = p[i];
    return used;
}

#define BLOCK_SIZE 16384

struct input {
    const char *path;
    int fd;
    uint64_t skip;
    bool following;
    struct decoder decoder;
    unsigned char suffix[32];
    size_t saved;
};

static uint64_t count = 10;
static bool bytes, from_start, headers;
static Encoding encoding = RAW;
static enum { ONCE, DESCRIPTOR, NAME } follow;
static const struct input *last_output;
static struct stat output;
static const char *manifest;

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

/* Keep a bounded sample of source bytes, including incomplete scalars. A
 * truncate and refill between two polls can leave the size unchanged. */
static ssize_t read_source(struct input *in, char *buf, size_t size) {
    ssize_t n = read_block(in->fd, buf, size);
    if (n > 0 && in->following) {
        size_t take = (size_t)n < sizeof(in->suffix) ? (size_t)n : sizeof(in->suffix);
        size_t keep = sizeof(in->suffix) - take;
        if (keep > in->saved) keep = in->saved;
        memmove(in->suffix, in->suffix + in->saved - keep, keep);
        memcpy(in->suffix + keep, buf + n - take, take);
        in->saved = keep + take;
    }
    return n;
}

static bool check_suffix(struct input *in, off_t pos, bool *truncated) {
    unsigned char buf[sizeof(in->suffix)];
    if (pos < (off_t)in->saved) {
        *truncated = true;
        return true;
    }
    off_t start = pos - (off_t)in->saved;
    for (size_t done = 0; done < in->saved;) {
        ssize_t n = pread(in->fd, buf + done, in->saved - done, start + (off_t)done);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        if (!n || memcmp(buf + done, in->suffix + done, n)) {
            *truncated = true;
            break;
        }
        done += n;
    }
    return true;
}

/* Allow up to three UTF-8 bytes per source byte, including the retained prefix.
 * A signature or short prefix alone is not EOF, so keep reading until output. */
#define MIN_DECODE_SPACE 12
static ssize_t read_input(struct input *in, char *out, size_t space) {
    struct decoder *d = &in->decoder;
    if (d->encoding == RAW) return read_source(in, out, space);
    unsigned char raw[BLOCK_SIZE / 3];
    for (;;) {
        memcpy(raw, d->pending, d->retained);
        ssize_t n = read_source(in, (char *)raw + d->retained, space / 3 - d->retained);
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

/* Raw -n0/-c0 and byte skips can seek past the entire initial file without
 * going through read_source. Seed the same check without moving the cursor. */
static bool seed_suffix(struct input *in) {
    if (!in->following || in->saved || encoding != RAW) return true;
    off_t pos = seek(in->fd, 0, SEEK_CUR);
    if (pos < 0) return false;
    size_t len = pos < (off_t)sizeof(in->suffix) ? (size_t)pos : sizeof(in->suffix);
    if (!len) return true;
    ssize_t n;
    do {
        n = pread(in->fd, in->suffix, len, pos - (off_t)len);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return false;
    if ((size_t)n == len) in->saved = len;
    return true;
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

static int open_input(const char *path, bool document) {
    int fd;
    do {
        fd = open(path, O_RDONLY | (document ? O_NONBLOCK | O_NOCTTY : 0), 0);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

static bool metadata(int fd, struct stat *st) {
    while (fstat(fd, st) < 0)
        if (errno != EINTR) return false;
    return true;
}

static bool same_file(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static bool is_output(const struct stat *st) {
    return S_ISREG(output.st_mode) && S_ISREG(st->st_mode) && same_file(st, &output);
}

static bool initial(struct input *in) {
    struct stat st;
    if (!metadata(in->fd, &st)) return false;
    if (S_ISDIR(st.st_mode)) {
        errno = EISDIR;
        return false;
    }
    if ((manifest && !S_ISREG(st.st_mode)) || is_output(&st)) {
        errno = EINVAL;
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
    return copy_input(in) && seed_suffix(in);
}

static void reset_document(struct input *in) {
    in->skip = 0;
    in->saved = 0;
    in->decoder = (struct decoder){.encoding = encoding};
}

static bool refresh(struct input *in) {
    struct stat current, named;
    if (in->fd >= 0) {
        if (!metadata(in->fd, &current)) return false;
        off_t pos = seek(in->fd, 0, SEEK_CUR);
        if (pos < 0) return false;
        bool truncated = current.st_size < pos;
        if (!truncated && !check_suffix(in, pos, &truncated)) return false;
        if (truncated) {
            if (seek(in->fd, 0, SEEK_SET) < 0) return false;
            reset_document(in);
        }
        if ((truncated || current.st_size > pos) && !copy_input(in)) return false;
    }
    if (follow != NAME || !in->path) return true;

    /* Keep the old descriptor through gaps between unlink and recreate. */
    if (stat(in->path, &named) < 0 || !S_ISREG(named.st_mode)) return true;
    if (in->fd >= 0 && same_file(&named, &current)) return true;
    int fd = open_input(in->path, true);
    if (fd < 0) return true;
    /* The pathname may have changed again between stat and open. */
    if (!metadata(fd, &named) || !S_ISREG(named.st_mode) || is_output(&named) ||
        (in->fd >= 0 && same_file(&named, &current))) {
        close(fd);
        return true;
    }
    if (in->fd >= 0) close(in->fd);
    in->fd = fd;
    reset_document(in);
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

/* Validate the complete list before opening any documents. Paths remain
 * packed in this buffer for the lifetime of the name watches. */
static char *read_manifest(int *total) {
    enum { MAX_BYTES = 1024 * 1024, MAX_FILES = 4096 };
    bool from_stdin = !strcmp(manifest, "-");
    int fd = from_stdin ? STDIN_FILENO : open_input(manifest, false);
    if (fd < 0) {
        fprintf(stderr, "tail: %s: %s\n", manifest, strerror(errno));
        return NULL;
    }
    char *paths = malloc(MAX_BYTES + 1);
    const char *error = paths ? NULL : "out of memory";
    size_t used = 0, start = 0;
    *total = 0;
    while (!error) {
        size_t room = MAX_BYTES + 1 - used;
        ssize_t n = read_block(fd, paths + used, room < 8192 ? room : 8192);
        if (n <= 0) {
            if (n < 0) error = strerror(errno);
            else if (used != start) error = "missing terminating NUL";
            break;
        }
        size_t end = used + n;
        if (end > MAX_BYTES) error = "manifest exceeds 1 MiB";
        for (; !error && used < end; used++) {
            if (*total == MAX_FILES) error = "too many files";
            else if (!paths[used]) {
                if (used == start) error = "empty file name";
                else {
                    ++*total;
                    start = used + 1;
                }
            } else if (used - start >= PATH_MAX - 1) error = "path too long";
        }
    }
    if (!from_stdin && close(fd) < 0 && !error) error = strerror(errno);
    if (error) {
        fprintf(stderr, "tail: %s: record %d: %s\n", manifest, *total + 1, error);
        free(paths);
        return NULL;
    }
    return paths;
}

static const char usage[] =
    "Usage: tail [-f | -F] [-n COUNT | -c COUNT] [--encoding=NAME]\n"
    "            [--files0-from=FILE | [--] FILE ...]\n"
    "  --files0-from=FILE  Read literal NUL-terminated regular file paths (FILE=- for stdin).\n"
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
        if (!strncmp(argv[i], "--files0-from=", 14) || !strcmp(argv[i], "--files0-from")) {
            const char *file = argv[i][13] ? argv[i] + 14 : argv[++i];
            if (manifest || !file || !*file) {
                fprintf(stderr, "tail: specify one nonempty --files0-from=FILE\n");
                return 1;
            }
            manifest = file;
            continue;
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

    if (manifest && i < argc) {
        fprintf(stderr, "tail: cannot combine --files0-from with file operands\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    if (!metadata(STDOUT_FILENO, &output)) {
        perror("tail: standard output");
        return 1;
    }
    int total = i < argc ? argc - i : 1;
    char *paths = manifest ? read_manifest(&total) : NULL;
    if (manifest && !paths) return 1;
    if (!total) {
        free(paths);
        return 0;
    }
    headers = total > 1;
    struct input *inputs = calloc(total, sizeof(*inputs));
    if (!inputs) {
        perror("tail");
        free(paths);
        return 1;
    }
    int events = follow ? inotify_init1(IN_NONBLOCK | IN_CLOEXEC) : -1;
    int status = 0, active = 0;
    char *path = paths;
    for (int j = 0; j < total; j++) {
        struct input *in = &inputs[j];
        if (path) {
            in->path = path;
            path += strlen(path) + 1;
        } else if (i < argc && strcmp(argv[i + j], "-")) in->path = argv[i + j];
        watch_input(events, in->path);
        in->fd = in->path ? open_input(in->path, manifest != NULL) : STDIN_FILENO;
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
    free(paths);
    return status;
}
