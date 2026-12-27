#define _XOPEN_SOURCE 700
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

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

enum field { LINES, WORDS, CHARS, BYTES, WIDTH, FIELD_COUNT };
static bool show[FIELD_COUNT];
static Encoding encoding = RAW;

struct counts {
    unsigned long value[FIELD_COUNT];
};

static enum { TOTAL_AUTO, TOTAL_ALWAYS, TOTAL_ONLY, TOTAL_NEVER } mode;
static struct counts total;
static int status;
static unsigned operands; /* Saturates at two: auto only needs to know whether there are multiple files. */
static bool total_overflow;

static bool add(unsigned long *count, unsigned long amount) {
    if (amount > ULONG_MAX - *count) {
        errno = EOVERFLOW;
        return false;
    }
    *count += amount;
    return true;
}

static bool separator(wchar_t c) {
    /* Unicode White_Space also includes NEL and non-breaking spaces. */
    return iswspace(c) || c == 0x85 || c == 0xa0 || c == 0x2007 || c == 0x202f;
}

/* Consume only the malformed prefix, preserving the next complete character. */
static size_t bad_prefix(const struct decoder *d) {
    size_t remaining = d->end - d->pos;
    if (d->encoding == UTF16LE || d->encoding == UTF16BE)
        return remaining < 2 ? 1 : 2;
    const unsigned char *p = d->data + d->pos;
    if (d->encoding != UTF8 || p[0] < 0xc2 || p[0] > 0xf4) return 1;
    size_t width = p[0] < 0xe0 ? 2 : p[0] < 0xf0 ? 3 : 4;
    size_t i = 1;
    while (i < remaining && i < width && (p[i] & 0xc0) == 0x80) i++;
    return i;
}

static bool wc_fd(int fd, struct counts *out, const char *label) {
    struct decoder d = {.encoding = encoding};
    mbstate_t state = {0};
    unsigned long column = 0;
    bool in_word = false, malformed = false;
    bool text = show[WORDS] || show[CHARS] || show[WIDTH];

    for (;;) {
        ssize_t n = read(fd, d.data + d.end, sizeof(d.data) - d.end);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (show[BYTES] && !add(&out->value[BYTES], n)) return false;
        if (encoding == RAW && !text && !show[LINES] && n) continue;
        d.end += n;

        while (d.pos < d.end || (!n && !mbsinit(&state))) {
            wchar_t c;
            if (encoding != RAW) {
                unsigned scalar;
                int width = decode_scalar(&d, &scalar);
                if (!width && n) break;
                if (width <= 0) {
                    if (!malformed) {
                        fprintf(stderr, "wc: %s: %s at byte offset %zu replaced with U+FFFD\n",
                                label, width ? "invalid input encoding" : "incomplete sequence", d.offset);
                        malformed = true;
                        status = 1;
                    }
                    width = (int)bad_prefix(&d);
                    scalar = 0xfffd;
                }
                bool bom = !d.offset && scalar == 0xfeff;
                d.pos += width;
                if (!add(&d.offset, width)) return false;
                if (bom) continue;
                c = (wchar_t)scalar;
            } else if (text && (!mbsinit(&state) || d.data[d.pos] >= 0x80)) {
                bool pending = !mbsinit(&state);
                size_t used = n ? mbrtowc(&c, (const char *)d.data + d.pos, 1, &state) : (size_t)-1;
                if (used == (size_t)-1) {
                    /* Replace the bad prefix, retrying the first byte after it. */
                    malformed = true;
                    state = (mbstate_t){0};
                    c = 0xfffd;
                    if (!pending) d.pos++;
                } else {
                    d.pos++;
                    if (used == (size_t)-2) continue;
                }
            } else {
                c = d.data[d.pos++];
            }

            if (show[LINES] && c == '\n' && !add(&out->value[LINES], 1)) return false;
            if (show[CHARS] && !add(&out->value[CHARS], 1)) return false;
            if (show[WORDS]) {
                bool word = !separator(c);
                if (word && !in_word && !add(&out->value[WORDS], 1)) return false;
                in_word = word;
            }
            if (show[WIDTH]) {
                if (c == '\n' || c == '\r' || c == '\f') {
                    column = 0;
                } else {
                    int width = c == '\t' ? 8 - (int)(column % 8) : wcwidth(c);
                    if (width > 0 && !add(&column, width)) return false;
                    if (column > out->value[WIDTH]) out->value[WIDTH] = column;
                }
            }
        }
        if (!n) break;
        /* Keep up to three bytes of a split BOM, scalar or surrogate pair. */
        d.end -= d.pos;
        if (d.end) memmove(d.data, d.data + d.pos, d.end);
        d.pos = 0;
    }
    if (encoding == RAW && malformed) {
        fprintf(stderr, "wc: %s: invalid UTF-8 replaced with U+FFFD\n", label);
        status = 1;
    }
    return true;
}

