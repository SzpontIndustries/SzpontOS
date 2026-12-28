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
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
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

/* Unicode 15.1, matching SzpontUI's HarfBuzz data. Half-open runs of
 * General_Category M (Mn, Mc, Me), stored as alternating start/end points. */
static bool editor_mark(unsigned c) {
    static const unsigned edges[] = {
        0x300, 0x370, 0x483, 0x48a, 0x591, 0x5be, 0x5bf, 0x5c0, 0x5c1, 0x5c3,
        0x5c4, 0x5c6, 0x5c7, 0x5c8, 0x610, 0x61b, 0x64b, 0x660, 0x670, 0x671,
        0x6d6, 0x6dd, 0x6df, 0x6e5, 0x6e7, 0x6e9, 0x6ea, 0x6ee, 0x711, 0x712,
        0x730, 0x74b, 0x7a6, 0x7b1, 0x7eb, 0x7f4, 0x7fd, 0x7fe, 0x816, 0x81a,
        0x81b, 0x824, 0x825, 0x828, 0x829, 0x82e, 0x859, 0x85c, 0x898, 0x8a0,
        0x8ca, 0x8e2, 0x8e3, 0x904, 0x93a, 0x93d, 0x93e, 0x950, 0x951, 0x958,
        0x962, 0x964, 0x981, 0x984, 0x9bc, 0x9bd, 0x9be, 0x9c5, 0x9c7, 0x9c9,
        0x9cb, 0x9ce, 0x9d7, 0x9d8, 0x9e2, 0x9e4, 0x9fe, 0x9ff, 0xa01, 0xa04,
        0xa3c, 0xa3d, 0xa3e, 0xa43, 0xa47, 0xa49, 0xa4b, 0xa4e, 0xa51, 0xa52,
        0xa70, 0xa72, 0xa75, 0xa76, 0xa81, 0xa84, 0xabc, 0xabd, 0xabe, 0xac6,
        0xac7, 0xaca, 0xacb, 0xace, 0xae2, 0xae4, 0xafa, 0xb00, 0xb01, 0xb04,
        0xb3c, 0xb3d, 0xb3e, 0xb45, 0xb47, 0xb49, 0xb4b, 0xb4e, 0xb55, 0xb58,
        0xb62, 0xb64, 0xb82, 0xb83, 0xbbe, 0xbc3, 0xbc6, 0xbc9, 0xbca, 0xbce,
        0xbd7, 0xbd8, 0xc00, 0xc05, 0xc3c, 0xc3d, 0xc3e, 0xc45, 0xc46, 0xc49,
        0xc4a, 0xc4e, 0xc55, 0xc57, 0xc62, 0xc64, 0xc81, 0xc84, 0xcbc, 0xcbd,
        0xcbe, 0xcc5, 0xcc6, 0xcc9, 0xcca, 0xcce, 0xcd5, 0xcd7, 0xce2, 0xce4,
        0xcf3, 0xcf4, 0xd00, 0xd04, 0xd3b, 0xd3d, 0xd3e, 0xd45, 0xd46, 0xd49,
        0xd4a, 0xd4e, 0xd57, 0xd58, 0xd62, 0xd64, 0xd81, 0xd84, 0xdca, 0xdcb,
        0xdcf, 0xdd5, 0xdd6, 0xdd7, 0xdd8, 0xde0, 0xdf2, 0xdf4, 0xe31, 0xe32,
        0xe34, 0xe3b, 0xe47, 0xe4f, 0xeb1, 0xeb2, 0xeb4, 0xebd, 0xec8, 0xecf,
        0xf18, 0xf1a, 0xf35, 0xf36, 0xf37, 0xf38, 0xf39, 0xf3a, 0xf3e, 0xf40,
        0xf71, 0xf85, 0xf86, 0xf88, 0xf8d, 0xf98, 0xf99, 0xfbd, 0xfc6, 0xfc7,
        0x102b, 0x103f, 0x1056, 0x105a, 0x105e, 0x1061, 0x1062, 0x1065, 0x1067, 0x106e,
        0x1071, 0x1075, 0x1082, 0x108e, 0x108f, 0x1090, 0x109a, 0x109e, 0x135d, 0x1360,
        0x1712, 0x1716, 0x1732, 0x1735, 0x1752, 0x1754, 0x1772, 0x1774, 0x17b4, 0x17d4,
        0x17dd, 0x17de, 0x180b, 0x180e, 0x180f, 0x1810, 0x1885, 0x1887, 0x18a9, 0x18aa,
        0x1920, 0x192c, 0x1930, 0x193c, 0x1a17, 0x1a1c, 0x1a55, 0x1a5f, 0x1a60, 0x1a7d,
        0x1a7f, 0x1a80, 0x1ab0, 0x1acf, 0x1b00, 0x1b05, 0x1b34, 0x1b45, 0x1b6b, 0x1b74,
        0x1b80, 0x1b83, 0x1ba1, 0x1bae, 0x1be6, 0x1bf4, 0x1c24, 0x1c38, 0x1cd0, 0x1cd3,
        0x1cd4, 0x1ce9, 0x1ced, 0x1cee, 0x1cf4, 0x1cf5, 0x1cf7, 0x1cfa, 0x1dc0, 0x1e00,
        0x20d0, 0x20f1, 0x2cef, 0x2cf2, 0x2d7f, 0x2d80, 0x2de0, 0x2e00, 0x302a, 0x3030,
        0x3099, 0x309b, 0xa66f, 0xa673, 0xa674, 0xa67e, 0xa69e, 0xa6a0, 0xa6f0, 0xa6f2,
        0xa802, 0xa803, 0xa806, 0xa807, 0xa80b, 0xa80c, 0xa823, 0xa828, 0xa82c, 0xa82d,
        0xa880, 0xa882, 0xa8b4, 0xa8c6, 0xa8e0, 0xa8f2, 0xa8ff, 0xa900, 0xa926, 0xa92e,
        0xa947, 0xa954, 0xa980, 0xa984, 0xa9b3, 0xa9c1, 0xa9e5, 0xa9e6, 0xaa29, 0xaa37,
        0xaa43, 0xaa44, 0xaa4c, 0xaa4e, 0xaa7b, 0xaa7e, 0xaab0, 0xaab1, 0xaab2, 0xaab5,
        0xaab7, 0xaab9, 0xaabe, 0xaac0, 0xaac1, 0xaac2, 0xaaeb, 0xaaf0, 0xaaf5, 0xaaf7,
        0xabe3, 0xabeb, 0xabec, 0xabee, 0xfb1e, 0xfb1f, 0xfe00, 0xfe10, 0xfe20, 0xfe30,
        0x101fd, 0x101fe, 0x102e0, 0x102e1, 0x10376, 0x1037b, 0x10a01, 0x10a04, 0x10a05, 0x10a07,
        0x10a0c, 0x10a10, 0x10a38, 0x10a3b, 0x10a3f, 0x10a40, 0x10ae5, 0x10ae7, 0x10d24, 0x10d28,
        0x10eab, 0x10ead, 0x10efd, 0x10f00, 0x10f46, 0x10f51, 0x10f82, 0x10f86, 0x11000, 0x11003,
        0x11038, 0x11047, 0x11070, 0x11071, 0x11073, 0x11075, 0x1107f, 0x11083, 0x110b0, 0x110bb,
        0x110c2, 0x110c3, 0x11100, 0x11103, 0x11127, 0x11135, 0x11145, 0x11147, 0x11173, 0x11174,
        0x11180, 0x11183, 0x111b3, 0x111c1, 0x111c9, 0x111cd, 0x111ce, 0x111d0, 0x1122c, 0x11238,
        0x1123e, 0x1123f, 0x11241, 0x11242, 0x112df, 0x112eb, 0x11300, 0x11304, 0x1133b, 0x1133d,
        0x1133e, 0x11345, 0x11347, 0x11349, 0x1134b, 0x1134e, 0x11357, 0x11358, 0x11362, 0x11364,
        0x11366, 0x1136d, 0x11370, 0x11375, 0x11435, 0x11447, 0x1145e, 0x1145f, 0x114b0, 0x114c4,
        0x115af, 0x115b6, 0x115b8, 0x115c1, 0x115dc, 0x115de, 0x11630, 0x11641, 0x116ab, 0x116b8,
        0x1171d, 0x1172c, 0x1182c, 0x1183b, 0x11930, 0x11936, 0x11937, 0x11939, 0x1193b, 0x1193f,
        0x11940, 0x11941, 0x11942, 0x11944, 0x119d1, 0x119d8, 0x119da, 0x119e1, 0x119e4, 0x119e5,
        0x11a01, 0x11a0b, 0x11a33, 0x11a3a, 0x11a3b, 0x11a3f, 0x11a47, 0x11a48, 0x11a51, 0x11a5c,
        0x11a8a, 0x11a9a, 0x11c2f, 0x11c37, 0x11c38, 0x11c40, 0x11c92, 0x11ca8, 0x11ca9, 0x11cb7,
        0x11d31, 0x11d37, 0x11d3a, 0x11d3b, 0x11d3c, 0x11d3e, 0x11d3f, 0x11d46, 0x11d47, 0x11d48,
        0x11d8a, 0x11d8f, 0x11d90, 0x11d92, 0x11d93, 0x11d98, 0x11ef3, 0x11ef7, 0x11f00, 0x11f02,
        0x11f03, 0x11f04, 0x11f34, 0x11f3b, 0x11f3e, 0x11f43, 0x13440, 0x13441, 0x13447, 0x13456,
        0x16af0, 0x16af5, 0x16b30, 0x16b37, 0x16f4f, 0x16f50, 0x16f51, 0x16f88, 0x16f8f, 0x16f93,
        0x16fe4, 0x16fe5, 0x16ff0, 0x16ff2, 0x1bc9d, 0x1bc9f, 0x1cf00, 0x1cf2e, 0x1cf30, 0x1cf47,
        0x1d165, 0x1d16a, 0x1d16d, 0x1d173, 0x1d17b, 0x1d183, 0x1d185, 0x1d18c, 0x1d1aa, 0x1d1ae,
        0x1d242, 0x1d245, 0x1da00, 0x1da37, 0x1da3b, 0x1da6d, 0x1da75, 0x1da76, 0x1da84, 0x1da85,
        0x1da9b, 0x1daa0, 0x1daa1, 0x1dab0, 0x1e000, 0x1e007, 0x1e008, 0x1e019, 0x1e01b, 0x1e022,
        0x1e023, 0x1e025, 0x1e026, 0x1e02b, 0x1e08f, 0x1e090, 0x1e130, 0x1e137, 0x1e2ae, 0x1e2af,
        0x1e2ec, 0x1e2f0, 0x1e4ec, 0x1e4f0, 0x1e8d0, 0x1e8d7, 0x1e944, 0x1e94b, 0xe0100, 0xe01f0,
    };
    size_t lo = 0, hi = sizeof(edges) / sizeof(edges[0]);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (c < edges[mid]) hi = mid;
        else lo = mid + 1;
    }
    return lo % 2 != 0;
}

