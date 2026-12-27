#ifndef GREP_FILTERS_H
#define GREP_FILTERS_H

/* Defer reads until all uses of stdin have been checked. Expand each file
 * in place in argument order so later globs can override its exclusions. */
enum { MAX_RULES = 4096, MAX_GLOB = 4096, FILTER_BYTES = 1024 * 1024 };
typedef enum { INCLUDE_FILE, EXCLUDE_FILE, EXCLUDE_DIR, EXCLUDE_FROM } FilterKind;
static const char *const filter_names[] = {
    "--include", "--exclude", "--exclude-dir", "--exclude-from"
};
static struct { FilterKind kind; const char *value; } pending_filters[MAX_RULES];
static struct { FilterKind kind; char *glob; bool pathname; } rules[MAX_RULES];
static size_t pending_count, rule_count, filter_bytes;
static bool stdin_filters, have_dirs, have_files, skip_unmatched;

static int queue_filter(const char *arg, int argc, char **argv, int *index) {
    for (FilterKind k = INCLUDE_FILE; k <= EXCLUDE_FROM; ++k) {
        size_t n = strlen(filter_names[k]);
        if (strncmp(arg, filter_names[k], n) || (arg[n] && arg[n] != '=')) continue;
        const char *value = arg[n] ? arg + n + 1 : *index < argc ? argv[(*index)++] : "";
        if (!*value || pending_count == MAX_RULES) {
            fprintf(stderr, "grep: %s: %s\n", filter_names[k],
                    !*value ? "empty or missing argument" : "too many filters");
            return -1;
        }
        if (k == EXCLUDE_FROM && !strcmp(value, "-")) {
            if (stdin_filters) {
                fprintf(stderr, "grep: repeated --exclude-from=-\n");
                return -1;
            }
            stdin_filters = true;
        }
        pending_filters[pending_count].kind = k;
        pending_filters[pending_count++].value = value;
        return 1;
    }
    return 0;
}

/* fnmatch treats incomplete brackets as literals. Reject them up front,
 * even when no candidate names will be visited. */
static int glob_literal(const char **cursor, const char *end) {
    const char *p = *cursor;
    if (*p == '\\') ++p;
    if (p == end) return -1;
    size_t n = char_width(p, end - p);
    if (n == 1 && (unsigned char)*p >= 128) return -1;
    *cursor = p + n;
    return (int)scalar_at(p, n);
}

static bool valid_glob(const char *p, const char *end) {
    while (p < end) {
        if (*p != '[') {
            if (glob_literal(&p, end) < 0) return false;
            continue;
        }
        ++p;
        if (*p == '!' || *p == '^') ++p;
        do { /* A leading ']' is a literal. */
            if (!*p) return false;
            if (p[0] == '[' && p[1] == ':') {
                char name[16];
                p += 2;
                size_t n = strspn(p, "abcdefghijklmnopqrstuvwxyz");
                if (!n || n >= sizeof(name) || p[n] != ':' || p[n+1] != ']') return false;
                memcpy(name, p, n);
                name[n] = 0;
                if (!wctype(name)) return false;
                p += n + 2;
            } else {
                int lo = glob_literal(&p, end);
                if (lo < 0) return false;
                if (*p == '-' && p[1] != ']') {
                    ++p;
                    if (glob_literal(&p, end) < lo) return false;
                }
            }
        } while (*p != ']');
        ++p;
    }
    return true;
}

