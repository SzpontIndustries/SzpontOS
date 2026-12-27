#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "grep_encoding.h"

static Encoding encoding = RAW;
static bool number, nonblank, squeeze, ends, tabs, visible;
static struct stat output;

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

static void emit(const unsigned char *data, size_t len) {
    if (number || squeeze || ends || tabs || visible)
        transform(data, len);
    else
        write_all(data, len);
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

static int copy_stream(int fd, const char *name) {
    if (S_ISREG(output.st_mode)) {
        struct stat input;
        if (fstat(fd, &input) < 0) {
            fprintf(stderr, "cat: %s: %s\n", name, strerror(errno));
            return 1;
        }
        if (S_ISREG(input.st_mode) && input.st_dev == output.st_dev && input.st_ino == output.st_ino) {
            fprintf(stderr, "cat: %s: input file is output file\n", name);
            return 1;
        }
    }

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

int main(int argc, char *argv[]) {
    int files = 0;
    bool options = true;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!options || arg[0] != '-' || !arg[1]) {
            argv[++files] = argv[i];
        } else if (!strcmp(arg, "--")) {
            options = false;
        } else if (!strcmp(arg, "--help")) {
            puts("Usage: cat [-AbEenstTuv] [--encoding=NAME] [FILE ...]\n"
                 "  Copy bytes by default. Use - or omit FILE to read standard input.\n"
                 "  --encoding=NAME  Convert to UTF-8, stripping an initial BOM per file.\n"
                 "    auto (UTF BOM, otherwise UTF-8), UTF-8, UTF-16LE, UTF-16BE,\n"
                 "    Windows-1250 (cp1250), ISO-8859-2 (latin2)");
            return 0;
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

    signal(SIGPIPE, SIG_IGN);
    if (fstat(STDOUT_FILENO, &output) < 0) {
        fprintf(stderr, "cat: standard output: %s\n", strerror(errno));
        return 1;
    }
    int status = 0;
    if (!files) status = copy_stream(STDIN_FILENO, "standard input");
    for (int i = 1; i <= files; i++) {
        int from_stdin = !strcmp(argv[i], "-");
        int fd = from_stdin ? STDIN_FILENO : open(argv[i], O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "cat: %s: %s\n", argv[i], strerror(errno));
            status = 1;
            continue;
        }
        if (copy_stream(fd, from_stdin ? "standard input" : argv[i])) status = 1;
        if (!from_stdin && close(fd)) {
            fprintf(stderr, "cat: %s: %s\n", argv[i], strerror(errno));
            status = 1;
        }
    }
    if (pending_cr) transform(NULL, 0);
    return status;
}