static bool editor_control(unsigned c) {
    return c < 32 || (c >= 127 && c <= 159) || c == 0x2028 || c == 0x2029;
}

/* Mirror Utf8::unicode_grapheme_boundary, including independent tab stops. */
static bool editor_boundary(unsigned before, unsigned c) {
    if (editor_control(before) || editor_control(c)) return true;
    if (c == 0x200d || c == 0x200c || (c >= 0x1f3fb && c <= 0x1f3ff) ||
        (c >= 0xe0020 && c <= 0xe007f) || (c >= 0x300 && editor_mark(c))) return false;
    return before != 0x200d || c == ' ' || c == 0xa0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200a) || c == 0x202f || c == 0x205f || c == 0x3000;
}

static struct {
    bool ignore_case, invert, number, count, quiet, whole, word, null_names;
    enum { LIST_NONE, LIST_MATCH, LIST_WITHOUT } list;
    Encoding encoding;
    enum { BINARY_REPORT, BINARY_TEXT, BINARY_SKIP } binary;
    bool recursive, follow, color, multiple, only, context, column;
    bool match_report, report_context, positions0, versioned;
    size_t before, after, limit;
    char syntax, prefix;
} opt = {.limit = (size_t)-1};
static bool found, failed, output_failed;

static bool document_output(void) {
    return opt.match_report || opt.positions0;
}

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
                    "            [--base-directory=DIR] [--positions0 | --positions0-versioned] [--export-base=DIR]\n"
                    "            [--match-report [--report-context]]\n"
                    "            [pattern] [file ...]\n"
                    "  --base-directory=DIR  Resolve relative --files0-from entries beneath DIR (no ..).\n"
                    "                        Filters and normal output keep the original names.\n"
                    "  --positions0  Emit absolute-path NUL line NUL column NUL for xdg-open --positions0-from=-\n"
                    "                First hit per line, or each nonempty hit with -o; same units as --column.\n"
                    "                Named text files only; no -vclLqI or context. Auto without BOM: UTF-8.\n"
                    "                Up to 4096 positions / 512 KiB per stream.\n"
                    "  --positions0-versioned  Same hits in SZPOS1 with encoding and file version.\n"
                    "                Verify all sources (up to 4096 files) before writing any output.\n"
                    "  --export-base=DIR  With either positions mode, emit paths relative to DIR for xdg-open\n"
                    "                     --base-directory=DIR. Search only within DIR; no .. or empty components.\n"
                    "  --match-report  NUL-terminated fields on stdout; named regular text files only.\n"
                    "    Auto without BOM requires UTF-8. No embedded NUL or -vclLqI.\n"
                    "    Up to 4096 M+C records / 512 KiB per stream; -m limits matching lines per file.\n"
                    "    Header: SZGREP1. Records (one field per token):\n"
                    "    M absolute-path line column start end encoding match line-text\n"
                    "    C absolute-path line encoding line-text (surrounding lines, -A/-B/-C)\n"
                    "    Line and --column are 1-based; [start,end) counts Unicode scalars from\n"
                    "    zero within the line. Non-overlapping hits include empty hits (-o omits).\n"
                    "    Require final COMPLETE matches contexts and EOF; INCOMPLETE or missing\n"
                    "    trailer means discard. Exit 0/1 for hits/none, 2 on error.\n"
                    "  --report-context  Include full UTF-8 line-text in M (otherwise empty)\n"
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
    return output_failed || (opt.versioned && failed) || (opt.quiet && found);
}

