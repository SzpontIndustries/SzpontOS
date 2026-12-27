#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/syscall.h>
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
    size_t offset, pos, end;
    unsigned char data[4096];
    const char *error;
};

static unsigned unit16(const unsigned char *p, Encoding enc) {
    return enc == UTF16LE ? p[0] | (p[1] << 8) : (p[0] << 8) | p[1];
}

/* Return the source width, zero for a short read, or -1 for invalid input. */
static int decode_scalar(struct decoder *d, unsigned *scalar) {
    const unsigned char *p = d->data + d->pos;
    size_t len = d->end - d->pos;
    unsigned c = p[0];
    if (d->encoding == AUTO) {
        if (len == 1 && (c == 0xff || c == 0xfe)) return 0;
        if (c == 0xff && p[1] == 0xfe) d->encoding = UTF16LE;
        else if (c == 0xfe && p[1] == 0xff) d->encoding = UTF16BE;
        else d->encoding = UTF8;
    }
    if (d->encoding == WINDOWS1250 || d->encoding == ISO88592) {
        *scalar = legacy_scalar(d->encoding, c);
        return *scalar ? 1 : -1;
    }
    if (d->encoding == UTF16LE || d->encoding == UTF16BE) {
        if (len < 2) return 0;
        c = unit16(p, d->encoding);
        if ((!d->offset && c == 0xfffe) || (c >= 0xdc00 && c <= 0xdfff)) return -1;
        if (c >= 0xd800 && c <= 0xdbff) {
            if (len < 4) return 0;
            unsigned low = unit16(p + 2, d->encoding);
            if (low < 0xdc00 || low > 0xdfff) return -1;
            *scalar = 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00);
            return 4;
        }
        *scalar = c;
        return 2;
    }
    if (c < 128) {
        *scalar = c;
        return 1;
    }
    if (c < 0xc2 || c > 0xf4) return -1;
    int width = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    c &= 0x7f >> width;
    for (int i = 1; i < width; i++) {
        if ((size_t)i >= len) return 0;
        if ((p[i] & 0xc0) != 0x80) return -1;
        c = (c << 6) | (p[i] & 63);
    }
    if ((width == 3 && c < 0x800) || (width == 4 && c < 0x10000) ||
        (c >= 0xd800 && c <= 0xdfff) || c > 0x10ffff) return -1;
    *scalar = c;
    return width;
}

#define BLOCK_SIZE 16384

struct limit {
    uint64_t count;
    bool bytes;
    bool omit;
};

static bool parse_count(const char *s, struct limit *limit) {
    limit->omit = *s == '-';
    if (*s == '-' || *s == '+') s++;
    if (!*s) return false;
    uint64_t value = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return false;
        unsigned digit = *s - '0';
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    limit->count = value;
    return true;
}

static bool write_all(const char *data, size_t len) {
    while (len) {
        ssize_t n = write(STDOUT_FILENO, data, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (!n) errno = EIO;
            return false;
        }
        data += n;
        len -= n;
    }
    return true;
}

static ssize_t read_block(int fd, void *data, size_t len) {
    ssize_t n;
    do {
        n = read(fd, data, len);
    } while (n < 0 && errno == EINTR);
    return n;
}

static off_t seek_relative(int fd, off_t offset) {
    off_t pos;
    do {
        pos = lseek(fd, offset, SEEK_CUR);
    } while (pos < 0 && errno == EINTR);
    return pos;
}

static bool can_rewind(int fd) {
    /* A successful SEEK_CUR alone doesn't distinguish pipes on SzpontOS. */
    struct stat st;
    while (fstat(fd, &st) < 0) {
        if (errno != EINTR) return false;
    }
    return (S_ISREG(st.st_mode) || S_ISBLK(st.st_mode)) && seek_relative(fd, 0) >= 0;
}

enum result { OK, INPUT_ERROR, OUTPUT_ERROR };

/* Leave at least four output bytes for each scalar. Only rewind source bytes,
 * never the (possibly different) length of the converted UTF-8 suffix. */
static ssize_t read_decoded(int fd, struct decoder *d, char *out, size_t capacity,
                            uint64_t *lines, bool rewindable) {
    size_t used = 0;
    while (capacity - used >= 4) {
        if (d->pos < d->end) {
            unsigned c;
            int width = decode_scalar(d, &c);
            if (width < 0) {
                d->error = "invalid input encoding";
                return used ? (ssize_t)used : -1;
            }
            if (width) {
                if (d->offset || c != 0xfeff) used += encode_utf8(out + used, c);
                d->offset += width;
                d->pos += width;
                if (lines && c == '\n' && --*lines == 0) {
                    if (d->pos < d->end && seek_relative(fd, -(off_t)(d->end - d->pos)) < 0)
                        return -1;
                    break;
                }
                continue;
            }
        }
        if (used) break; /* Deliver available lines before blocking again. */
        size_t carry = d->end - d->pos;
        if (carry) memmove(d->data, d->data + d->pos, carry);
        d->pos = 0;
        d->end = carry;
        size_t want = sizeof(d->data) - carry;
        if (lines && !rewindable && *lines < want) want = *lines;
        ssize_t n = read_block(fd, d->data + carry, want);
        if (n < 0) return -1;
        if (!n) {
            if (!carry) return 0;
            d->error = "incomplete sequence";
            return -1;
        }
        d->end += n;
    }
    return used;
}