static bool accumulate(struct counts *total, const struct counts *file) {
    for (int i = 0; i < WIDTH; i++) {
        if (!add(&total->value[i], file->value[i])) return false;
    }
    if (file->value[WIDTH] > total->value[WIDTH]) total->value[WIDTH] = file->value[WIDTH];
    return true;
}

static bool write_all(const char *p, size_t len) {
    while (len) {
        ssize_t n = write(STDOUT_FILENO, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (!n) errno = EIO;
        if (n <= 0) return false;
        p += n;
        len -= n;
    }
    return true;
}

static bool print_counts(const struct counts *counts, const char *name) {
    char buf[FIELD_COUNT * 21 + 1];
    size_t len = 0;
    for (int i = 0; i < FIELD_COUNT; i++) {
        if (!show[i]) continue;
        if (len) buf[len++] = ' ';
        int n = snprintf(buf + len, sizeof(buf) - len, mode == TOTAL_ONLY ? "%lu" : "%7lu", counts->value[i]);
        if (n < 0 || (size_t)n >= sizeof(buf) - len) {
            errno = EOVERFLOW;
            return false;
        }
        len += n;
    }
    buf[len++] = name ? ' ' : '\n';
    return write_all(buf, len) && (!name || (write_all(name, strlen(name)) && write_all("\n", 1)));
}

static int open_input(const char *name) {
    if (!name || !strcmp(name, "-")) return STDIN_FILENO;
    int fd;
    do {
        fd = open(name, O_RDONLY);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

/* Document errors are recoverable; only an output failure stops the stream. */
static bool count_file(const char *name) {
    if (operands < 2) operands++;
    const char *label = name ? name : "standard input";
    int fd = open_input(name);
    if (fd < 0) {
        fprintf(stderr, "wc: %s: %s\n", label, strerror(errno));
        status = 1;
        return true;
    }

    struct counts counts = {0};
    bool ok = wc_fd(fd, &counts, label);
    if (!ok) {
        fprintf(stderr, "wc: %s: %s\n", label, errno == EOVERFLOW ? "count overflow" : strerror(errno));
        status = 1;
    }
    if (name && strcmp(name, "-") && close(fd) < 0) {
        fprintf(stderr, "wc: %s: close: %s\n", label, strerror(errno));
        status = 1;
    }
    if (!ok) return true;
    if (mode != TOTAL_ONLY && !print_counts(&counts, name)) return false;
    if (mode != TOTAL_NEVER && !total_overflow && !accumulate(&total, &counts)) {
        fprintf(stderr, "wc: total count overflow\n");
        total_overflow = true;
        status = 1;
    }
    return true;
}

static bool count_list(int fd, const char *source, bool from_stdin) {
    char buf[8192], path[PATH_MAX];
    size_t len = 0;
    unsigned long record = 0;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "wc: file list %s: read: %s\n", source, strerror(errno));
            status = 1;
            return true;
        }
        if (!n) {
            if (len) {
                fprintf(stderr, "wc: file list %s: record %lu: missing terminating NUL\n", source, record);
                status = 1;
            }
            return true;
        }
        for (ssize_t i = 0; i < n; i++) {
            if (!len && !add(&record, 1)) {
                fprintf(stderr, "wc: file list %s: record number overflow\n", source);
                status = 1;
                return true;
            }
            if (buf[i]) {
                /* Discard the rest of an oversized record up to its NUL. */
                if (len < sizeof(path)) path[len++] = buf[i];
                continue;
            }
            const char *error = NULL;
            if (!len) error = "empty file name";
            else if (len == sizeof(path)) error = strerror(ENAMETOOLONG);
            else if (from_stdin && len == 1 && path[0] == '-')
                error = "cannot read '-' while standard input supplies the file list";
            if (error) {
                fprintf(stderr, "wc: file list %s: record %lu: %s\n", source, record, error);
                status = 1;
            } else {
                path[len] = '\0';
                if (!count_file(path)) return false;
            }
            len = 0;
        }
    }
}