typedef struct {
    int fd;
    size_t pos, end;
    bool tracked;
    size_t bytes, expected;
    unsigned long fingerprint;
    file_version_t version;
    bool binary, has_nul, skip_lf;
    Encoding encoding;
    char data[32768];
} Input;

static struct {
    char path[PATH_MAX];
    size_t matches, contexts, bytes;
    struct stat destination;
} results;

/* Stage one document at a time, or the entire stream for SZPOS1. */
enum { REPORT_BYTES = 512 * 1024, REPORT_RECORDS = 4096 };
static struct {
    char *data;
    size_t used, matches, contexts;
} pending;
static const char *position_path;

static bool is_report_output(const struct stat *st) {
    return S_ISREG(results.destination.st_mode) && st->st_dev == results.destination.st_dev &&
           st->st_ino == results.destination.st_ino;
}

/* Keep the spelling of symlinks and '..' as supplied to openat. Verify the
 * exported absolute name separately in case an ancestor was renamed. */
static bool report_path(const char *name) {
    /* The final SZPOS1 name check uses a no-follow version lookup. */
    if (opt.versioned) return realpath(name, results.path) != NULL;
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

static bool same_version(const file_version_t *a, const file_version_t *b) {
    return a->filesystem && a->filesystem == b->filesystem && a->inode == b->inode &&
           a->generation == b->generation && a->changes == b->changes;
}

/* A replacement directory can contain a hard link to the same file. */
static bool report_parent(struct stat *parent) {
    char *leaf = strrchr(results.path, '/') + 1;
    char saved = *leaf;
    *leaf = 0;
    int rc = stat(results.path, parent);
    *leaf = saved;
    return rc == 0 && S_ISDIR(parent->st_mode);
}

/* Some filesystems have coarse timestamps. Compare raw bytes (including
 * BOM and line endings) on a second pass without keeping the document. */
#define FNV_OFFSET 14695981039346656037UL
static unsigned long fingerprint(unsigned long hash, const char *data, size_t n) {
    for (size_t i = 0; i < n; ++i)
        hash = (hash ^ (unsigned char)data[i]) * 1099511628211UL;
    return hash;
}

static bool verify_source(Input *in, const struct stat *original, bool limited) {
    unsigned long hash = FNV_OFFSET;
    if (!limited && in->bytes != in->expected) return false;
    for (size_t pos = 0; pos < in->bytes;) {
        size_t left = in->bytes - pos;
        ssize_t n = pread(in->fd, in->data, left < sizeof(in->data) ? left : sizeof(in->data), pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || (size_t)n > in->bytes - pos) return false;
        hash = fingerprint(hash, in->data, n);
        pos += n;
    }
    file_version_t version;
    if (opt.versioned && (fversion(in->fd, &version) || !same_version(&in->version, &version)))
        return false;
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

static bool write_document(const char *data, size_t len) {
    while (len) {
        ssize_t n = write(STDOUT_FILENO, data, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (!n) errno = EIO;
            report("stdout");
            output_failed = true;
            return false;
        }
        data += n;
        len -= n;
    }
    return true;
}

static bool report_limit(void) {
    fprintf(stderr, "grep: %s: xdg-open %s limit exceeded\n", results.path,
            opt.positions0 ? "positions0" : "match-report");
    failed = true;
    return false;
}

static bool report_field(const char *text, size_t n) {
    if (results.matches + results.contexts + pending.matches + pending.contexts >= REPORT_RECORDS ||
        n >= REPORT_BYTES - results.bytes - pending.used) return report_limit();
    if (!pending.data && !(pending.data = malloc(REPORT_BYTES))) {
        report(opt.positions0 ? "positions0" : "match-report");
        return false;
    }
    memcpy(pending.data + pending.used, text, n);
    pending.used += n;
    pending.data[pending.used++] = 0;
    return true;
}

static bool report_string(const char *s) {
    return report_field(s, strlen(s));
}

static bool report_number(size_t value) {
    char text[32];
    int n = snprintf(text, sizeof(text), "%zu", value);
    if (n <= 0 || (size_t)n >= sizeof(text) || value > LONG_MAX) return report_limit();
    return report_field(text, n);
}

static bool report_line(Encoding encoding, size_t number, const char *line, size_t len) {
    if (!report_string("C") || !report_string(results.path) || !report_number(number) ||
        !report_string(encoding_name(encoding)) || !report_field(line, len)) return false;
    ++pending.contexts;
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
    ++pending.matches;
    return true;
}

static void finish_report(void) {
    char counts[16]; /* Two NUL-terminated numbers, each at most 4096. */
    int m = snprintf(counts, sizeof(counts), "%zu", results.matches);
    if (m < 1 || m > 4) { report("match-report"); return; }
    int c = snprintf(counts + m + 1, sizeof(counts) - m - 1, "%zu", results.contexts);
    if (c < 1 || c > 4) { report("match-report"); return; }
    const char *status = failed ? "INCOMPLETE" : "COMPLETE";
    if (write_document(status, strlen(status) + 1)) write_document(counts, m + c + 2);
}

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
        if (in->tracked) {
            if ((size_t)n > in->expected - in->bytes) {
                errno = EIO;
                return -1;
            }
            in->fingerprint = fingerprint(in->fingerprint, in->data + in->end, n);
            in->bytes += n;
        }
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
    in->encoding = opt.encoding == AUTO ? (document_output() ? UTF8 : RAW) : opt.encoding;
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
    if (document && document_output() && memchr(*line, 0, *len)) return invalid_encoding();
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
        if ((!opt.only && !opt.word && !document_output()) ||
            (boundary(line, len, pos) && boundary(line, len, pos + p->len))) {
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
            while (!err && document_output() && opt.only && p->next.rm_so == p->next.rm_eo) {
                size_t at = p->next.rm_so;
                err = at == len ? REG_NOMATCH :
                      find_candidate(p, line, len, at + char_width(line + at, len - at), &p->next);
            }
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
        if (!opt.only && !opt.match_report && (!opt.column || opt.invert || best->rm_so == 0)) break;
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
    size_t count, bytes;
} History;

static void discard_first(History *h) {
    SavedLine *first = h->head;
    h->head = first->next;
    if (!h->head) h->tail = NULL;
    --h->count;
    h->bytes -= first->len;
    free(first);
}

/* Allocate only for actual, as yet unprinted lines, even for a huge -B. */
static bool remember(History *h, const char *line, size_t len) {
    if (h->count == opt.before) discard_first(h);
    if (opt.match_report && (h->count >= REPORT_RECORDS || len > REPORT_BYTES - h->bytes)) {
        errno = EOVERFLOW;
        return false;
    }
    SavedLine *item = malloc(sizeof(*item) + len);
    if (!item) return false;
    item->next = NULL;
    item->len = len;
    memcpy(item->text, line, len);
    if (h->tail) h->tail->next = item;
    else h->head = item;
    h->tail = item;
    ++h->count;
    h->bytes += len;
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

static bool emit_context(Encoding encoding, const char *prefix, size_t number, const char *line, size_t len) {
    return opt.match_report ? report_line(encoding, number, line, len)
                            : emit(prefix, number, 0, '-', line, len);
}

static bool stage_position(const Input *file, size_t line, size_t column) {
    /* DocumentLaunch::position_header includes both NULs. A header alone
     * is invalid, so defer it until the first actual match. */
    if (opt.versioned && !pending.matches && !report_field("\0SZPOS1", sizeof("\0SZPOS1") - 1))
        return false;
    if (!report_string(position_path) || !report_number(line) || !report_number(column)) return false;
    if (opt.versioned) {
        const file_version_t *v = &file->version;
        char metadata[sizeof("Windows-1250:") + 64];
        int n = snprintf(metadata, sizeof(metadata), "%s:%016lx%016lx%016lx%016lx",
                         encoding_name(file->encoding), v->filesystem, v->inode, v->generation, v->changes);
        if (n < 0 || (size_t)n >= sizeof(metadata)) return report_limit();
        if (!report_field(metadata, n)) return false;
    }
    ++pending.matches;
    return true;
}

/* Return true only for a fully staged document, independent of failures
 * in earlier operands. Text output remains streaming. */
static bool grep_file(Input *file, const char *name, bool nested, const struct stat *original) {
    static bool printed_group;
    bool staged = false, eof = false;
    const char *prefix = (opt.prefix ? opt.prefix == 'H' : nested || opt.multiple) ? name : NULL;
    History history = {0};
    size_t trailing = 0, last = 0;
    char *line = NULL;
    size_t size = 0, number = 0, count = 0, len;
    if (!opt.versioned) pending.used = pending.matches = pending.contexts = 0;
    while (count < opt.limit || trailing) {
        int status = read_line(file, true, &line, &size, &len);
        if (status < 0) {
            if (errno == EILSEQ) {
                fprintf(stderr, "grep: %s:%zu: invalid input encoding\n", name, number + 1);
                failed = true;
            } else report(name);
            goto done;
        }
        if (!status) {
            eof = true;
            break;
        }
        if (file->binary) trailing = 0;
        ++number;
        line[len] = '\0';
        regmatch_t hit = {0};
        int match = count < opt.limit ? matches(line, len, name, number, 0, &hit) : opt.invert;
        if (match < 0) goto done;
        if (match == opt.invert) {
            if (trailing) {
                if (!emit_context(file->encoding, prefix, number, line, len)) goto write_error;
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
        if (!document_output()) found = true;
        if (opt.quiet) break;
        if (opt.count) continue;
        if (file->binary) {
            fprintf(stderr, "grep: %s: binary file matches\n", name);
            break;
        }
        LineCursor cursor = {0};
        if (!opt.match_report && opt.context && printed_group && (!last || number - history.count > last + 1)) {
            if (puts("--") == EOF) goto write_error;
        }
        while (history.head) {
            if (!emit_context(file->encoding, prefix, number - history.count,
                              history.head->text, history.head->len)) goto write_error;
            discard_first(&history);
        }
        if (opt.only || document_output()) {
            ScalarCursor scalar = {0};
            while (match) {
                size_t start = hit.rm_so, end = hit.rm_eo;
                if (opt.positions0) {
                    if (!stage_position(file, number, match_column(&cursor, line, len, start))) goto done;
                    if (!opt.only) break;
                } else if (opt.match_report) {
                    size_t column = match_column(&cursor, line, len, start);
                    if (!report_match(file->encoding, number, column, &scalar, line, len, start, end))
                        goto done;
                } else if (end > start) {
                    size_t column = opt.column ? match_column(&cursor, line, len, start) : 0;
                    if (!emit(prefix, number, column, ':', line + start, end - start)) goto write_error;
                }
                if (end == len && (start == end || !opt.match_report)) break;
                if (end == start) end += char_width(line + end, len - end);
                if (end == len && !opt.match_report) break;
                match = matches(line, len, name, number, end, &hit);
                if (match < 0) goto done;
            }
            if (!opt.match_report) continue;
        } else {
            size_t column = opt.column && match ? match_column(&cursor, line, len, hit.rm_so) : 0;
            if (!emit(prefix, number, column, ':', line, len)) goto write_error;
        }
        printed_group = true;
        last = number;
        trailing = opt.after;
    }
    /* Only clean exhaustion can establish absence; errors jump to done. */
    if (document_output()) {
        /* Even when -m stops early, verify all bytes read, including read-ahead. */
        staged = verify_source(file, original, !eof && count == opt.limit);
        if (!staged) {
            fprintf(stderr, "grep: %s: source changed or could not be verified\n", name);
            failed = true;
        }
    } else if (opt.list) {
        if (opt.list != (count ? LIST_MATCH : LIST_WITHOUT)) goto done;
        found = true;
        if (!emit_name(name, '\n')) goto write_error;
    } else if (opt.count && !opt.quiet) {
        if (prefix && !emit_name(name, ':')) goto write_error;
        if (printf("%zu\n", count) < 0) goto write_error;
    }
    goto done;

write_error:
    if (opt.match_report) goto done; /* Staging error, stdout is still usable. */
    report("stdout");
    output_failed = true;
done:
    while (history.head) discard_first(&history);
    free(line);
    return staged;
}

/* One descriptor per active directory, independent of directory width. */
enum { MAX_DEPTH = 64 };
static struct { dev_t dev; ino_t ino; } ancestors[MAX_DEPTH];
static char path[PATH_MAX];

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

typedef struct {
    int fd;
    char root[PATH_MAX];
    size_t len;
    const char *requested;
} Directory;

static Directory collection = {.fd = AT_FDCWD}, project = {.fd = AT_FDCWD};

static bool open_directory(Directory *dir, const char *base) {
    if (!realpath(base, dir->root)) return false;
    dir->requested = base;
    dir->len = strlen(dir->root);
    do dir->fd = open(dir->root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    while (dir->fd < 0 && errno == EINTR);
    return dir->fd >= 0;
}

/* Match xdg-open's relative record grammar, including find's ./ prefix. */
static bool relative_record(const char *name, bool directory) {
    for (;;) {
        size_t n = strcspn(name, "/");
        if (!n || n > NAME_MAX || (n == 2 && !memcmp(name, "..", 2))) return false;
        if (!name[n]) return directory || n != 1 || *name != '.';
        if (directory && !name[n + 1]) return true;
        name += n + 1;
    }
}

static bool current_directory(const Directory *dir) {
    char resolved[PATH_MAX];
    struct stat pinned, named;
    return realpath(dir->requested, resolved) && !strcmp(resolved, dir->root) &&
           fstat(dir->fd, &pinned) == 0 && lstat(resolved, &named) == 0 &&
           S_ISDIR(named.st_mode) && pinned.st_dev == named.st_dev && pinned.st_ino == named.st_ino;
}

static bool beneath(const Directory *dir, const char *absolute) {
    return !strncmp(absolute, dir->root, dir->len) && absolute[dir->len] &&
           (dir->len == 1 || absolute[dir->len] == '/');
}

/* Keep path literal for filters, diagnostics and -lZ. Check the absolute
 * export name against the descriptor-relative lookup, including under -R. */
static bool collection_path(const struct stat *expected, char *absolute) {
    char joined[PATH_MAX];
    size_t prefix = collection.len + (collection.len > 1);
    if (strlen(path) >= sizeof(joined) - prefix) {
        errno = ENAMETOOLONG;
        return false;
    }
    memcpy(joined, collection.root, collection.len);
    if (prefix > collection.len) joined[collection.len] = '/';
    strcpy(joined + prefix, path);
    if (!realpath(joined, absolute)) return false;
    if (!beneath(&collection, absolute)) {
        errno = EACCES;
        return false;
    }
    struct stat named;
    if (stat(absolute, &named) < 0) return false;
    if (named.st_dev != expected->st_dev || named.st_ino != expected->st_ino) {
        errno = EAGAIN;
        return false;
    }
    return true;
}

/* Resolve the original operand again as well as the canonical record. A
 * retargeted input link must not silently publish its former destination. */
static bool verify_export(const struct stat *original) {
    char resolved[PATH_MAX];
    struct stat named;
    if (collection.len) {
        if (!current_directory(&collection) || !collection_path(original, resolved) ||
            strcmp(resolved, results.path) || fstatat(collection.fd, path, &named, 0) < 0 ||
            !same_source(original, &named)) return false;
    } else if ((project.len || opt.versioned) &&
               (!realpath(path, resolved) || strcmp(resolved, results.path))) return false;
    if (!project.len) return true;
    return current_directory(&project) &&
           fstatat(project.fd, position_path, &named, AT_SYMLINK_NOFOLLOW) == 0 &&
           same_source(original, &named);
}

static bool prepare_export(const struct stat *expected, bool directory) {
    const char *operand = path + (path[0] == '/');
    if ((*operand || !directory) && !relative_record(operand, directory)) {
        fprintf(stderr, "grep: %s: ambiguous path for --export-base\n", path);
        return false;
    }
    if (!collection.len && !realpath(path, results.path)) {
        report(path);
        return false;
    }
    if (directory && !strcmp(results.path, project.root)) position_path = ".";
    else {
        if (!beneath(&project, results.path)) {
            fprintf(stderr, "grep: %s: outside --export-base %s\n", path, project.requested);
            return false;
        }
        position_path = results.path + project.len + (project.len > 1);
    }
    if (!relative_record(position_path, directory) || !verify_export(expected)) {
        fprintf(stderr, "grep: %s: cannot verify path against --export-base %s\n", path, project.requested);
        return false;
    }
    return true;
}

/* Keep both names, including for files with no hits. Reuse the traversal
 * path buffers only after the walk, without pinning one fd per source. */
typedef struct Source {
    struct Source *next;
    file_version_t version;
    struct stat original;
    dev_t parent_dev;
    ino_t parent_ino;
    char names[];
} Source;
static Source *sources;
static size_t source_count;

static void remember_source(const file_version_t *version, const struct stat *original,
                            const struct stat *parent) {
    if (source_count == REPORT_RECORDS) {
        fprintf(stderr, "grep: %s: SZPOS1 source limit exceeded\n", path);
        failed = true;
        return;
    }
    size_t operand = strlen(path) + 1, absolute = strlen(results.path) + 1;
    Source *s = malloc(sizeof(*s) + operand + absolute);
    if (!s) {
        report(path);
        return;
    }
    s->original = *original;
    s->version = *version;
    s->parent_dev = parent->st_dev;
    s->parent_ino = parent->st_ino;
    memcpy(s->names, path, operand);
    memcpy(s->names + operand, results.path, absolute);
    s->next = sources;
    sources = s;
    ++source_count;
}

static void verify_positions(void) {
    while (sources) {
        Source *s = sources;
        sources = s->next;
        if (!failed) {
            strcpy(path, s->names);
            strcpy(results.path, s->names + strlen(path) + 1);
            position_path = results.path + project.len + (project.len > 1);
            struct stat parent, named;
            file_version_t version;
            if (!verify_export(&s->original) || !report_parent(&parent) ||
                parent.st_dev != s->parent_dev || parent.st_ino != s->parent_ino ||
                lstat(results.path, &named) || !same_source(&s->original, &named) ||
                szpont_lversion(results.path, &version) || !same_version(&s->version, &version)) {
                fprintf(stderr, "grep: %s: source changed or could not be verified before export\n", path);
                failed = true;
            }
        }
        free(s);
    }
}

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
    if (collection.len && !collection_path(&st, results.path)) {
        report(path);
        return;
    }
    if (project.len && !prepare_export(&st, directory)) {
        failed = true;
        return;
    }
    if ((document_output() || collection.len) && !directory && !S_ISREG(st.st_mode)) {
        fprintf(stderr, "grep: %s: expected a regular file\n", path);
        failed = true;
        return;
    }
    if (document_output() && is_report_output(&st)) {
        fprintf(stderr, "grep: %s: report output is also an input\n", path);
        failed = true;
        return;
    }
    int flags = O_RDONLY | (follow ? 0 : O_NOFOLLOW);
    if (directory) flags |= O_DIRECTORY;
    else if (depth || document_output() || collection.len) flags |= O_NONBLOCK;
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
    if (actual.st_dev != st.st_dev || actual.st_ino != st.st_ino ||
        (document_output() && !same_source(&st, &actual))) {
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
        struct stat before, after, named;
        bool staged = false;
        if (!project.len) position_path = results.path;
        if (document_output() && ((!collection.len && !project.len && !report_path(path)) ||
                                  !report_parent(&before))) report(path);
        else if (opt.versioned && (fversion(fd, &file.version) || !file.version.filesystem)) {
            fprintf(stderr, "grep: %s: cannot obtain source file version\n", path);
            failed = true;
        } else {
            file.tracked = document_output();
            if (file.tracked) {
                file.expected = actual.st_size;
                file.bytes = 0;
                file.fingerprint = FNV_OFFSET;
            }
            staged = grep_file(&file, path, depth != 0, &actual);
        }
        if (close(fd) < 0) report(path);
        else if (staged) {
            if (!report_parent(&after) || before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
                fstatat(parent, name, &named, follow ? 0 : AT_SYMLINK_NOFOLLOW) < 0 ||
                !same_source(&actual, &named) || !verify_export(&actual)) {
                fprintf(stderr, "grep: %s: source or project directory changed during search\n", path);
                failed = true;
            } else if (opt.versioned) {
                remember_source(&file.version, &actual, &before);
            } else if (write_document(pending.data, pending.used)) {
                results.bytes += pending.used;
                results.matches += pending.matches;
                results.contexts += pending.contexts;
                if (pending.matches) found = true;
            }
        }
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

    struct stat list_stat;
    if (document_output() && fstat(list.fd, &list_stat) == 0 && is_report_output(&list_stat)) {
        fprintf(stderr, "grep: %s: report output is also the file list\n", source);
        failed = true;
        if (!from_stdin) close(list.fd);
        return;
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
            if (collection.len && !relative_record(path, false)) {
                fprintf(stderr, "grep: %s: record %zu: invalid relative collection path\n", source, record);
                failed = true;
            } else search(collection.fd, path, 0);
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
    const char *files_from = NULL, *base = NULL, *export_base = NULL;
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
        if (!strcmp(arg, "--positions0") || !strcmp(arg, "--positions0-versioned")) {
            bool versioned = !strcmp(arg, "--positions0-versioned");
            if (opt.positions0 && opt.versioned != versioned) {
                fprintf(stderr, "grep: --positions0 and --positions0-versioned are mutually exclusive\n");
                return 2;
            }
            opt.versioned = versioned;
            opt.positions0 = true;
            opt.column = true;
            continue;
        }
        if (!strncmp(arg, "--export-base=", 14) || !strcmp(arg, "--export-base")) {
            const char *value = arg[13] ? arg + 14 : i < argc ? argv[i++] : "";
            if (export_base || !*value) {
                fprintf(stderr, "grep: --export-base requires exactly one nonempty directory\n");
                return 2;
            }
            export_base = value;
            continue;
        }
        if (!strncmp(arg, "--base-directory=", 17) || !strcmp(arg, "--base-directory")) {
            const char *value = arg[16] ? arg + 17 : i < argc ? argv[i++] : "";
            if (base || !*value) {
                fprintf(stderr, "grep: --base-directory requires exactly one nonempty directory\n");
                return 2;
            }
            base = value;
            continue;
        }
        if (!strcmp(arg, "--match-report")) {
            opt.match_report = true;
            continue;
        }
        if (!strcmp(arg, "--report-context")) {
            opt.report_context = true;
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
    if (export_base && !opt.positions0) {
        fprintf(stderr, "grep: --export-base requires --positions0 or --positions0-versioned\n");
        return 2;
    }
    if (base && !files_from) {
        fprintf(stderr, "grep: --base-directory requires --files0-from\n");
        return 2;
    }
    if (files_from && i < argc) {
        fprintf(stderr, "grep: cannot combine --files0-from with file operands\n");
        return 2;
    }
    if (stdin_patterns && files_from && !strcmp(files_from, "-")) {
        fprintf(stderr, "grep: -f - and --files0-from=- cannot share standard input\n");
        return 2;
    }
    bool stdin_data = !files_from && !opt.recursive && i == argc;
    for (int j = i; j < argc; ++j)
        if (!strcmp(argv[j], "-")) stdin_data = true;
    if (stdin_filters && (stdin_patterns || stdin_data || (files_from && !strcmp(files_from, "-")))) {
        fprintf(stderr, "grep: --exclude-from=- cannot share standard input\n");
        return 2;
    }
    if (opt.positions0 && (stdin_data || opt.match_report || opt.context || opt.invert ||
                           opt.count || opt.list || opt.quiet || opt.binary == BINARY_SKIP)) {
        fprintf(stderr, "grep: %s requires named files and excludes --match-report, context and -vclLqI\n",
                opt.versioned ? "--positions0-versioned" : "--positions0");
        return 2;
    }
    if (opt.report_context && !opt.match_report) {
        fprintf(stderr, "grep: --report-context requires --match-report\n");
        return 2;
    }
    if (opt.match_report) {
        if (stdin_data || opt.invert || opt.count || opt.list || opt.quiet ||
            opt.binary == BINARY_SKIP) {
            fprintf(stderr, "grep: --match-report requires named files and excludes -vclLqI\n");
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
    if ((opt.only && !opt.match_report) || opt.count || opt.list || opt.quiet) opt.before = opt.after = 0;
    if ((opt.word || opt.ignore_case || document_output()) && MB_CUR_MAX == 1) setlocale(LC_CTYPE, "C.UTF-8");
    if (!compile_patterns()) return 2;
    if (!opt.limit && !opt.match_report) return 1;
    signal(SIGPIPE, SIG_IGN);
    if (base && !open_directory(&collection, base)) {
        report(base);
        return 2;
    }
    if (export_base && !open_directory(&project, export_base)) {
        report(export_base);
        if (base) close(collection.fd);
        return 2;
    }
    if (document_output()) {
        /* Some output streams do not have a backing filesystem node. */
        if (fstat(STDOUT_FILENO, &results.destination) < 0) results.destination.st_mode = 0;
        if (opt.match_report) {
            if (!write_document("SZGREP1", sizeof("SZGREP1"))) return 2;
            /* Reserve the longest possible trailer, including both NULs. */
            results.bytes = sizeof("SZGREP1") + sizeof("INCOMPLETE") + 2 * sizeof("4096");
        }
    }
    opt.color = !opt.null_names && isatty(STDOUT_FILENO);
    opt.multiple = files_from || argc - i > 1;
    if (files_from) search_list(files_from);
    else do {
        const char *operand = i < argc ? argv[i] : (opt.recursive ? "." : "-");
        if (!strcmp(operand, "-")) grep_file(&standard_input, "(standard input)", false, NULL);
        else if (strlen(operand) >= sizeof(path)) {
            errno = ENAMETOOLONG;
            report(operand);
        } else {
            strcpy(path, operand);
            search(AT_FDCWD, path, 0);
        }
    } while (++i < argc && !stopped());

    if (opt.versioned) verify_positions();
    if (base && close(collection.fd) < 0) report(base);
    if (export_base && close(project.fd) < 0) report(export_base);
    if (opt.versioned && !failed && pending.matches) found = write_document(pending.data, pending.used);
    for (size_t j = 0; j < npatterns; ++j) {
        if (!literal_search()) regfree(&patterns[j].regex);
        free(patterns[j].text);
    }
    free(patterns);
    free(pending.data);
    for (size_t j = 0; j < rule_count; ++j) free(rules[j].glob);
    if (document_output()) {
        if (opt.match_report && !output_failed) finish_report();
        if (fclose(stdout) == EOF && !output_failed) report("stdout");
    } else if (!output_failed && (fflush(stdout) == EOF || ferror(stdout))) report("stdout");
    if (opt.quiet && found) return 0;
    return failed ? 2 : !found;
}
