#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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

static Encoding encoding = RAW;
static bool number, nonblank, squeeze, ends, tabs, visible;
static struct stat output;
static bool join, need_boundary, document_start, leading_cr;

static void write_all(const unsigned char *data, size_t len) {
    while (len) {
        ssize_t n = write(STDOUT_FILENO, data, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            fprintf(stderr, "cat: standard output: %s\n", strerror(n < 0 ? errno : EIO));
            exit(1);
        }
        data += n;
        len -= n;
    }
}

/* All operands form one logical stream, including CRLF split across files. */
static bool pending_cr;

static void transform(const unsigned char *data, size_t len) {
    static bool line_start = true, previous_blank;
    static unsigned long line;
    unsigned char buf[8192];
    size_t used = 0;

    for (size_t i = 0; i < len || (!data && pending_cr);) {
        bool crlf = pending_cr && i < len && data[i] == '\n';
        bool lone_cr = pending_cr && !crlf;
        pending_cr = false;
        unsigned char c = lone_cr ? '\r' : data[i++];
        /* Delay the blank-line decision until a possible CRLF is complete. */
        if (!lone_cr && c == '\r' && ((ends && !visible) ||
            (encoding != RAW && line_start && (nonblank || squeeze)))) {
            pending_cr = true;
            continue;
        }
        /* Reserve space for a 20-digit number, tab and escaped byte. */
        if (sizeof(buf) - used < 32) {
            write_all(buf, used);
            used = 0;
        }
        if (line_start) {
            bool blank = c == '\n' && (!crlf || encoding != RAW);
            if (squeeze && blank && previous_blank) continue;
            previous_blank = blank;
            if (number && !(nonblank && blank))
                used += snprintf((char *)buf + used, sizeof(buf) - used, "%6lu\t", ++line);
        }
        line_start = c == '\n';
        if (line_start) {
            if (crlf) {
                if (ends || visible) {
                    buf[used++] = '^';
                    buf[used++] = 'M';
                } else {
                    buf[used++] = '\r';
                }
            }
            if (ends) buf[used++] = '$';
        } else if (c == '\t') {
            if (tabs) {
                buf[used++] = '^';
                c = 'I';
            }
        } else if (visible) {
            if (c >= 128) {
                buf[used++] = 'M';
                buf[used++] = '-';
                c -= 128;
            }
            if (c < 32 || c == 127) {
                buf[used++] = '^';
                c ^= 64;
            }
        }
        buf[used++] = c;
    }
    write_all(buf, used);
}

static void present(const unsigned char *data, size_t len) {
    if (number || squeeze || ends || tabs || visible)
        transform(data, len);
    else
        write_all(data, len);
}

/* Decide only after BOM removal, before numbering and escaping. Empty
 * documents leave the previous document's last byte in effect. */
static void emit(const unsigned char *data, size_t len) {
    if (!len) return;
    if (join) {
        if (document_start && need_boundary) {
            /* A leading CRLF can straddle two reads or decoder chunks. */
            if (!leading_cr && data[0] == '\r') {
                leading_cr = true;
                ++data;
                if (!--len) return;
            }
            if (data[0] != '\n') present((const unsigned char *)"\n", 1);
            if (leading_cr) present((const unsigned char *)"\r", 1);
            leading_cr = false;
        }
        document_start = false;
        need_boundary = data[len - 1] != '\n';
    }
    present(data, len);
}

static unsigned unit16(const unsigned char *p, Encoding enc) {
    return enc == UTF16LE ? p[0] | (p[1] << 8) : (p[0] << 8) | p[1];
}

