/*
 * SzpontOS - POSIX grep (Pattern matching utility)
 * Inspired by FreeBSD usr.bin/grep/
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <locale.h>
#include <regex.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wctype.h>
#include "grep_encoding.h"

static struct {
    bool ignore_case, invert, number, count, quiet, whole, word, null_names;
    enum { LIST_NONE, LIST_MATCH, LIST_WITHOUT } list;
    Encoding encoding;
    enum { BINARY_REPORT, BINARY_TEXT, BINARY_SKIP } binary;
    bool recursive, follow, color, multiple, only, context, column;
    size_t before, after, limit;
    char syntax, prefix;
} opt = {.limit = (size_t)-1};
static bool found, failed, output_failed;

typedef struct {
    char *text;
    size_t len;
    regex_t regex;
    regmatch_t next;
} Pattern;

static Pattern *patterns;
static size_t npatterns, capacity;

static void usage(void) {
    fprintf(stderr, "Usage: grep [-ivnclLZqxwHhoaI] [-rR] [-EF] [-A N] [-B N] [-C N] [-m N]\n"
                    "            [--column] [--encoding=NAME] [--files0-from=FILE] [-e pattern] [-f file]\n"
                    "            [pattern] [file ...]\n"
                    "  --files0-from=FILE  Read literal NUL-terminated paths instead of file operands\n"
                    "                      (- for stdin; cannot share stdin with -f -)\n"
                    "  --include=GLOB      Search matching files\n"
                    "  --exclude=GLOB      Skip matching files\n"
                    "  --exclude-dir=GLOB  Skip matching directories and their contents\n"
                    "  --exclude-from=FILE Add exclusions from nonempty UTF-8 lines (- for stdin)\n"
                    "  Repeatable, case-sensitive globs match names (with /: supplied path).\n"
                    "  Last matching file rule wins; unmatched files are searched unless the\n"
                    "  first file rule is --include. Max 4096 rules, 4096 bytes each, 1 MiB total.\n"
                    "  --encoding=NAME  Input: auto (default; detect UTF BOM), UTF-8, UTF-16LE,\n"
                    "                   UTF-16BE, Windows-1250 (cp1250), ISO-8859-2 (latin2)\n"
                    "                   Patterns and decoded output use UTF-8\n"
                    "  --column  Print file:line:column:text (omit file with -h); one-based\n"
                    "            SzpontEdit graphemes, tab stops every 4 columns. Use the first\n"
                    "            match (including empty), or each non-empty match with -o.\n"
                    "            No column for context or -v; ignored with -c, -l, -L, -q.\n"
                    "  -A  Print N lines after each selected line\n"
                    "  -B  Print N lines before each selected line\n"
                    "  -C  Print N lines on both sides\n"
                    "  -o  Print only non-empty matches, one per line\n"
                    "  -m  Select at most N lines per file\n"
                    "  -r  Search recursively (default: .); follow only command-line links\n"
                    "  -R  Also follow symbolic links inside directories\n"
                    "  -E  Use extended regular expressions\n"
                    "  -F  Match fixed strings\n"
                    "  -e  Add a pattern (repeatable)\n"
                    "  -f  Add patterns from a file, one per line (- for stdin; repeatable)\n"
                    "  -x  Match the entire line\n"
                    "  -w  Match whole words only\n"
                    "  -a  Treat binary input as text\n"
                    "  -I  Skip binary input\n"
                    "  --binary-files=TYPE  binary (default), text, or without-match\n"
                    "  -i  Ignore case distinctions\n"
                    "  -v  Select non-matching lines\n"
                    "  -n  Print line numbers\n"
                    "  -H  Always print filename prefixes\n"
                    "  -h  Suppress filename prefixes\n"
                    "  -c  Count selected lines per file\n"
                    "  -l, --files-with-matches     List files with selected lines\n"
                    "  -L, --files-without-match    List files without selected lines\n"
                    "  -Z, --null  Write NUL after each filename instead of its usual separator\n"
                    "  -q  Stop silently at the first selected line\n");
}

static void report(const char *name) {
    int error = errno;
    fprintf(stderr, "grep: %s: %s\n", name, strerror(error ? error : EIO));
    failed = true;
}

static bool stopped(void) {
    return output_failed || (opt.quiet && found);
}

typedef struct {
    int fd;
    size_t pos, end;
    bool binary, has_nul, skip_lf;
    Encoding encoding;
    char data[32768];
} Input;

/* Keep unread bytes across repeated '-' operands, including after -m. */
static Input standard_input = {.fd = STDIN_FILENO};