static bool add_rule(FilterKind kind, const char *glob, const char *source, size_t line) {
    size_t n = strlen(glob);
    const char *error = NULL;
    if (rule_count == MAX_RULES) error = "too many filters";
    else if (n > MAX_GLOB) error = "glob too long";
    else if (!line && (filter_bytes += n) > FILTER_BYTES) error = "filter input too large";
    else if (!valid_glob(glob, glob + n)) error = "invalid glob (syntax or UTF-8)";
    if (error) {
        fprintf(stderr, "grep: %s:", source);
        if (line) fprintf(stderr, "%zu:", line);
        fprintf(stderr, " %s: %.120s\n", error, glob);
        return false;
    }
    char *copy = strdup(glob);
    if (!copy) {
        report(source);
        return false;
    }
    if (kind == EXCLUDE_DIR) have_dirs = true;
    else if (!have_files) {
        skip_unmatched = kind == INCLUDE_FILE;
        have_files = true;
    }
    rules[rule_count].kind = kind;
    rules[rule_count].pathname = strchr(copy, '/') != NULL;
    rules[rule_count++].glob = copy;
    return true;
}

static bool read_exclusions(Input *in, const char *source) {
    char buf[MAX_GLOB + 2]; /* optional CR and terminator */
    size_t used = 0, line = 1;
    int start = available(in, 3);
    if (start < 0) {
        report(source);
        return false;
    }
    if (start && !memcmp(in->data, "\xef\xbb\xbf", 3)) {
        in->pos += 3;
        filter_bytes += 3;
    }
    for (;;) {
        int rc = available(in, 1);
        if (rc < 0) {
            report(source);
            return false;
        }
        char c = rc ? in->data[in->pos++] : '\n';
        if (rc) ++filter_bytes;
        if (filter_bytes > FILTER_BYTES || !c || (c != '\n' && used == sizeof(buf) - 1)) {
            fprintf(stderr, "grep: %s:%zu: %s\n", source, line,
                    filter_bytes > FILTER_BYTES ? "filter input too large" :
                    !c ? "NUL in glob" : "glob too long");
            return false;
        }
        if (c != '\n') {
            buf[used++] = c;
            continue;
        }
        if (used && buf[used-1] == '\r') --used;
        buf[used] = 0;
        if (used && !add_rule(EXCLUDE_FILE, buf, source, line)) return false;
        if (!rc) return true;
        used = 0;
        ++line;
    }
}

static bool load_filters(void) {
    if (pending_count && MB_CUR_MAX == 1) setlocale(LC_CTYPE, "C.UTF-8");
    for (size_t i = 0; i < pending_count; ++i) {
        FilterKind k = pending_filters[i].kind;
        const char *value = pending_filters[i].value;
        if (k != EXCLUDE_FROM) {
            if (!add_rule(k, value, filter_names[k], 0)) return false;
            continue;
        }
        bool from_stdin = !strcmp(value, "-");
        Input in = {.fd = STDIN_FILENO};
        if (!from_stdin) {
            do in.fd = open(value, O_RDONLY); while (in.fd < 0 && errno == EINTR);
            if (in.fd < 0) {
                report(value);
                return false;
            }
        }
        bool ok = read_exclusions(&in, value);
        if (!from_stdin && close(in.fd) < 0) report(value);
        if (!ok || failed) return false;
    }
    return true;
}

static bool filtered(char *file, bool directory) {
    if (!(directory ? have_dirs : have_files)) return false;
    size_t end = strlen(file);
    while (end > 1 && file[end-1] == '/') --end;
    char saved = file[end];
    file[end] = 0;
    const char *slash = strrchr(file, '/');
    const char *base = slash && slash[1] ? slash + 1 : file;
    bool skip = !directory && skip_unmatched;
    for (size_t i = rule_count; i-- > 0;) {
        if ((rules[i].kind == EXCLUDE_DIR) != directory) continue;
        if (!fnmatch(rules[i].glob, rules[i].pathname ? file : base, FNM_PATHNAME)) {
            skip = rules[i].kind != INCLUDE_FILE;
            break;
        }
    }
    file[end] = saved;
    return skip;
}

/* Explicit operands and NUL records may start inside a pruned tree. */
static bool excluded_parent(char *file) {
    if (!have_dirs) return false;
    for (char *p = file; *p; ++p) {
        if (*p != '/' || p == file || p[-1] == '/') continue;
        *p = 0;
        bool skip = filtered(file, true);
        *p = '/';
        if (skip) return true;
    }
    return false;
}

#endif