static enum result prefix(int fd, struct limit limit, struct decoder *d) {
    if (!limit.count) return OK;
    bool rewindable = !limit.bytes && can_rewind(fd);
    char buf[BLOCK_SIZE];
    size_t used = 0;
    while (limit.count) {
        size_t want = sizeof(buf) - used;
        /* On streams each byte could be a newline. Never take the next record. */
        if (!d && !rewindable && limit.count < want) want = limit.count;
        ssize_t n = d ? read_decoded(fd, d, buf + used, want, &limit.count, rewindable)
                      : read_block(fd, buf + used, want);
        if (n <= 0) {
            int saved = errno;
            if (!write_all(buf, used)) return OUTPUT_ERROR;
            errno = saved;
            return n < 0 ? INPUT_ERROR : OK;
        }
        size_t end = used + n;
        bool flush = limit.bytes;
        if (d) {
            flush = memchr(buf + used, '\n', n) != NULL;
            used = end;
        } else if (limit.bytes) {
            limit.count -= n;
            used = end;
        } else {
            while (used < end) {
                if (buf[used++] != '\n') continue;
                flush = true;
                if (--limit.count == 0) break;
            }
            if (used < end && seek_relative(fd, -(off_t)(end - used)) < 0)
                return INPUT_ERROR;
        }
        if (flush || sizeof(buf) - used < (d ? 4u : 1u)) {
            if (!write_all(buf, used)) return OUTPUT_ERROR;
            used = 0;
        }
    }
    return OK;
}

struct block {
    struct block *next;
    size_t start, end;
    char data[BLOCK_SIZE];
};

/* Grow only with the actual suffix, even for counts close to UINT64_MAX.
 * Count line starts so an unterminated final record needs no EOF correction. */
static enum result omit_suffix(int fd, struct limit limit, struct decoder *d) {
    /* Negative zero omits nothing, including a partial final line. */
    if (!limit.count) limit.bytes = true;
    struct block *first = NULL, *last = NULL;
    int saved;
    bool line_start = true;
    enum result result = OK;
    for (;;) {
        if (!last || BLOCK_SIZE - last->end < (d ? 4u : 1u)) {
            struct block *b = malloc(sizeof(*b));
            if (!b) {
                errno = ENOMEM;
                result = INPUT_ERROR;
                break;
            }
            b->next = NULL;
            b->start = b->end = 0;
            if (last) last->next = b;
            else first = b;
            last = b;
        }
        char *data = last->data + last->end;
        size_t space = BLOCK_SIZE - last->end;
        ssize_t n = d ? read_decoded(fd, d, data, space, NULL, false)
                      : read_block(fd, data, space);
        if (n <= 0) {
            if (n < 0) result = INPUT_ERROR;
            break;
        }
        last->end += n;
        size_t records = n;
        if (!limit.bytes) {
            records = 0;
            for (ssize_t i = 0; i < n; i++) {
                if (line_start) records++;
                line_start = data[i] == '\n';
            }
        }
        size_t keep = records < limit.count ? records : limit.count;
        limit.count -= keep;
        size_t emit = records - keep;
        while (emit) {
            size_t start = first->start;
            if (limit.bytes) {
                size_t available = first->end - start;
                size_t take = emit < available ? emit : available;
                first->start += take;
                emit -= take;
            } else {
                while (emit && first->start < first->end) {
                    if (first->data[first->start++] == '\n') emit--;
                }
            }
            if (!write_all(first->data + start, first->start - start)) {
                result = OUTPUT_ERROR;
                goto done;
            }
            if (first->start == first->end && first != last) {
                struct block *old = first;
                first = first->next;
                free(old);
            }
        }
    }
done:
    saved = errno;
    while (first) {
        struct block *next = first->next;
        free(first);
        first = next;
    }
    errno = saved;
    return result;
}

#include "head_collection.h"