/* Retain partial BOMs, code units and surrogate pairs across short reads. */
static int available(Input *in, size_t need) {
    if (in->end - in->pos >= need) return 1;
    in->end -= in->pos;
    memmove(in->data, in->data + in->pos, in->end);
    in->pos = 0;
    while (in->end < need) {
        ssize_t n;
        do n = read(in->fd, in->data + in->end, sizeof(in->data) - in->end);
        while (n < 0 && errno == EINTR);
        if (n <= 0) return n;
        in->end += n;
    }
    return 1;
}

static int invalid_encoding(void) {
    errno = EILSEQ;
    return -1;
}

static int start_input(Input *in) {
    /* Only wait for more pipe data while the prefix can still be a BOM. */
    static const struct { Encoding encoding; const char *bytes; } marks[] = {
        {UTF16LE, "\xff\xfe"}, {UTF16BE, "\xfe\xff"}, {UTF8, "\xef\xbb\xbf"}
    };
    in->encoding = opt.encoding == AUTO ? RAW : opt.encoding;
    if (opt.encoding == WINDOWS1250 || opt.encoding == ISO88592) return 0;
    for (size_t i = 0; i < sizeof(marks) / sizeof(marks[0]); ++i) {
        if (marks[i].encoding == UTF8 && opt.encoding != AUTO && opt.encoding != UTF8) continue;
        size_t n = 0;
        while (marks[i].bytes[n]) {
            int rc = available(in, n + 1);
            if (rc < 0) return -1;
            if (!rc || in->data[n] != marks[i].bytes[n]) break;
            ++n;
        }
        if (marks[i].bytes[n]) continue;
        if (opt.encoding != AUTO && opt.encoding != marks[i].encoding) return invalid_encoding();
        in->encoding = marks[i].encoding;
        in->pos = n;
        break;
    }
    return 0;
}

static unsigned unit16(const Input *in, size_t offset) {
    const unsigned char *p = (const unsigned char *)in->data + in->pos + offset;
    return in->encoding == UTF16LE ? p[0] | (p[1] << 8) : (p[0] << 8) | p[1];
}

static int next_scalar(Input *in) {
    if (in->encoding == WINDOWS1250 || in->encoding == ISO88592) {
        int c = legacy_scalar(in->encoding, (unsigned char)in->data[in->pos++]);
        return c ? c : invalid_encoding();
    }
    int rc = available(in, 2);
    if (rc <= 0) return rc < 0 ? -1 : invalid_encoding();
    unsigned c = unit16(in, 0);
    if (c >= 0xdc00 && c <= 0xdfff) return invalid_encoding();
    if (c >= 0xd800 && c <= 0xdbff) {
        rc = available(in, 4);
        if (rc <= 0) return rc < 0 ? -1 : invalid_encoding();
        unsigned low = unit16(in, 2);
        if (low < 0xdc00 || low > 0xdfff) return invalid_encoding();
        c = 0x10000 + ((c - 0xd800) << 10) + low - 0xdc00;
        in->pos += 2;
    }
    in->pos += 2;
    return c;
}

static size_t char_width(const char *line, size_t len);

static int read_line(Input *in, bool document, char **line, size_t *size, size_t *len) {
    *len = 0;
    for (;;) {
        if (in->pos == in->end) {
            int rc = available(in, 1);
            if (rc < 0) return -1;
            if (!rc) {
                if (!*len) return 0;
                break;
            }
            if (document && in->encoding == AUTO && start_input(in) < 0) return -1;
            if (in->pos == in->end) continue;
            if (in->encoding == RAW && memchr(in->data, 0, in->end)) {
                in->has_nul = true;
                in->binary = opt.binary != BINARY_TEXT;
            }
        }
        if (in->binary && opt.binary == BINARY_SKIP) return 0;
        char utf8[4];
        const char *src = in->data + in->pos;
        size_t n;
        int newline = 0;
        if (!document || in->encoding == RAW || in->encoding == UTF8) {
            size_t remaining = in->end - in->pos;
            bool split_cr = document && !in->has_nul;
            for (n = 0; n < remaining; ++n) {
                if (src[n] == '\n' || (split_cr && src[n] == '\r')) {
                    newline = src[n];
                    break;
                }
            }
            in->pos += n + (newline != 0);
        } else {
            int c = next_scalar(in);
            if (c < 0) return -1;
            if (c == '\r' || c == '\n') newline = c;
            src = utf8;
            n = newline ? 0 : encode_utf8(utf8, c);
        }
        if (in->skip_lf) {
            in->skip_lf = false;
            if (!n && newline == '\n') continue;
        }
        if (*len + n >= *size) {
            size_t next = *size ? *size : 256;
            while (next <= *len + n) {
                if (next > SSIZE_MAX / 2) {
                    errno = EOVERFLOW;
                    return -1;
                }
                next *= 2;
            }
            char *buf = realloc(*line, next);
            if (!buf) return -1;
            *line = buf;
            *size = next;
        }
        memcpy(*line + *len, src, n);
        *len += n;
        if (newline) {
            in->skip_lf = newline == '\r';
            break;
        }
    }
    /* Validate assembled lines so a block split cannot truncate a character. */
    if (in->encoding == UTF8) {
        for (size_t i = 0; i < *len;) {
            size_t width = char_width(*line + i, *len - i);
            if (width == 1 && (unsigned char)(*line)[i] >= 128) return invalid_encoding();
            i += width;
        }
    }
    return 1;
}