/* Return input bytes consumed, zero for a short prefix, or -1 for malformed data. */
static int decode(const unsigned char *p, size_t len, Encoding enc, unsigned *scalar) {
    unsigned c = p[0];
    if (enc == WINDOWS1250 || enc == ISO88592) {
        *scalar = legacy_scalar(enc, c);
        return *scalar ? 1 : -1;
    }
    if (enc == UTF16LE || enc == UTF16BE) {
        if (len < 2) return 0;
        c = unit16(p, enc);
        if (c >= 0xdc00 && c <= 0xdfff) return -1;
        if (c >= 0xd800 && c <= 0xdbff) {
            if (len < 4) return 0;
            unsigned low = unit16(p + 2, enc);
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
    size_t width = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    if (len >= 2 && ((c == 0xe0 && p[1] < 0xa0) || (c == 0xed && p[1] >= 0xa0) ||
                     (c == 0xf0 && p[1] < 0x90) || (c == 0xf4 && p[1] >= 0x90))) return -1;
    c &= 0x7f >> width;
    for (size_t i = 1; i < width; i++) {
        if (i >= len) return 0;
        if ((p[i] & 0xc0) != 0x80) return -1;
        c = (c << 6) | (p[i] & 0x3f);
    }
    *scalar = c;
    return width;
}

static int check_input(int fd, const char *name, bool document) {
    if (!document && !S_ISREG(output.st_mode)) return 0;
    struct stat input;
    if (fstat(fd, &input) < 0) {
        fprintf(stderr, "cat: %s: %s\n", name, strerror(errno));
        return 1;
    }
    if (document && !S_ISREG(input.st_mode)) {
        fprintf(stderr, "cat: %s: expected a regular document\n", name);
        return 1;
    }
    if (S_ISREG(output.st_mode) && S_ISREG(input.st_mode) &&
        input.st_dev == output.st_dev && input.st_ino == output.st_ino) {
        fprintf(stderr, "cat: %s: input file is output file\n", name);
        return 1;
    }
    return 0;
}

static int copy_stream(int fd, const char *name) {
    document_start = true;
    unsigned char buffer[4096], utf8[4096];
    Encoding enc = encoding;
    size_t retained = 0, offset = 0;
    for (;;) {
        ssize_t count = read(fd, buffer + retained, sizeof(buffer) - retained);
        if (count < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "cat: %s: %s\n", name, strerror(errno));
            return 1;
        }
        if (!count) {
            if (!retained) return 0;
            fprintf(stderr, "cat: %s: incomplete sequence at byte offset %zu\n", name, offset);
            return 1;
        }
        if (enc == RAW) {
            emit(buffer, (size_t)count);
            continue;
        }

        size_t len = retained + (size_t)count, pos = 0, used = 0;
        if (enc == AUTO) {
            /* Only UTF-16 signatures need lookahead; UTF-8 BOM decodes to U+FEFF. */
            if (len == 1 && (buffer[0] == 0xff || buffer[0] == 0xfe)) {
                retained = 1;
                continue;
            }
            if (buffer[0] == 0xff && buffer[1] == 0xfe) enc = UTF16LE;
            else if (buffer[0] == 0xfe && buffer[1] == 0xff) enc = UTF16BE;
            else enc = UTF8;
        }
        while (pos < len) {
            unsigned c;
            int width = decode(buffer + pos, len - pos, enc, &c);
            if (!width) break;
            if (width < 0 || (!offset && c == 0xfffe && (enc == UTF16LE || enc == UTF16BE))) {
                emit(utf8, used);
                fprintf(stderr, "cat: %s: invalid input encoding at byte offset %zu\n", name, offset);
                return 1;
            }
            if (offset || c != 0xfeff) {
                if (sizeof(utf8) - used < 4) {
                    emit(utf8, used);
                    used = 0;
                }
                used += encode_utf8((char *)utf8 + used, c);
            }
            pos += width;
            offset += width;
        }
        emit(utf8, used);
        /* Keep at most three bytes, with offset pointing at their first byte. */
        retained = len - pos;
        if (retained) memmove(buffer, buffer + pos, retained);
    }
}

static int process_file(const char *name, bool literal, bool preflight) {
    bool from_stdin = !literal && !strcmp(name, "-");
    int fd = STDIN_FILENO;
    if (from_stdin) name = "standard input";
    else {
        int flags = O_RDONLY | (literal ? O_NONBLOCK | O_NOCTTY : 0);
        do fd = open(name, flags); while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            fprintf(stderr, "cat: %s: %s\n", name, strerror(errno));
            return 1;
        }
    }
    int status = check_input(fd, name, literal);
    if (!status && !preflight) {
        status = copy_stream(fd, name);
        if (leading_cr) {
            present((const unsigned char *)"\n\r", 2);
            leading_cr = false;
        }
    }
    if (!from_stdin && close(fd)) {
        fprintf(stderr, "cat: %s: %s\n", name, strerror(errno));
        status = 1;
    }
    return status;
}

enum { MANIFEST_BYTES = 1024 * 1024, MANIFEST_FILES = 4096 };

/* Keep the original NUL-separated records packed, including duplicates.
 * The extra byte distinguishes an exact-limit list from an oversized one. */
static int read_manifest(int fd, const char *source, char *paths, size_t *length) {
    size_t used = 0, start = 0, count = 0;
    const char *error = NULL;
    for (;;) {
        size_t room = MANIFEST_BYTES + 1 - used;
        ssize_t n = read(fd, paths + used, room < 8192 ? room : 8192);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            error = strerror(errno);
            break;
        }
        if (!n) {
            if (start != used) error = "missing terminating NUL";
            break;
        }
        if (used + n > MANIFEST_BYTES) {
            error = "manifest exceeds 1 MiB";
            break;
        }
        size_t end = used + n;
        for (; used < end; ++used) {
            if (count == MANIFEST_FILES) {
                error = "too many files";
                break;
            }
            if (!paths[used]) {
                if (used == start) {
                    error = "empty file name";
                    break;
                }
                start = used + 1;
                ++count;
            } else if (used - start >= PATH_MAX - 1) {
                error = "path too long";
                break;
            }
        }
        if (error) break;
    }
    if (error) {
        fprintf(stderr, "cat: %s: record %zu: %s\n", source, count + 1, error);
        return 1;
    }
    *length = used;
    return 0;
}