int main(int argc, char **argv) {
    struct limit limit = {.count = 10};
    Encoding encoding = RAW;
    bool byte_option = false;
    const char *manifest = NULL, *base = NULL;
    const char *usage = "Usage: head [-qv] [--encoding=NAME] [-n COUNT | -c COUNT]\n"
                        "            [--files0-from=FILE [--base=DIR] | [--] FILE ...]\n"
                        "  --files0-from=FILE  Literal NUL-terminated regular file names (- reads stdin).\n"
                        "    Up to 4096 entries and 1 MiB. A listed - is a file name.\n"
                        "  --base=DIR  Resolve relative entries beneath DIR; no .. or symlinks.\n"
                        "  --encoding=NAME  Convert lines to UTF-8; incompatible with -c.\n"
                        "    auto (UTF BOM, otherwise UTF-8), UTF-8, UTF-16LE, UTF-16BE,\n"
                        "    Windows-1250 (cp1250), ISO-8859-2 (latin2)\n";
    int headers = 0;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        if (!strcmp(argv[i], "--help")) {
            fputs(usage, stdout);
            return 0;
        }
        if (!strncmp(argv[i], "--files0-from=", 14) || !strcmp(argv[i], "--files0-from")) {
            const char *file = argv[i][13] ? argv[i] + 14 : argv[++i];
            if (manifest || !file || !*file) {
                fputs("head: specify one nonempty --files0-from=FILE\n", stderr);
                return 1;
            }
            manifest = file;
            continue;
        }
        if (!strncmp(argv[i], "--base=", 7) || !strcmp(argv[i], "--base")) {
            const char *dir = argv[i][6] ? argv[i] + 7 : argv[++i];
            if (base || !dir || !*dir) {
                fputs("head: specify one nonempty --base=DIR\n", stderr);
                return 1;
            }
            base = dir;
            continue;
        }
        if (!strncmp(argv[i], "--encoding=", 11) || !strcmp(argv[i], "--encoding")) {
            const char *name = argv[i][10] ? argv[i] + 11 : argv[++i];
            if (!name || !parse_encoding(name, &encoding)) {
                fprintf(stderr, "head: invalid --encoding: %s\n", name ? name : "missing argument");
                return 1;
            }
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            if (*p == 'q' || *p == 'v') {
                headers = *p == 'v' ? 1 : -1;
                continue;
            }
            if (*p != 'n' && *p != 'c') {
                fputs(usage, stderr);
                return 1;
            }
            limit.bytes = *p == 'c';
            if (limit.bytes) byte_option = true;
            const char *arg = p[1] ? p + 1 : argv[++i];
            if (!arg || !parse_count(arg, &limit)) {
                fprintf(stderr, "head: invalid count for -%c: '%s'\n", *p, arg ? arg : "");
                return 1;
            }
            break;
        }
    }

    if (byte_option && encoding != RAW) {
        fprintf(stderr, "head: --encoding cannot be combined with -c\n");
        return 1;
    }
    if ((manifest && i < argc) || (base && !manifest)) {
        fputs(manifest ? "head: cannot combine --files0-from with file operands\n"
                       : "head: --base requires --files0-from\n", stderr);
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    int total = i < argc ? argc - i : 1;
    int root = -1;
    char *paths = NULL;
    struct stat output;
    if (manifest) {
        if (fstat(STDOUT_FILENO, &output)) {
            perror("head: standard output");
            return 1;
        }
        if (base) {
            root = open_retry(AT_FDCWD, base, O_DIRECTORY | O_NOFOLLOW);
            if (root < 0) {
                fprintf(stderr, "head: %s: %s\n", safe_name(base), strerror(errno));
                return 1;
            }
        }
        paths = read_manifest(manifest, root, &output, &total);
        if (!paths) {
            if (root >= 0) close(root);
            return 1;
        }
    }
    bool show = headers > 0 || (!headers && total > 1);
    bool printed = false;
    int status = 0;
    char *next = paths;
    for (int j = 0; j < total; ++j) {
        const char *path = next ? next : i < argc ? argv[i + j] : "-";
        if (next) next += strlen(next) + 1;
        bool from_stdin = !manifest && !strcmp(path, "-");
        const char *name = from_stdin ? "standard input" : safe_name(path);
        int fd = STDIN_FILENO;
        if (!from_stdin) {
            fd = manifest ? open_document(root, path, &output) : open_retry(AT_FDCWD, path, 0);
            if (fd < 0) {
                fprintf(stderr, "head: cannot open '%s': %s\n", name, strerror(errno));
                status = 1;
                continue;
            }
        }
        enum result result = OK;
        if (show) {
            if ((printed && !write_all("\n", 1)) || !write_all("==> ", 4) ||
                !write_all(name, strlen(name)) || !write_all(" <==\n", 5))
                result = OUTPUT_ERROR;
            printed = true;
        }
        struct decoder decoder = {.encoding = encoding};
        struct decoder *d = encoding == RAW ? NULL : &decoder;
        if (result == OK)
            result = limit.omit ? omit_suffix(fd, limit, d) : prefix(fd, limit, d);
        if (result != OK) {
            if (result == INPUT_ERROR && decoder.error)
                fprintf(stderr, "head: %s: %s at byte offset %zu\n", name, decoder.error, decoder.offset);
            else
                fprintf(stderr, "head: %s: %s\n", result == OUTPUT_ERROR ? "standard output" : name,
                        strerror(errno));
            status = 1;
        }
        if (!from_stdin && close(fd) < 0) {
            fprintf(stderr, "head: %s: %s\n", name, strerror(errno));
            status = 1;
        }
        if (result == OUTPUT_ERROR) break;
    }
    free(paths);
    if (root >= 0 && close(root)) {
        perror("head: close base directory");
        status = 1;
    }
    return status;
}