static void add_pattern(const char *text, size_t len) {
    if (npatterns == capacity) {
        if (capacity > SSIZE_MAX / sizeof(Pattern) / 2) {
            errno = EOVERFLOW;
            goto error;
        }
        capacity = capacity ? capacity * 2 : 8;
        Pattern *p = realloc(patterns, capacity * sizeof(*p));
        if (!p) goto error;
        patterns = p;
    }
    char *copy = malloc(len + 1);
    if (!copy) goto error;
    memcpy(copy, text, len);
    copy[len] = '\0';
    patterns[npatterns++] = (Pattern){.text = copy, .len = len};
    return;
error:
    report("patterns");
    exit(2);
}

static void add_patterns(const char *text) {
    for (;;) {
        const char *end = strchr(text, '\n');
        add_pattern(text, end ? (size_t)(end - text) : strlen(text));
        if (!end) break;
        text = end + 1;
    }
}

static bool load_patterns(const char *name) {
    Input local = {0}, *file = &standard_input;
    if (strcmp(name, "-")) {
        file = &local;
        do file->fd = open(name, O_RDONLY); while (file->fd < 0 && errno == EINTR);
        if (file->fd < 0) {
            report(name);
            return false;
        }
    }
    char *line = NULL;
    size_t size = 0, len;
    int status;
    while ((status = read_line(file, false, &line, &size, &len)) > 0)
        add_pattern(line, len);
    if (status < 0) report(name);
    free(line);
    if (file != &standard_input && close(file->fd) < 0) report(name);
    return !failed;
}

static bool literal_search(void) {
    return opt.syntax == 'F' && !opt.ignore_case;
}

static bool compile_patterns(void) {
    if (literal_search()) return true;
    int flags = 0;
    if (opt.ignore_case) flags |= REG_ICASE;
    if (opt.syntax) flags |= REG_EXTENDED;
    for (size_t i = 0; i < npatterns; ++i) {
        Pattern *p = &patterns[i];
        if (memchr(p->text, '\0', p->len)) {
            fprintf(stderr, "grep: NUL in pattern unsupported by regex engine\n");
            return false;
        }
        char *quoted = NULL;
        /* Reuse the engine's Unicode case folding for -Fi. */
        if (opt.syntax == 'F') {
            quoted = malloc(2 * p->len + 1);
            if (!quoted) {
                report("pattern");
                return false;
            }
            char *out = quoted;
            for (const char *s = p->text; *s; ++s) {
                if (strchr("\\.^$[()|*+?{", *s)) *out++ = '\\';
                *out++ = *s;
            }
            *out = '\0';
        }
        int err = regcomp(&p->regex, quoted ? quoted : p->text, flags);
        free(quoted);
        if (err) {
            char msg[128];
            regerror(err, &p->regex, msg, sizeof(msg));
            fprintf(stderr, "grep: invalid regex '%s': %s\n", p->text, msg);
            return false;
        }
    }
    return true;
}

/* Use UTF-8 boundaries even in the C locale, like the native regex engine.
 * Invalid bytes are individual characters. */
static size_t char_width(const char *line, size_t len) {
    const unsigned char *s = (const unsigned char *)line;
    if (s[0] < 0xc2 || s[0] > 0xf4) return 1;
    size_t n = s[0] < 0xe0 ? 2 : s[0] < 0xf0 ? 3 : 4;
    if (len < n) return 1;
    for (size_t i = 1; i < n; ++i)
        if ((s[i] & 0xc0) != 0x80) return 1;
    if ((s[0] == 0xe0 && s[1] < 0xa0) || (s[0] == 0xed && s[1] >= 0xa0) ||
        (s[0] == 0xf0 && s[1] < 0x90) || (s[0] == 0xf4 && s[1] >= 0x90)) return 1;
    return n;
}

