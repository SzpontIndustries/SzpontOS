#define _XOPEN_SOURCE 700
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

enum field { LINES, WORDS, CHARS, BYTES, WIDTH, FIELD_COUNT };
static bool show[FIELD_COUNT];

struct counts {
    unsigned long value[FIELD_COUNT];
};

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

static bool wc_fd(int fd, struct counts *out, bool *malformed) {
    char buf[8192];
    mbstate_t state = {0};
    unsigned long column = 0;
    bool in_word = false;
    bool text = show[WORDS] || show[CHARS] || show[WIDTH];

    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (show[BYTES] && !add(&out->value[BYTES], n)) return false;
        if (!text && !show[LINES] && n) continue;

        /* At EOF flush an incomplete prefix as one replacement character. */
        for (ssize_t i = 0; i < n || (!n && !mbsinit(&state));) {
            wchar_t c;
            if (text && (!mbsinit(&state) || (unsigned char)buf[i] >= 0x80)) {
                bool pending = !mbsinit(&state);
                size_t used = n ? mbrtowc(&c, buf + i, 1, &state) : (size_t)-1;
                if (used == (size_t)-1) {
                    /* Replace the bad prefix, retrying the first byte after it. */
                    *malformed = true;
                    state = (mbstate_t){0};
                    c = 0xfffd;
                    if (!pending) i++;
                } else {
                    i++;
                    if (used == (size_t)-2) continue;
                }
            } else {
                c = (unsigned char)buf[i++];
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
        if (!n) return true;
    }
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
        int n = snprintf(buf + len, sizeof(buf) - len, "%7lu", counts->value[i]);
        if (n < 0 || (size_t)n >= sizeof(buf) - len) {
            errno = EOVERFLOW;
            return false;
        }
        len += n;
    }
    buf[len++] = name ? ' ' : '\n';
    return write_all(buf, len) && (!name || (write_all(name, strlen(name)) && write_all("\n", 1)));
}

int main(int argc, char **argv) {
    int first = 1;
    for (; first < argc; first++) {
        const char *arg = argv[first];
        if (arg[0] != '-' || !arg[1]) break;
        if (!strcmp(arg, "--")) {
            first++;
            break;
        }
        for (const char *p = arg + 1; *p; p++) {
            switch (*p) {
            case 'l': show[LINES] = true; break;
            case 'w': show[WORDS] = true; break;
            case 'm': show[CHARS] = true; break;
            case 'c': show[BYTES] = true; break;
            case 'L': show[WIDTH] = true; break;
            default:
                fprintf(stderr, "Usage: wc [-lwmcL] [--] [file ...]\n");
                return 1;
            }
        }
    }
    if (!show[LINES] && !show[WORDS] && !show[CHARS] && !show[BYTES] && !show[WIDTH])
        show[LINES] = show[WORDS] = show[BYTES] = true;
    if ((show[WORDS] || show[CHARS] || show[WIDTH]) && !setlocale(LC_CTYPE, "C.UTF-8")) {
        fprintf(stderr, "wc: UTF-8 locale unavailable\n");
        return 1;
    }

    struct counts total = {0};
    int status = 0;
    int files = argc - first;
    for (int i = 0; i < (files ? files : 1); i++) {
        const char *name = files ? argv[first + i] : "standard input";
        bool input = !files || !strcmp(name, "-");
        int fd = STDIN_FILENO;
        if (!input) {
            do {
                fd = open(name, O_RDONLY);
            } while (fd < 0 && errno == EINTR);
            if (fd < 0) {
                fprintf(stderr, "wc: %s: %s\n", name, strerror(errno));
                status = 1;
                continue;
            }
        }

        struct counts counts = {0};
        bool malformed = false;
        bool ok = wc_fd(fd, &counts, &malformed);
        if (!ok) {
            fprintf(stderr, "wc: %s: %s\n", name, errno == EOVERFLOW ? "count overflow" : strerror(errno));
            status = 1;
        }
        if (!input && close(fd) < 0) {
            fprintf(stderr, "wc: %s: close: %s\n", name, strerror(errno));
            status = 1;
        }
        if (!ok) continue;
        if (malformed) {
            fprintf(stderr, "wc: %s: invalid UTF-8 replaced with U+FFFD\n", name);
            status = 1;
        }
        if (!print_counts(&counts, files ? name : NULL)) goto output_error;
        if (files > 1 && !accumulate(&total, &counts)) {
            fprintf(stderr, "wc: total count overflow\n");
            return 1;
        }
    }
    if (files > 1 && !print_counts(&total, "total")) goto output_error;
    return status;

output_error:
    fprintf(stderr, "wc: standard output: %s\n", strerror(errno));
    return 1;
}
