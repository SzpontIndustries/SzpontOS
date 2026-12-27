/* SzpontOS grep: streaming SZGREP1 writer and source checks.
 * (C) Copyright by Szpont Industries. All rights reserved. */
#ifndef GREP_MATCH_REPORT_H
#define GREP_MATCH_REPORT_H

static struct {
    char path[PATH_MAX];
    size_t matches, contexts;
    struct stat destination;
} results;

static bool is_report_output(const struct stat *st) {
    return S_ISREG(results.destination.st_mode) && st->st_dev == results.destination.st_dev &&
           st->st_ino == results.destination.st_ino;
}

/* Keep the spelling of symlinks and '..' as supplied to openat. Verify the
 * exported absolute name separately in case an ancestor was renamed. */
static bool report_path(const char *name) {
    size_t used = 0;
    if (*name != '/') {
        if (!getcwd(results.path, sizeof(results.path))) return false;
        used = strlen(results.path);
        if (used && results.path[used - 1] != '/') results.path[used++] = '/';
    }
    if (strlen(name) >= sizeof(results.path) - used) {
        errno = ENAMETOOLONG;
        return false;
    }
    strcpy(results.path + used, name);
    return true;
}

static bool same_source(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
           a->st_mode == b->st_mode && a->st_size == b->st_size &&
           a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
           a->st_ctim.tv_sec == b->st_ctim.tv_sec && a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

/* Some filesystems have coarse timestamps. Compare raw bytes (including
 * BOM and line endings) on a second pass without keeping the document. */
#define FNV_OFFSET 14695981039346656037UL
static unsigned long fingerprint(unsigned long hash, const char *data, size_t n) {
    for (size_t i = 0; i < n; ++i)
        hash = (hash ^ (unsigned char)data[i]) * 1099511628211UL;
    return hash;
}

static bool verify_source(Input *in, const struct stat *original) {
    unsigned long hash = FNV_OFFSET;
    if (in->bytes != in->expected) return false;
    for (size_t pos = 0; pos < in->bytes;) {
        ssize_t n = pread(in->fd, in->data, sizeof(in->data), pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || (size_t)n > in->bytes - pos) return false;
        hash = fingerprint(hash, in->data, n);
        pos += n;
    }
    struct stat current;
    return hash == in->fingerprint && fstat(in->fd, &current) == 0 &&
           same_source(original, &current) && stat(results.path, &current) == 0 &&
           same_source(original, &current);
}

static const char *encoding_name(Encoding encoding) {
    static const char *const names[] = {
        [UTF8] = "UTF-8", [UTF16LE] = "UTF-16LE", [UTF16BE] = "UTF-16BE",
        [WINDOWS1250] = "Windows-1250", [ISO88592] = "ISO-8859-2"
    };
    return names[encoding];
}

static bool report_field(const char *text, size_t n) {
    return fwrite(text, 1, n, stdout) == n && fputc(0, stdout) != EOF && !ferror(stdout);
}

static bool report_string(const char *s) {
    size_t length = strlen(s) + 1;
    return fwrite(s, 1, length, stdout) == length && !ferror(stdout);
}

static bool report_number(size_t value) {
    char text[32];
    int n = snprintf(text, sizeof(text), "%zu", value);
    return n > 0 && (size_t)n < sizeof(text) && report_string(text);
}

static bool report_line(Encoding encoding, size_t number, const char *line, size_t len) {
    if (!report_string("C") || !report_string(results.path) || !report_number(number) ||
        !report_string(encoding_name(encoding)) || !report_field(line, len)) return false;
    ++results.contexts;
    return true;
}

/* Count scalar starts, not display cells. Both edges can fall inside one
 * editor grapheme. Advance monotonically even for dense or empty matches. */
typedef struct { size_t byte, scalar; } ScalarCursor;

static size_t scalar_index(ScalarCursor *cursor, const char *line, size_t edge) {
    while (cursor->byte < edge)
        if ((line[cursor->byte++] & 0xc0) != 0x80) ++cursor->scalar;
    return cursor->scalar;
}

static bool report_match(Encoding encoding, size_t number, size_t column, ScalarCursor *cursor,
                         const char *line, size_t len, size_t start, size_t end) {
    if (!report_string("M") || !report_string(results.path) || !report_number(number) ||
        !report_number(column) || !report_number(scalar_index(cursor, line, start)) ||
        !report_number(scalar_index(cursor, line, end)) || !report_string(encoding_name(encoding)) ||
        !report_field(line + start, end - start) ||
        !report_field(line, opt.report_context ? len : 0)) return false;
    ++results.matches;
    return true;
}

static bool finish_report(void) {
    return fflush(stdout) == 0 && !ferror(stdout) &&
           report_string(failed ? "INCOMPLETE" : "COMPLETE") &&
           report_number(results.matches) && report_number(results.contexts) &&
           fflush(stdout) == 0 && !ferror(stdout);
}

#endif