static bool boundary(const char *line, size_t len, size_t pos) {
    if (pos == len || (line[pos] & 0xc0) != 0x80) return true;
    for (size_t i = 1; i <= 3 && i <= pos; ++i)
        if (char_width(line + pos - i, len - pos + i) > i) return false;
    return true;
}

static int find_literal(const Pattern *p, const char *line, size_t len, size_t start, regmatch_t *out) {
    if (opt.whole && p->len != len) return REG_NOMATCH;
    while (start <= len) {
        const char *hit = p->len ? memmem(line + start, len - start, p->text, p->len) : line + start;
        if (!hit) break;
        size_t pos = hit - line;
        if ((!opt.only && !opt.word) || (boundary(line, len, pos) && boundary(line, len, pos + p->len))) {
            *out = (regmatch_t){pos, pos + p->len};
            return 0;
        }
        start = pos + 1;
    }
    return REG_NOMATCH;
}

static size_t previous_char(const char *line, size_t pos) {
    for (size_t n = 1; n <= 4 && n <= pos; ++n) {
        if ((line[pos - n] & 0xc0) != 0x80)
            return char_width(line + pos - n, n) == n ? pos - n : pos - 1;
    }
    return pos - 1;
}

static unsigned scalar_at(const char *text, size_t width) {
    const unsigned char *s = (const unsigned char *)text;
    if (width == 1) return *s;
    unsigned c = *s & (0x7f >> width);
    for (size_t i = 1; i < width; ++i) c = (c << 6) | (s[i] & 63);
    return c;
}

typedef struct {
    size_t offset, column, next;
    unsigned previous;
} LineCursor;

/* Hits arrive in byte order. Walk each scalar once, mapping hits inside a
 * grapheme to its leading cursor position and an end anchor to the next one. */
static size_t match_column(LineCursor *cursor, const char *line, size_t len, size_t start) {
    while (cursor->offset <= start && cursor->offset < len) {
        const char *p = line + cursor->offset;
        size_t width = char_width(p, len - cursor->offset);
        unsigned c = scalar_at(p, width);
        if (editor_boundary(cursor->previous, c)) {
            cursor->column = cursor->next;
            cursor->next += c == '\t' ? 4 - cursor->column % 4 : 1;
        }
        cursor->previous = c;
        cursor->offset += width;
    }
    return 1 + (start == len ? cursor->next : cursor->column);
}

static bool word_char(const char *line, size_t len, size_t pos) {
    if (pos == len) return false;
    size_t width = char_width(line + pos, len - pos);
    unsigned c = scalar_at(line + pos, width);
    if (width == 1) return c == '_' || (c < 128 && iswalnum(c));
    return iswalnum(c) || (c >= 0x0300 && c <= 0x036f) ||
           (c >= 0x1ab0 && c <= 0x1aff) || (c >= 0x1dc0 && c <= 0x1dff) ||
           (c >= 0x20d0 && c <= 0x20ff) || (c >= 0xfe20 && c <= 0xfe2f);
}

static int find_candidate(const Pattern *p, const char *line, size_t len, size_t start, regmatch_t *out) {
    for (;;) {
        *out = (regmatch_t){start, len};
        int err = literal_search() ? find_literal(p, line, len, start, out)
                                   : regexec(&p->regex, line, 1, out, REG_STARTEND | (start ? REG_NOTBOL : 0));
        if (err || !opt.word || opt.whole) return err;
        start = out->rm_so;
        if (!start || !word_char(line, len, previous_char(line, start))) {
            for (;;) {
                size_t end = out->rm_eo;
                if (!word_char(line, len, end)) return 0;
                /* A shorter alternative at this same start can still win.
                 * Don't let the artificial right edge satisfy '$'. */
                if (opt.syntax == 'F' || end == start) break;
                do end = previous_char(line, end);
                while (end > start && word_char(line, len, end));
                if (word_char(line, len, end)) break;
                *out = (regmatch_t){start, end};
                int flags = REG_STARTEND | REG_NOTEOL | (start ? REG_NOTBOL : 0);
                err = regexec(&p->regex, line, 1, out, flags);
                if (err && err != REG_NOMATCH) return err;
                if (err || (size_t)out->rm_so != start) break;
            }
        }
        /* Resume after the first character, not the entire rejected hit:
         * a valid occurrence can overlap it. Skip impossible left edges. */
        while (start < len && word_char(line, len, start))
            start += char_width(line + start, len - start);
        if (start == len) return REG_NOMATCH;
        start += char_width(line + start, len - start);
    }
}