static int copy_manifest(const char *source) {
    bool from_stdin = !strcmp(source, "-");
    int fd = STDIN_FILENO;
    if (from_stdin) source = "standard input";
    else {
        do fd = open(source, O_RDONLY); while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            fprintf(stderr, "cat: %s: %s\n", source, strerror(errno));
            return 1;
        }
    }
    size_t length = 0;
    char *paths = malloc(MANIFEST_BYTES + 1);
    int status = check_input(fd, source, false);
    if (!paths) {
        fprintf(stderr, "cat: %s: out of memory\n", source);
        status = 1;
    }
    if (!status) status = read_manifest(fd, source, paths, &length);
    if (!from_stdin && close(fd)) {
        fprintf(stderr, "cat: %s: %s\n", source, strerror(errno));
        status = 1;
    }

    /* Bound descriptor usage. Check every path before emitting anything,
     * then check the actual reopened descriptor again in case it changed. */
    for (size_t i = 0; !status && i < length; i += strlen(paths + i) + 1)
        status = process_file(paths + i, true, true);
    if (!status) {
        for (size_t i = 0; i < length; i += strlen(paths + i) + 1)
            status |= process_file(paths + i, true, false);
    }
    free(paths);
    return status;
}

int main(int argc, char *argv[]) {
    int files = 0;
    const char *manifest = NULL;
    bool options = true;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!options || arg[0] != '-' || !arg[1]) {
            argv[++files] = argv[i];
        } else if (!strcmp(arg, "--")) {
            options = false;
        } else if (!strcmp(arg, "--help")) {
            puts("Usage: cat [-AbEenstTuv] [--encoding=NAME] [--join] [--files0-from=FILE | FILE ...]\n"
                 "  Copy bytes by default. Use - or omit FILE to read standard input.\n"
                 "  --files0-from=FILE  Read NUL-terminated regular file paths from FILE\n"
                 "    (- for stdin; records including - are literal; max 4096 paths, 1 MiB).\n"
                 "  --join  Insert a missing newline between nonempty documents.\n"
                 "  --encoding=NAME  Convert to UTF-8, stripping an initial BOM per file.\n"
                 "    auto (UTF BOM, otherwise UTF-8), UTF-8, UTF-16LE, UTF-16BE,\n"
                 "    Windows-1250 (cp1250), ISO-8859-2 (latin2)");
            return 0;
        } else if (!strcmp(arg, "--join")) {
            join = true;
        } else if (!strncmp(arg, "--files0-from=", 14) || !strcmp(arg, "--files0-from")) {
            const char *source = arg[13] ? arg + 14 : argv[++i];
            if (manifest || !source || !*source) {
                fprintf(stderr, "cat: specify one nonempty --files0-from=FILE\n");
                return 1;
            }
            manifest = source;
        } else if (!strncmp(arg, "--encoding=", 11) || !strcmp(arg, "--encoding")) {
            const char *name = arg[10] ? arg + 11 : argv[++i];
            if (!name || !parse_encoding(name, &encoding)) {
                fprintf(stderr, "cat: invalid --encoding: %s\n", name ? name : "missing argument");
                return 1;
            }
        } else {
            for (const char *p = arg + 1; *p; p++) {
                switch (*p) {
                case 'n': number = true; break;
                case 'b': number = nonblank = true; break;
                case 's': squeeze = true; break;
                case 'E': ends = true; break;
                case 'T': tabs = true; break;
                case 'v': visible = true; break;
                case 'e': visible = ends = true; break;
                case 't': visible = tabs = true; break;
                case 'A': visible = ends = tabs = true; break;
                case 'u': break; /* Each read is already written immediately. */
                default:
                    fprintf(stderr, "cat: invalid option -- '%c'\n", *p);
                    return 1;
                }
            }
        }
    }

    if (manifest && files) {
        fprintf(stderr, "cat: cannot combine --files0-from with file operands\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    if (fstat(STDOUT_FILENO, &output) < 0) {
        fprintf(stderr, "cat: standard output: %s\n", strerror(errno));
        return 1;
    }
    int status = 0;
    if (manifest) status = copy_manifest(manifest);
    else if (!files) status = process_file("-", false, false);
    else for (int i = 1; i <= files; i++) status |= process_file(argv[i], false, false);
    if (pending_cr) transform(NULL, 0);
    return status;
}