int main(int argc, char **argv) {
    const char *list = NULL;
    int first = 1;
    for (; first < argc; first++) {
        const char *arg = argv[first];
        if (arg[0] != '-' || !arg[1]) break;
        if (!strcmp(arg, "--")) {
            first++;
            break;
        }
        if (!strncmp(arg, "--encoding=", 11) || !strcmp(arg, "--encoding")) {
            const char *name = arg[10] == '=' ? arg + 11 : argv[++first];
            if (!name || !parse_encoding(name, &encoding)) {
                fprintf(stderr, "wc: invalid --encoding: %s\n", name ? name : "missing argument");
                return 1;
            }
            continue;
        }
        if (!strncmp(arg, "--files0-from=", 14)) {
            if (list || !arg[14]) {
                fprintf(stderr, "wc: specify one nonempty --files0-from=FILE\n");
                return 1;
            }
            list = arg + 14;
            continue;
        }
        if (!strncmp(arg, "--total=", 8)) {
            const char *value = arg + 8;
            if (!strcmp(value, "auto")) mode = TOTAL_AUTO;
            else if (!strcmp(value, "always")) mode = TOTAL_ALWAYS;
            else if (!strcmp(value, "only")) mode = TOTAL_ONLY;
            else if (!strcmp(value, "never")) mode = TOTAL_NEVER;
            else {
                fprintf(stderr, "wc: invalid --total mode: %s\n", value);
                return 1;
            }
            continue;
        }
        for (const char *p = arg + 1; *p; p++) {
            switch (*p) {
            case 'l': show[LINES] = true; break;
            case 'w': show[WORDS] = true; break;
            case 'm': show[CHARS] = true; break;
            case 'c': show[BYTES] = true; break;
            case 'L': show[WIDTH] = true; break;
            default:
                fprintf(stderr, "Usage: wc [-lwmcL] [--encoding=NAME] [--total=auto|always|only|never]\n"
                                "          [--files0-from=FILE | [--] file ...]\n"
                                "  NAME: auto (UTF BOM, otherwise UTF-8), UTF-8, UTF-16LE, UTF-16BE,\n"
                                "        Windows-1250 or ISO-8859-2. Only -c includes the initial BOM.\n");
                return 1;
            }
        }
    }
    if (list && first < argc) {
        fprintf(stderr, "wc: file operands cannot be combined with --files0-from\n");
        return 1;
    }
    if (!show[LINES] && !show[WORDS] && !show[CHARS] && !show[BYTES] && !show[WIDTH])
        show[LINES] = show[WORDS] = show[BYTES] = true;
    if ((show[WORDS] || show[CHARS] || show[WIDTH]) && !setlocale(LC_CTYPE, "C.UTF-8")) {
        fprintf(stderr, "wc: UTF-8 locale unavailable\n");
        return 1;
    }

    if (list) {
        bool from_stdin = !strcmp(list, "-");
        const char *source = from_stdin ? "standard input" : list;
        int fd = open_input(list);
        if (fd < 0) {
            fprintf(stderr, "wc: file list %s: %s\n", source, strerror(errno));
            return 1;
        }
        bool ok = count_list(fd, source, from_stdin);
        int saved = errno;
        if (!from_stdin && close(fd) < 0) {
            fprintf(stderr, "wc: file list %s: close: %s\n", source, strerror(errno));
            status = 1;
        }
        if (!ok) {
            errno = saved;
            goto output_error;
        }
    } else if (first == argc) {
        if (!count_file(NULL)) goto output_error;
    } else {
        for (int i = first; i < argc; i++)
            if (!count_file(argv[i])) goto output_error;
    }
    if (!total_overflow && mode != TOTAL_NEVER && (mode != TOTAL_AUTO || operands > 1) &&
        !print_counts(&total, mode == TOTAL_ONLY ? NULL : "total")) goto output_error;
    return status;

output_error:
    fprintf(stderr, "wc: standard output: %s\n", strerror(errno));
    return 1;
}