static int matches(const char *line, size_t len, const char *name, size_t number,
                   size_t start, regmatch_t *best) {
    bool have = false;
    for (size_t i = 0; i < npatterns; ++i) {
        Pattern *p = &patterns[i];
        /* Offset zero starts a new line. Reuse later hits and exhausted
         * patterns so repeated -o searches don't rescan the entire suffix. */
        if (!start || (p->next.rm_so >= 0 && (size_t)p->next.rm_so < start)) {
            int err = find_candidate(p, line, len, start, &p->next);
            if (err == REG_NOMATCH) p->next.rm_so = -1;
            else if (err) {
                char msg[128];
                regerror(err, &p->regex, msg, sizeof(msg));
                fprintf(stderr, "grep: %s:%zu: %s\n", name, number, msg);
                failed = true;
                return -1;
            }
        }
        regmatch_t hit = p->next;
        if (hit.rm_so < 0 || (opt.whole && (hit.rm_so || hit.rm_eo != (regoff_t)len))) continue;
        if (!have || hit.rm_so < best->rm_so || (hit.rm_so == best->rm_so && hit.rm_eo > best->rm_eo))
            *best = hit;
        have = true;
        if (!opt.only && (!opt.column || opt.invert || best->rm_so == 0)) break;
    }
    return have;
}

typedef struct SavedLine {
    struct SavedLine *next;
    size_t len;
    char text[];
} SavedLine;

typedef struct {
    SavedLine *head, *tail;
    size_t count;
} History;

static void discard_first(History *h) {
    SavedLine *first = h->head;
    h->head = first->next;
    if (!h->head) h->tail = NULL;
    --h->count;
    free(first);
}

/* Allocate only for actual, as yet unprinted lines, even for a huge -B. */
static bool remember(History *h, const char *line, size_t len) {
    if (h->count == opt.before) discard_first(h);
    SavedLine *item = malloc(sizeof(*item) + len);
    if (!item) return false;
    item->next = NULL;
    item->len = len;
    memcpy(item->text, line, len);
    if (h->tail) h->tail->next = item;
    else h->head = item;
    h->tail = item;
    ++h->count;
    return true;
}

static bool emit_name(const char *name, char sep) {
    size_t len = strlen(name);
    return fwrite(name, 1, len, stdout) == len &&
           fputc(opt.null_names ? '\0' : sep, stdout) != EOF && !ferror(stdout);
}

static bool emit(const char *prefix, size_t number, size_t column, char sep, const char *text, size_t len) {
    if (prefix && opt.color) {
        if (printf("\033[35m%s\033[0m%c", prefix, sep) < 0) return false;
    } else if (prefix && !emit_name(prefix, sep)) return false;
    if (opt.number && printf(opt.color ? "\033[32m%zu\033[0m%c" : "%zu%c", number, sep) < 0) return false;
    /* TerminalSession needs a space after the diagnostic token on a TTY. */
    if (column && printf(opt.color ? "\033[32m%zu\033[0m: " : "%zu:", column) < 0) return false;
    return fwrite(text, 1, len, stdout) == len && fputc('\n', stdout) != EOF && !ferror(stdout);
}

static void grep_file(Input *file, const char *name, bool nested) {
    static bool printed_group;
    const char *prefix = (opt.prefix ? opt.prefix == 'H' : nested || opt.multiple) ? name : NULL;
    History history = {0};
    size_t trailing = 0, last = 0;
    char *line = NULL;
    size_t size = 0, number = 0, count = 0, len;
    while (count < opt.limit || trailing) {
        int status = read_line(file, true, &line, &size, &len);
        if (status < 0) {
            if (errno == EILSEQ) {
                fprintf(stderr, "grep: %s:%zu: invalid input encoding\n", name, number + 1);
                failed = true;
            } else report(name);
            goto done;
        }
        if (!status) break;
        if (file->binary) trailing = 0;
        ++number;
        line[len] = '\0';
        regmatch_t hit = {0};
        int match = count < opt.limit ? matches(line, len, name, number, 0, &hit) : opt.invert;
        if (match < 0) goto done;
        if (match == opt.invert) {
            if (trailing) {
                if (!emit(prefix, number, 0, '-', line, len)) goto write_error;
                --trailing;
                last = number;
            } else if (!file->binary && opt.before && !remember(&history, line, len)) {
                report(name);
                goto done;
            }
            continue;
        }
        ++count;
        if (opt.list) break;
        found = true;
        if (opt.quiet) break;
        if (opt.count) continue;
        if (file->binary) {
            fprintf(stderr, "grep: %s: binary file matches\n", name);
            break;
        }
        LineCursor cursor = {0};
        if (opt.only) {
            while (match) {
                size_t start = hit.rm_so, end = hit.rm_eo;
                if (end > start) {
                    size_t column = opt.column ? match_column(&cursor, line, len, start) : 0;
                    if (!emit(prefix, number, column, ':', line + start, end - start)) goto write_error;
                }
                if (end == len) break;
                if (end == start) end += char_width(line + end, len - end);
                if (end == len) break;
                match = matches(line, len, name, number, end, &hit);
                if (match < 0) goto done;
            }
            continue;
        }
        if (opt.context && printed_group && (!last || number - history.count > last + 1)) {
            if (puts("--") == EOF) goto write_error;
        }
        while (history.head) {
            if (!emit(prefix, number - history.count, 0, '-', history.head->text, history.head->len)) goto write_error;
            discard_first(&history);
        }
        size_t column = opt.column && match ? match_column(&cursor, line, len, hit.rm_so) : 0;
        if (!emit(prefix, number, column, ':', line, len)) goto write_error;
        printed_group = true;
        last = number;
        trailing = opt.after;
    }
    /* Only clean exhaustion can establish absence; errors jump to done. */
    if (opt.list) {
        if (opt.list != (count ? LIST_MATCH : LIST_WITHOUT)) goto done;
        found = true;
        if (!emit_name(name, '\n')) goto write_error;
    } else if (opt.count && !opt.quiet) {
        if (prefix && !emit_name(name, ':')) goto write_error;
        if (printf("%zu\n", count) < 0) goto write_error;
    }
    goto done;

write_error:
    report("stdout");
    output_failed = true;
done:
    while (history.head) discard_first(&history);
    free(line);
}

/* One descriptor per active directory, independent of directory width. */
enum { MAX_DEPTH = 64 };
static struct { dev_t dev; ino_t ino; } ancestors[MAX_DEPTH];
static char path[PATH_MAX];

#include "grep_filters.h"

static void search(int parent, const char *name, size_t depth) {
    if (!depth && excluded_parent(path)) return;
    bool follow = !depth || opt.follow;
    struct stat st;
    int rc;
    do {
        rc = fstatat(parent, name, &st, follow ? 0 : AT_SYMLINK_NOFOLLOW);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        report(path);
        return;
    }
    bool directory = S_ISDIR(st.st_mode);
    if (filtered(path, directory)) return;
    if (directory && (!opt.recursive || depth == MAX_DEPTH)) {
        fprintf(stderr, "grep: %s: %s\n", path, opt.recursive ? "directory depth limit exceeded" : "is a directory");
        failed = true;
        return;
    }
    /* Skip physical links, devices and FIFOs discovered during traversal. */
    if (depth && !directory && !S_ISREG(st.st_mode)) return;
    int flags = O_RDONLY | (follow ? 0 : O_NOFOLLOW);
    if (directory) flags |= O_DIRECTORY;
    else if (depth) flags |= O_NONBLOCK;
    int fd;
    do fd = openat(parent, name, flags); while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        report(path);
        return;
    }
    struct stat actual;
    do rc = fstat(fd, &actual); while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        report(path);
        close(fd);
        return;
    }
    if (actual.st_dev != st.st_dev || actual.st_ino != st.st_ino) {
        fprintf(stderr, "grep: %s: file changed during traversal\n", path);
        failed = true;
        close(fd);
        return;
    }
    if (!directory) {
        static Input file;
        file.fd = fd;
        file.pos = file.end = 0;
        file.binary = file.has_nul = file.skip_lf = false;
        file.encoding = AUTO;
        grep_file(&file, path, depth != 0);
        if (close(fd) < 0) report(path);
        return;
    }

    for (size_t i = 0; i < depth; ++i) {
        if (ancestors[i].dev == st.st_dev && ancestors[i].ino == st.st_ino) {
            fprintf(stderr, "grep: %s: warning: recursive directory loop\n", path);
            close(fd);
            return;
        }
    }
    ancestors[depth].dev = st.st_dev;
    ancestors[depth].ino = st.st_ino;
    DIR *dir = fdopendir(fd);
    if (!dir) {
        report(path);
        close(fd);
        return;
    }
    size_t len = strlen(path);
    size_t start = len + (len && path[len - 1] != '/');
    while (!stopped()) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno == EINTR) continue;
            if (errno) report(path);
            break;
        }
        const char *child = entry->d_name;
        if (!strcmp(child, ".") || !strcmp(child, "..")) continue;
        size_t n = strlen(child);
        if (n >= sizeof(path) - start) {
            fprintf(stderr, "grep: %s/%s: path too long\n", path, child);
            failed = true;
            continue;
        }
        if (start != len) path[len] = '/';
        memcpy(path + start, child, n + 1);
        search(fd, child, depth + 1);
        path[len] = '\0';
    }
    if (closedir(dir) < 0) report(path);
}

static void search_list(const char *source) {
    bool from_stdin = !strcmp(source, "-");
    Input list = {.fd = STDIN_FILENO};
    if (from_stdin) source = "(standard input)";
    else {
        do list.fd = open(source, O_RDONLY); while (list.fd < 0 && errno == EINTR);
        if (list.fd < 0) {
            report(source);
            return;
        }
    }

    size_t len = 0, record = 1;
    while (!stopped()) {
        int rc = available(&list, 1);
        if (rc <= 0) {
            if (rc < 0) report(source);
            else if (len) {
                fprintf(stderr, "grep: %s: record %zu: missing terminating NUL\n", source, record);
                failed = true;
            }
            break;
        }
        char c = list.data[list.pos++];
        if (c) {
            /* Saturate and drain oversized records without searching a prefix. */
            if (len < sizeof(path)) path[len++] = c;
            continue;
        }
        if (!len || len == sizeof(path)) {
            fprintf(stderr, "grep: %s: record %zu: %s\n", source, record,
                    len ? "path too long" : "empty file name");
            failed = true;
        } else {
            path[len] = '\0';
            /* Even a single '-' is a literal filename in the list. */
            search(AT_FDCWD, path, 0);
        }
        ++record;
        len = 0;
    }
    if (!from_stdin && close(list.fd) < 0) report(source);
}

static bool parse_count(const char *text, size_t *result) {
    size_t n = 0;
    if (!*text) return false;
    for (; *text; ++text) {
        unsigned digit = (unsigned char)*text - '0';
        if (digit > 9 || n > (ULONG_MAX - digit) / 10) return false;
        n = n * 10 + digit;
    }
    *result = n;
    return true;
}

int main(int argc, char **argv) {
    setlocale(LC_CTYPE, "");
    bool explicit_before = false, explicit_after = false;
    bool explicit_patterns = false; /* An empty -f file supplies zero patterns. */
    bool stdin_patterns = false;
    const char *files_from = NULL;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        char *arg = argv[i++];
        if (!strcmp(arg, "--")) break;
        if (!strcmp(arg, "--help")) {
            usage();
            return 0;
        }
        if (arg[1] == '-') {
            int parsed = queue_filter(arg, argc, argv, &i);
            if (parsed < 0) return 2;
            if (parsed) continue;
        }
        if (!strcmp(arg, "--column")) {
            opt.column = true;
            continue;
        }
        if (!strcmp(arg, "--null")) {
            opt.null_names = true;
            continue;
        }
        if (!strcmp(arg, "--files-without-match") || !strcmp(arg, "--files-with-matches")) {
            opt.list = !strcmp(arg, "--files-without-match") ? LIST_WITHOUT : LIST_MATCH;
            continue;
        }
        if (!strncmp(arg, "--files0-from=", 14) || !strcmp(arg, "--files0-from")) {
            const char *value = arg[13] ? arg + 14 : i < argc ? argv[i++] : "";
            if (files_from || !*value) {
                fprintf(stderr, "grep: --files0-from requires exactly one nonempty list file\n");
                return 2;
            }
            files_from = value;
            continue;
        }
        if (!strncmp(arg, "--encoding=", 11) || !strcmp(arg, "--encoding")) {
            const char *name = arg[10] ? arg + 11 : i < argc ? argv[i++] : "";
            if (!parse_encoding(name, &opt.encoding)) {
                fprintf(stderr, "grep: invalid --encoding: %s\n", name);
                return 2;
            }
            continue;
        }
        if (!strncmp(arg, "--binary-files=", 15) || !strcmp(arg, "--binary-files")) {
            const char *mode = arg[14] ? arg + 15 : i < argc ? argv[i++] : "";
            if (!strcmp(mode, "binary")) opt.binary = BINARY_REPORT;
            else if (!strcmp(mode, "text")) opt.binary = BINARY_TEXT;
            else if (!strcmp(mode, "without-match")) opt.binary = BINARY_SKIP;
            else {
                fprintf(stderr, "grep: invalid --binary-files mode: %s\n", mode);
                return 2;
            }
            continue;
        }
        while (*++arg) {
            switch (*arg) {
            case 'w': opt.word = true; break;
            case 'a': opt.binary = BINARY_TEXT; break;
            case 'I': opt.binary = BINARY_SKIP; break;
            case 'i': opt.ignore_case = true; break;
            case 'v': opt.invert = true; break;
            case 'n': opt.number = true; break;
            case 'o': opt.only = true; break;
            case 'c': opt.count = true; break;
            case 'l': opt.list = LIST_MATCH; break;
            case 'L': opt.list = LIST_WITHOUT; break;
            case 'Z': opt.null_names = true; break;
            case 'q': opt.quiet = true; break;
            case 'x': opt.whole = true; break;
            case 'H': case 'h': opt.prefix = *arg; break;
            case 'r': case 'R':
                opt.recursive = true;
                opt.follow = *arg == 'R';
                break;
            case 'E': case 'F':
                if (opt.syntax && opt.syntax != *arg) {
                    fprintf(stderr, "grep: -E and -F are mutually exclusive\n");
                    return 2;
                }
                opt.syntax = *arg;
                break;
            case 'A': case 'B': case 'C': case 'm':
            case 'e': case 'f': {
                char option = *arg;
                if (!arg[1] && i == argc) {
                    usage();
                    return 2;
                }
                const char *value = arg[1] ? arg + 1 : argv[i++];
                arg += strlen(arg) - 1;
                if (option != 'e' && option != 'f') {
                    size_t n;
                    if (!parse_count(value, &n)) {
                        fprintf(stderr, "grep: invalid count for -%c: %s\n", option, value);
                        return 2;
                    }
                    if (option == 'm') opt.limit = n;
                    else {
                        opt.context = true;
                        if (option == 'A') explicit_after = true;
                        if (option == 'B') explicit_before = true;
                        if (option == 'A' || (option == 'C' && !explicit_after)) opt.after = n;
                        if (option == 'B' || (option == 'C' && !explicit_before)) opt.before = n;
                    }
                    break;
                }
                explicit_patterns = true;
                if (option == 'e') add_patterns(value);
                else if (!strcmp(value, "-")) stdin_patterns = true;
                else if (!load_patterns(value)) return 2;
                break;
            }
            default:
                fprintf(stderr, "grep: invalid option -- '%c'\n", *arg);
                usage();
                return 2;
            }
        }
    }
    if (!explicit_patterns) {
        if (i == argc) {
            usage();
            return 2;
        }
        add_patterns(argv[i++]);
    }
    if (files_from && i < argc) {
        fprintf(stderr, "grep: cannot combine --files0-from with file operands\n");
        return 2;
    }
    if (stdin_patterns && files_from && !strcmp(files_from, "-")) {
        fprintf(stderr, "grep: -f - and --files0-from=- cannot share standard input\n");
        return 2;
    }
    if (stdin_filters) {
        bool stdin_data = !files_from && !opt.recursive && i == argc;
        for (int j = i; j < argc; ++j)
            if (!strcmp(argv[j], "-")) stdin_data = true;
        if (stdin_patterns || stdin_data || (files_from && !strcmp(files_from, "-"))) {
            fprintf(stderr, "grep: --exclude-from=- cannot share standard input\n");
            return 2;
        }
    }
    if (!load_filters()) return 2;
    if (stdin_patterns && !load_patterns("-")) return 2;
    if (opt.quiet) opt.list = LIST_NONE;
    if (opt.count || opt.list || opt.quiet) opt.only = opt.column = false;
    if (opt.column) {
        opt.number = true;
        if (!opt.prefix) opt.prefix = 'H';
    }
    if (opt.only || opt.count || opt.list || opt.quiet) opt.before = opt.after = 0;
    if ((opt.word || opt.ignore_case) && MB_CUR_MAX == 1) setlocale(LC_CTYPE, "C.UTF-8");
    if (!compile_patterns()) return 2;
    if (!opt.limit) return 1;
    signal(SIGPIPE, SIG_IGN);
    opt.color = !opt.null_names && isatty(STDOUT_FILENO);
    opt.multiple = files_from || argc - i > 1;
    if (files_from) search_list(files_from);
    else do {
        const char *operand = i < argc ? argv[i] : (opt.recursive ? "." : "-");
        if (!strcmp(operand, "-")) grep_file(&standard_input, "(standard input)", false);
        else if (strlen(operand) >= sizeof(path)) {
            errno = ENAMETOOLONG;
            report(operand);
        } else {
            strcpy(path, operand);
            search(AT_FDCWD, path, 0);
        }
    } while (++i < argc && !stopped());

    for (size_t j = 0; j < npatterns; ++j) {
        if (!literal_search()) regfree(&patterns[j].regex);
        free(patterns[j].text);
    }
    free(patterns);
    for (size_t j = 0; j < rule_count; ++j) free(rules[j].glob);
    if (!output_failed && (fflush(stdout) == EOF || ferror(stdout))) report("stdout");
    if (opt.quiet && found) return 0;
    return failed ? 2 : !found;
}
