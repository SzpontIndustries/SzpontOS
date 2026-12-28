/* (C) Copyright by Szpont Industries. All rights reserved. */
#define _XOPEN_SOURCE 700
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>
#include "more_encoding.h"
#include "more_positions.h"

enum { BLOCK = 16384, HISTORY = 2 * 1024 * 1024, MAX_ROWS = 512, QUERY = 512 };
static int tty, rows, cols;
static off_t match, match_end, target = -1;
static struct termios saved;
static volatile sig_atomic_t exiting, suspend_job, resize;
static bool quit, active;
static const int signals[] = {SIGINT, SIGQUIT, SIGHUP, SIGTERM, SIGTSTP, SIGCONT, SIGWINCH, SIGPIPE};

static void on_signal(int sig) {
    if (sig == SIGWINCH || sig == SIGCONT) resize = 1;
    else if (sig == SIGTSTP) suspend_job = 1;
    else exiting = sig;
}

static int write_all(const char *p, size_t len) {
    while (len) {
        ssize_t n = write(STDOUT_FILENO, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        len -= n;
    }
    return 0;
}

static int copy_input(int fd) {
    char buf[BLOCK];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (!n) return 0;
        if (n < 0 || write_all(buf, n)) return -1;
    }
}

static int enter(void) {
    pid_t fg = tcgetpgrp(tty);
    while (fg > 0 && fg != getpgrp()) {
        if (kill(getpid(), SIGSTOP) < 0) return -1;
        fg = tcgetpgrp(tty);
    }
    if (tcgetattr(tty, &saved)) return -1;
    struct termios mode = saved;
    mode.c_lflag &= ~(ICANON | ECHO | ECHONL | IEXTEN);
    mode.c_lflag |= ISIG;
    mode.c_iflag &= ~(IXON | ISTRIP);
    mode.c_cc[VMIN] = 1;
    mode.c_cc[VTIME] = 0;
    if (tcsetattr(tty, TCSANOW, &mode)) return -1;
    active = true;
    resize = 1;
    const char *seq = "\033[?1049h\033[?25l";
    return write_all(seq, strlen(seq));
}

static int restore_mode(void) {
    int rc;
    do rc = tcsetattr(tty, TCSAFLUSH, &saved); while (rc < 0 && errno == EINTR);
    return rc;
}

static int leave(void) {
    if (!active) return 0;
    if (restore_mode()) return -1;
    const char *seq = "\033[0m\033[?25h\033[?1049l";
    active = false;
    return write_all(seq, strlen(seq));
}

/* Absolute byte offsets survive both reflow and wraparound of the pipe cache.
 * Regular files use only a single aligned block and can be revisited freely. */
static struct {
    int fd, error;
    result_t snapshot;
    bool file, eof, pending;
    enum { UNKNOWN, UTF8, UTF16LE, UTF16BE, WINDOWS1250, LATIN2 } encoding;
    const char *problem;
    off_t problem_at;
    off_t first, end, block;
    size_t count;
} src;
static unsigned char data[HISTORY];

static void fill(void) {
    size_t at = src.end % HISTORY;
    size_t n = HISTORY - at;
    ssize_t got = read(src.fd, data + at, n < BLOCK ? n : BLOCK);
    if (got < 0) {
        if (errno != EINTR && errno != EAGAIN) src.error = errno;
    } else if (!got) src.eof = true;
    else {
        src.end += got;
        if (src.end - src.first > HISTORY) {
            src.first = src.end - HISTORY;
            /* Never expose the tail of an evicted scalar as a row start. */
            if (src.encoding == UTF8) {
                while (src.first < src.end && (data[src.first % HISTORY] & 0xc0) == 0x80)
                    ++src.first;
            } else {
                src.first += src.first % 2;
                size_t i = src.first % HISTORY;
                unsigned char high = data[i + (src.encoding == UTF16LE)];
                if (high >= 0xdc && high <= 0xdf) src.first += 2;
            }
        }
    }
}

static int byte_at(off_t pos) {
    if (pos < src.first || src.error || exiting || suspend_job) return -1;
    if (!src.file) return pos < src.end ? data[pos % HISTORY] : -1;
    if (src.eof && pos >= src.end) return -1;
    if (pos < src.block || pos >= src.block + (off_t)src.count) {
        off_t start = pos - pos % BLOCK;
        if (start < src.first) start = src.first;
        ssize_t n;
        do {
            do n = pread(src.fd, data, BLOCK, start); while (n < 0 && errno == EINTR);
            if (n <= 0 || pos - start < n) break;
            start = pos; /* short read before the requested byte */
        } while (true);
        if (n < 0) { src.error = errno; return -1; }
        src.block = start;
        src.count = n;
        if (!n) { src.end = start; src.eof = true; return -1; }
    }
    return data[pos - src.block];
}

static void detect_encoding(void) {
    int a = byte_at(src.first);
    if (a < 0) return;
    if (a == 0xff || a == 0xfe) {
        int b = byte_at(src.first + 1);
        if (b < 0 && (!src.eof || exiting || suspend_job)) return;
        if (b == (a ^ 1)) {
            src.encoding = a == 0xff ? UTF16LE : UTF16BE;
            src.first += 2;
            return;
        }
    }
    /* Prefer valid UTF-8. Only classify legacy data once enough bytes are
     * available to validate the prefix, or the input has reached EOF. */
    if (!src.eof && src.end - src.first < 4) { src.pending = true; return; }
    bool valid = true;
    off_t p = src.first;
    while (p < src.end) {
        unsigned char c = (unsigned char)byte_at(p);
        size_t need = c < 0x80 ? 1 : c >= 0xc2 && c <= 0xdf ? 2 :
                      c >= 0xe0 && c <= 0xef ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
        if (!need || p + (off_t)need > src.end) { if (!src.eof && need) break; valid = false; break; }
        for (size_t i = 1; i < need; ++i) {
            int b = byte_at(p + i);
            if (b < 0x80 || b > 0xbf) { valid = false; break; }
            if (i == 1 && ((c == 0xe0 && b < 0xa0) || (c == 0xed && b > 0x9f) ||
                           (c == 0xf0 && b < 0x90) || (c == 0xf4 && b > 0x8f))) {
                valid = false;
                break;
            }
        }
        if (!valid) break;
        p += need;
    }
    src.encoding = valid ? UTF8 : WINDOWS1250;
}

/* A signature is not the first column of a report, even with --encoding. */
static void document_encoding(int encoding) {
    src.encoding = encoding;
    if (encoding == UNKNOWN) detect_encoding();
    if (src.first) return;
    if (src.encoding == UTF8 && byte_at(0) == 0xef && byte_at(1) == 0xbb && byte_at(2) == 0xbf)
        src.first = 3;
    else if ((src.encoding == UTF16LE && byte_at(0) == 0xff && byte_at(1) == 0xfe) ||
             (src.encoding == UTF16BE && byte_at(0) == 0xfe && byte_at(1) == 0xff))
        src.first = 2;
}

static int unit_at(off_t pos) {
    int a = byte_at(pos);
    if (a < 0 || (src.encoding != UTF16LE && src.encoding != UTF16BE)) return a;
    int b = byte_at(pos + 1);
    if (b < 0) return -1;
    return src.encoding == UTF16LE ? a | (b << 8) : (a << 8) | b;
}

typedef struct {
    wchar_t wc;
    char bytes[4];
    size_t len;
    off_t next;
} scalar_t;

static bool decode_error(off_t pos, const char *problem) {
    if (!src.error && !exiting && !suspend_job) {
        src.problem = problem;
        src.problem_at = pos;
        src.error = EILSEQ;
    }
    return false;
}

/* Keep the cursor on the first source byte until a whole scalar is available.
 * A short pipe read is not an encoding error until the writer closes. */
static bool decode(off_t pos, scalar_t *s) {
    if (pos >= src.end) return false;
    if (src.encoding == UNKNOWN) { src.pending = true; return false; }
    if (src.encoding == WINDOWS1250 || src.encoding == LATIN2) {
        int b = byte_at(pos);
        if (b < 0) return false;
        s->wc = b < 128 ? b : (src.encoding == WINDOWS1250 ? more_cp1250[b - 128] : more_latin2[b - 128]);
        mbstate_t state = {0};
        s->len = wcrtomb(s->bytes, s->wc, &state);
        if (s->len == (size_t)-1 || s->len > sizeof s->bytes) return decode_error(pos, "cannot encode scalar");
        s->next = pos + 1;
        return true;
    }
    mbstate_t state = {0};
    if (src.encoding == UTF8) {
        for (size_t i = 0; i < sizeof s->bytes; ++i) {
            int b = byte_at(pos + i);
            if (b < 0) {
                if (!src.eof) { src.pending = true; return false; }
                break;
            }
            s->bytes[i] = (char)b;
            size_t n = mbrtowc(&s->wc, s->bytes + i, 1, &state);
            if (n == (size_t)-2) continue;
            if (n == (size_t)-1) break;
            s->len = i + 1;
            s->next = pos + s->len;
            return true;
        }
        s->wc = s->bytes[0] = '?';
        s->len = 1;
        s->next = pos + 1;
        return !src.error && !exiting && !suspend_job;
    }
    int u = unit_at(pos);
    s->next = pos + 2;
    if (u >= 0xd800 && u <= 0xdbff) {
        int low = unit_at(pos + 2);
        if (low < 0) u = -1;
        else if (low < 0xdc00 || low > 0xdfff) return decode_error(pos, "invalid surrogate pair");
        else {
            u = 0x10000 + ((u - 0xd800) << 10) + low - 0xdc00;
            s->next += 2;
        }
    } else if (u >= 0xdc00 && u <= 0xdfff) return decode_error(pos, "unexpected low surrogate");
    if (u < 0) {
        if (!src.eof) { src.pending = true; return false; }
        return decode_error(pos, "incomplete sequence");
    }
    s->wc = u;
    s->len = wcrtomb(s->bytes, s->wc, &state);
    if (s->len > sizeof s->bytes) return decode_error(pos, "cannot encode scalar");
    return true;
}

/* Recover the previous scalar using the same malformed-byte policy as decode. */
static off_t previous(off_t end) {
    if (src.encoding == UTF16LE || src.encoding == UTF16BE) {
        off_t p = end - 2;
        int u = unit_at(p);
        return u >= 0xdc00 && u <= 0xdfff && p >= src.first + 2 ? p - 2 : p;
    }
    off_t p = end - 1;
    while (p > src.first && end - p < 4 && (byte_at(p) & 0xc0) == 0x80) --p;
    scalar_t s;
    return p == end - 1 || (decode(p, &s) && s.next == end) ? p : end - 1;
}

static char output[BLOCK];
static size_t used;

static void flush(void) {
    if (used && write_all(output, used)) src.error = errno;
    used = 0;
}

static void emit(const char *s, size_t n) {
    if (used + n > sizeof output) flush();
    memcpy(output + used, s, n);
    used += n;
}

static void text(const char *s) { emit(s, strlen(s)); }

/* Measurement and painting must agree even at a block boundary. Never send
 * document controls (notably ESC) through to the terminal emulator. */
static off_t row(off_t pos, bool paint) {
    int col = 0;
    bool highlighted = false;
    for (;;) {
        scalar_t s;
        if (!decode(pos, &s)) break;
        wchar_t c = s.wc;
        if (c == '\n') { pos = s.next; break; }
        if (c == '\r') {
            int following = unit_at(s.next);
            if (following < 0 && !src.eof) { src.pending = true; break; }
            if (following == '\n') { pos = s.next + ((src.encoding == UTF16LE || src.encoding == UTF16BE) ? 2 : 1); break; }
        }
        int width;
        if (c == '\t') {
            if (col == cols) break;
            width = 8 - col % 8;
            if (width > cols - col) width = cols - col;
        } else {
            width = c < 32 || c == 127 ? -1 : wcwidth(c);
            if (width < 0 || width > cols) {
                s.bytes[0] = '?';
                s.len = width = 1;
            }
            if (col + width > cols) break;
        }
        if (paint) {
            bool highlight = pos == target || (match >= 0 && pos >= match && pos < match_end);
            if (highlight != highlighted) text(highlight ? "\033[7m" : "\033[0m");
            highlighted = highlight;
            if (c == '\t') emit("        ", width);
            else emit(s.bytes, s.len);
        }
        col += width;
        pos = s.next;
    }
    if (highlighted) text("\033[0m");
    return pos;
}

/* Find the visual row containing anchor, or count rows before it. Scan back
 * by logical lines, then replay wrapping with a bounded list of row starts. */
static off_t rewind_rows(off_t anchor, int count) {
    off_t p = anchor, starts[MAX_ROWS + 1];
    int lines = count;
    int step = (src.encoding == UTF16LE || src.encoding == UTF16BE) ? 2 : 1;
    while (p - src.first >= step) {
        int c = unit_at(p - step);
        if (c < 0 || (c == '\n' && lines-- == 0)) break;
        p -= step;
    }
    size_t n = 0;
    for (;;) {
        starts[n++ % (MAX_ROWS + 1)] = p;
        if (p >= anchor) break;
        off_t next = row(p, false);
        if (next > anchor || next == p) break;
        p = next;
    }
    if (suspend_job || exiting) return anchor;
    return starts[(n > (size_t)count ? n - count - 1 : 0) % (MAX_ROWS + 1)];
}

static void dimensions(void) {
    struct winsize ws = {0};
    resize = 0;
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws);
    rows = ws.ws_row >= 2 ? ws.ws_row - 1 : 23;
    if (rows > MAX_ROWS) rows = MAX_ROWS;
    cols = ws.ws_col ? ws.ws_col : 80;
}

static void label(const char *s, int room) {
    while (*s && room > 0) {
        mbstate_t state = {0};
        wchar_t wc;
        size_t n = mbrtowc(&wc, s, 4, &state);
        if (n > 4 || !n) { text("?"); --room; ++s; continue; }
        int w = wc < 32 || (wc >= 127 && wc < 160) ? -1 : wcwidth(wc);
        if (w > room) break;
        if (w < 0) {
            if (wc == '\n' && room >= 2) { text("\\n"); room -= 2; }
            else { text("?"); --room; }
        } else { emit(s, n); room -= w; }
        s += n;
    }
}

static void status(const char *s) {
    char seq[40];
    snprintf(seq, sizeof seq, "\033[%d;1H\033[2K\033[7m", rows + 1);
    text(seq);
    label(s, cols);
    text("\033[0m");
    flush();
}

/* Poll commands alongside a slow producer. Do not drain beyond the screen
 * while the user is reading: pipe backpressure preserves the current page. */
static int event(bool need_data, int timeout) {
    struct pollfd fds[2] = {{tty, POLLIN, 0}, {src.fd, POLLIN, 0}};
    int rc = poll(fds, need_data ? 2 : 1, timeout);
    if (rc < 0 && errno != EINTR) src.error = errno;
    if (rc <= 0) return -1;
    if (fds[0].revents) {
        unsigned char key;
        ssize_t n = read(tty, &key, 1);
        if (n == 1) return key;
        if (!n || errno != EINTR) quit = true;
    } else if (fds[1].revents) fill();
    return -1;
}

/* Wrapped rows and byte offsets are only valid for one version of a file. */
static position_t position(off_t anchor) {
    position_t pos = {0};
    scalar_t s;
    for (off_t p = src.first; p < anchor && decode(p, &s); p = s.next) {
        if (s.wc == '\n') { ++pos.line; pos.column = 0; }
        else ++pos.column;
    }
    return pos;
}

static off_t locate(position_t pos, bool exact) {
    off_t p = src.first, last = p;
    scalar_t s;
    while ((pos.line || pos.column) && decode(p, &s)) {
        if (s.wc == '\n') {
            if (!pos.line || (!exact && s.next == src.end)) break;
            --pos.line;
        } else if (!pos.line) --pos.column;
        last = p;
        p = s.next;
    }
    if (exact) return pos.line || pos.column || p >= src.end ? -1 : p;
    return p == src.end ? last : p;
}

static int foreground(pid_t group) {
    int rc;
    do rc = tcsetpgrp(tty, group); while (rc < 0 && errno == EINTR);
    return rc;
}

static void exec_editor(const char *name, position_t pos, bool positioned, bool graphical) {
    /* Claim the tty before exec, so even an immediate read runs in foreground. */
    if (setpgid(0, 0) || foreground(getpid())) _exit(126);
    for (size_t i = 0; i < sizeof signals / sizeof *signals; ++i)
        signal(signals[i], SIG_DFL);
    signal(SIGTTOU, SIG_DFL);
    signal(SIGTTIN, SIG_DFL);
    if (dup2(tty, STDIN_FILENO) < 0) _exit(126);
    if (tty > STDERR_FILENO) close(tty);
    if (src.fd > STDERR_FILENO) close(src.fd);

    char number[128], literal[PATH_MAX + 2];
    if (positioned && (*name == '-' || *name == '+')) {
        snprintf(literal, sizeof literal, "./%s", name);
        name = literal;
    }
    long long line = pos.line + 1, column = pos.column + 1;
    if (graphical) {
        snprintf(number, sizeof number, "+%lld:%lld", line, column);
        char *args[] = {"xdg-open", "--app", "szpontedit", number, "--", (char *)name, NULL};
        execvp(args[0], args);
        _exit(127);
    }
    const char *editor = getenv("VISUAL");
    if (!editor || !*editor) editor = getenv("EDITOR");
    if (!editor || !*editor) editor = access("/bin/nano", X_OK) == 0 ? "/bin/nano" : "nano";
    const char *base = strrchr(editor, '/');
    base = base ? base + 1 : editor;
    char *args[5] = {(char *)editor};
    int n = 1;
    if (positioned && (!strcmp(base, "nano") || !strcmp(base, "pico") || !strcmp(base, "szpontedit"))) {
        snprintf(number, sizeof number, !strcmp(base, "szpontedit") ? "+%lld:%lld" : "+%lld,%lld", line, column);
        args[n++] = number;
    } else if (positioned && (!strcmp(base, "vim") || !strcmp(base, "nvim"))) {
        snprintf(number, sizeof number, "+call cursor(%lld,byteidxcomp(getline(%lld),%lld)+1)", line, line, column - 1);
        args[n++] = number;
    } else if (!strcmp(base, "nano") || !strcmp(base, "vi") || !strcmp(base, "vim")) {
        snprintf(number, sizeof number, "+%lld", line);
        args[n++] = number;
    }
    if (*name == '-' || *name == '+') args[n++] = "--";
    args[n] = (char *)name;
    execvp(editor, args);
    _exit(127);
}

enum { LIST = 0, NEXT, PREVIOUS, OUT_OF_RANGE, CHANGED, REREAD };

static int run_editor(const char *name, position_t pos, results_t *list, bool graphical, const char **message) {
    if (leave()) return -1;
    /* Both the child taking the tty and the parent reclaiming it may be
     * background processes at the time of TIOCSPGRP. */
    struct sigaction ignore = {0}, old;
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    if (sigaction(SIGTTOU, &ignore, &old)) return -1;
    pid_t child = fork();
    if (!child) {
        if (!result_current(list, &src.snapshot, src.fd)) _exit(125);
        exec_editor(name, pos, list != NULL, graphical);
    }
    if (child < 0) *message = "Cannot start editor";
    int rc = 0;
    while (child > 0) {
        int status;
        if (exiting) kill(child, SIGKILL);
        if (waitpid(child, &status, WUNTRACED) < 0) {
            if (errno == EINTR) continue;
            rc = -1;
            break;
        }
        if (!WIFSTOPPED(status)) {
            if (WIFSIGNALED(status)) *message = "Editor terminated by signal";
            else if (WEXITSTATUS(status) == 125) rc = CHANGED;
            else if (WEXITSTATUS(status) == 127) *message = "Cannot execute editor";
            else if (WEXITSTATUS(status)) *message = "Editor failed";
            break;
        }
        /* Suspend the pager job with the editor, preserving both tty modes. */
        struct termios mode;
        if (foreground(getpgrp()) || tcgetattr(tty, &mode) || restore_mode() ||
            kill(getpid(), SIGSTOP) || tcgetpgrp(tty) != getpgrp() ||
            tcsetattr(tty, TCSANOW, &mode) || foreground(child) || kill(-child, SIGCONT))
            kill(child, SIGKILL);
    }
    if (foreground(getpgrp())) rc = -1;
    if (restore_mode()) rc = -1;
    if (sigaction(SIGTTOU, &old, NULL)) rc = -1;
    return rc;
}

static int reload(const char *name, off_t *top, results_t *list, int key, int encoding, const char **message) {
    result_t *item = list ? &list->items[list->current] : NULL;
    position_t pos = {0};
    if (key != 'R') {
        if (!result_current(list, &src.snapshot, src.fd)) return CHANGED;
        pos = position(!item && match >= *top ? match : *top);
        if (src.error || exiting || suspend_job) return 0;
        int rc = run_editor(name, item ? item->pos : pos, list, key == 'o', message);
        if (rc || exiting) return rc;
    }

    /* A save can replace the inode, truncate it, or rewrite it at equal size.
     * Never reuse cached bytes, even after an unsuccessful editor exit. */
    char resolved[PATH_MAX];
    result_t fresh = src.snapshot;
    int fd = open_result(list, &fresh, resolved, false, !item);
    if (fd < 0) return CHANGED;
    if (!*message) {
        if (!same_node(&src.snapshot.document, &fresh.document))
            *message = "File replaced; marks cleared";
        else if (!same_document(&src.snapshot.document, &fresh.document))
            *message = "File changed; marks cleared";
        else *message = "File reloaded; marks cleared";
    }
    if (dup2(fd, src.fd) < 0) goto fail;
    close(fd);
    src.first = src.count = 0;
    src.block = -1;
    src.snapshot = fresh;
    src.end = fresh.document.st.st_size;
    src.pending = false;
    match = match_end = target = -1;
    if (!active && enter()) return -1;
    if (item) document_encoding(src.encoding);
    else { src.encoding = encoding; if (encoding == UNKNOWN) detect_encoding(); }
    *top = locate(pos, false);
    if (item) {
        target = locate(item->pos, true);
        if (target < 0) return OUT_OF_RANGE;
    }
    if (!result_current(list, &src.snapshot, src.fd)) return CHANGED;
    return 0;
fail: {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
}

static int page(int fd, const char *name, int encoding, results_t *list, int action) {
    result_t *item = list ? &list->items[list->current] : NULL;
    memset(&src, 0, sizeof src);
    src.encoding = encoding;
    src.fd = fd;
    src.block = -1;
    struct stat st;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode)) {
        off_t start = lseek(fd, 0, SEEK_CUR);
        /* Virtual files may report zero size despite yielding content. */
        char probe;
        bool empty = name && !start && !st.st_size && pread(fd, &probe, 1, 0) == 0;
        if (start >= 0 && (st.st_size > start || empty)) {
            src.file = src.eof = true;
            src.first = start;
            src.end = st.st_size;
        }
    }
    if (item && !src.file) { errno = EINVAL; return -1; }
    if (item) {
        src.snapshot = *item;
        document_encoding(encoding);
    } else if (name && src.file) {
        int parent = named_parent(name, &src.snapshot.parent);
        if (parent >= 0) {
            close(parent);
            if (stamp(fd, &src.snapshot.document)) {
                src.snapshot.path = name;
                src.end = src.snapshot.document.st.st_size;
            }
        }
    }
    off_t top = src.first, scan = 0;
    off_t origins[QUERY];
    size_t cursor = 0;
    match = -1;
    char query[QUERY] = "", pattern[QUERY], prompt[QUERY + 1] = "/";
    bool backwards = false, reverse = false;
    off_t marks[26] = {0};
    bool marked[26] = {0};
    int mark_command = 0;
    size_t typed = 1, matched = 0, prefix[QUERY] = {0};
    bool editing = false, searching = false, dirty = true, waiting = false;
    off_t next = top, bottom = top;
    const char *message = NULL;
    bool jump = item != NULL;
    target = -1;
    while (!quit && !exiting && !src.error) {
        if (suspend_job) {
            suspend_job = 0;
            if (leave() || kill(getpid(), SIGSTOP) || enter()) return -1;
        }
        if (src.encoding == UNKNOWN) detect_encoding();
        if (top < src.first) top = src.first;
        if (match < src.first) match = -1;
        if (resize) {
            dimensions();
            top = rewind_rows(match >= top ? match : top, 0);
            dirty = true;
        }
        if (jump) {
            target = locate(item->pos, true);
            if (suspend_job || exiting || src.error) continue;
            if (!result_current(list, item, fd)) return CHANGED;
            if (target < 0) return OUT_OF_RANGE;
            top = rewind_rows(target, 0);
            jump = false;
        }
        if (searching) {
            /* KMP consumes UTF-8, but its last QUERY bytes carry source
             * offsets so a hit can be replayed at any terminal width. */
            src.pending = false;
            if (scan < src.first) scan = src.first;
            for (int i = 0; i < BLOCK && (reverse ? scan > src.first : scan < src.end); ++i) {
                scalar_t s;
                off_t at = reverse ? previous(scan) : scan;
                if (!decode(at, &s)) break;
                for (size_t j = 0; j < s.len; ++j) {
                    char byte = s.bytes[reverse ? s.len - 1 - j : j];
                    origins[cursor++ % QUERY] = reverse ? s.next : at;
                    while (matched && pattern[matched] != byte) matched = prefix[matched - 1];
                    if (pattern[matched] == byte) ++matched;
                    if (!pattern[matched]) {
                        off_t origin = origins[(cursor - matched) % QUERY];
                        match = reverse ? at : origin;
                        match_end = reverse ? origin : s.next;
                        top = rewind_rows(match, 0);
                        searching = false;
                        break;
                    }
                }
                scan = reverse ? at : s.next;
                if (!searching) break;
            }
            if (searching && (reverse ? scan <= src.first : scan >= src.end && src.eof)) {
                searching = false;
                message = "Not found";
            }
            if (searching) {
                bool need_data = !src.file && (scan >= src.end || src.pending);
                int key = event(need_data, need_data ? 150 : 0);
                if (key == 'q') quit = true;
                if (key == 27) searching = false;
            }
            dirty = true;
            continue;
        }
        if (dirty) {
            stamp_t current;
            if (item && (!stamp(fd, &current) || !same_document(&current, &item->document))) return CHANGED;
            src.pending = false;
            text("\033[H\033[2J");
            bottom = next = top;
            for (int i = 0; i < rows && bottom < src.end; ++i) {
                if (i) text("\r\n");
                bottom = row(bottom, true);
                if (!i) next = bottom;
                if (src.pending || src.error) break;
            }
            waiting = (bottom >= src.end || src.pending) && !src.eof;
            dirty = false;
            char info[PATH_MAX + 160];
            if (item) snprintf(info, sizeof info, "%d/%d +%lld:%lld  [/] prev/next  l list  r jump  R reread  v edit  o GUI  q quit  %s",
                               list->current + 1, list->count, (long long)item->pos.line + 1,
                               (long long)item->pos.column + 1, name);
            status(editing ? prompt : message ? message : item ? info : waiting ? "Reading...  q quit" :
                    bottom >= src.end ? "(END)  b back  /? search  n/N repeat  e encoding  m/' mark  v edit  q quit" :
                    "--More--  Space next  b back  /? search  n/N repeat  e encoding  m/' mark  v edit  q quit");
        }
        if (src.error || suspend_job || exiting || resize) continue;
        off_t old_end = src.end;
        int key = action ? action : event(waiting, 150);
        action = 0;
        if (key < 0) {
            if (waiting && (old_end != src.end || src.eof)) dirty = true;
            continue;
        }
        message = NULL;
        if (mark_command) {
            int slot = key - 'a';
            if (slot < 0 || slot >= 26) {
                if (key != 27) message = "Use a mark from a to z";
            } else if (mark_command == 'm') {
                marks[slot] = top;
                marked[slot] = true;
                message = "Position marked";
            } else if (!marked[slot]) message = "Mark not set";
            else {
                top = rewind_rows(marks[slot], 0);
                match = -1;
            }
            mark_command = 0;
            dirty = true;
            continue;
        }
        off_t anchor = top;
        if (editing) {
            if (key == 27) { editing = false; dirty = true; continue; }
            if (key == '\r' || key == '\n') {
                editing = false;
                if (typed > 1) {
                    mbstate_t state = {0};
                    const char *input = prompt + 1;
                    if (mbsrtowcs(NULL, &input, 0, &state) == (size_t)-1) {
                        message = "Invalid UTF-8 search";
                        dirty = true;
                        continue;
                    }
                    strcpy(query, prompt + 1);
                    if (match >= top) anchor = match;
                    match = -1;
                }
                backwards = prompt[0] == '?';
                key = 'n';
            } else {
                if ((key == 127 || key == 8) && typed > 1) {
                    do --typed; while (typed > 1 && (prompt[typed] & 0xc0) == 0x80);
                } else if (key >= 32 && key != 127 && typed < sizeof prompt - 1)
                    prompt[typed++] = (char)key;
                prompt[typed] = 0;
                status(prompt);
                continue;
            }
        }
        if (key == 27) {
            int intro = event(false, 40);
            if (intro != '[' && intro != 'O') continue;
            int code = event(false, 40);
            if (code == 'A') key = 'k';
            if (code == 'B') key = 'j';
            if (item && code == 'C') key = ']';
            if (item && code == 'D') key = '[';
            if ((code == '5' || code == '6') && event(false, 40) == '~')
                key = code == '5' ? 'b' : ' ';
        }
        dirty = true;
        if (item) {
            if (key == 'l') return LIST;
            if (key == ']') return NEXT;
            if (key == '[') return PREVIOUS;
            if (key == 'R') return REREAD;
            if (key == 'r') { jump = true; match = -1; continue; }
        }
        switch (key) {
        case 'q': case 'Q': quit = true; break;
        case ' ': case 'f': case '\r': case '\n': case 'j':
            if (bottom >= src.end && src.eof) return item ? NEXT : 0;
            if (!waiting && bottom < src.end) top = key == ' ' || key == 'f' ? bottom : next;
            match = -1;
            break;
        case 'b': case 8: case 127: case 'k':
            top = rewind_rows(top, key == 'k' ? 1 : rows);
            match = -1;
            break;
        case 'g': top = src.first; match = -1; break;
        case 'e': {
            position_t keep = position(top);
            static const int encodings[] = {UTF8, UTF16LE, UTF16BE, WINDOWS1250, LATIN2};
            size_t i = 0;
            while (i < sizeof encodings / sizeof *encodings && encodings[i] != (int)src.encoding) ++i;
            src.encoding = encodings[(i + 1) % (sizeof encodings / sizeof *encodings)];
            src.pending = false;
            top = locate(keep, false);
            if (item) target = locate(item->pos, true);
            match = -1;
            message = src.encoding == UTF8 ? "Encoding: UTF-8" : src.encoding == UTF16LE ? "Encoding: UTF-16LE" :
                      src.encoding == UTF16BE ? "Encoding: UTF-16BE" : src.encoding == WINDOWS1250 ? "Encoding: Windows-1250" : "Encoding: ISO-8859-2";
            break;
        }
        case 'm': case '\'':
            if (!src.file) { message = "Marks unavailable on streams"; break; }
            mark_command = key;
            message = key == 'm' ? "Set mark (a-z)" : "Go to mark (a-z)";
            break;
        case 'R': case 'o': case 'v': {
            if (key == 'o' && !item) { dirty = false; break; }
            if (!src.file || !name) { message = "Editing requires a named regular file"; break; }
            if (!src.snapshot.path) { message = "Cannot verify document identity"; break; }
            if (item && target < 0) { message = "Position no longer available; ] next  l list"; break; }
            int rc = reload(name, &top, list, key, encoding, &message);
            if (rc == CHANGED && !item) {
                if (!active && enter()) return -1;
                message = "Document changed or unavailable  R reread  q quit";
                break;
            }
            if (rc) return rc;
            memset(marked, 0, sizeof marked);
            break;
        }
        case '/': case '?':
            if (key == '?' && !src.file) { message = "Backward search unavailable on streams"; break; }
            editing = true;
            typed = 1;
            prompt[0] = (char)key;
            prompt[1] = 0;
            break;
        case 'n': case 'N': {
            if (!*query) { message = "No previous search"; break; }
            reverse = backwards != (key == 'N');
            if (reverse && !src.file) { message = "Backward search unavailable on streams"; break; }
            size_t length = strlen(query);
            for (size_t i = 0; i < length; ++i)
                pattern[i] = query[reverse ? length - 1 - i : i];
            pattern[length] = 0;
            for (size_t i = 1, j = 0; pattern[i]; ++i) {
                while (j && pattern[i] != pattern[j]) j = prefix[j - 1];
                if (pattern[i] == pattern[j]) ++j;
                prefix[i] = j;
            }
            scan = anchor;
            if (reverse && match >= top) scan = previous(match_end);
            else if (match >= top) {
                scalar_t first_char;
                if (!decode(match, &first_char)) break;
                scan = first_char.next; /* Allow overlapping matches. */
            }
            matched = 0;
            searching = true;
            status("Searching...  Esc cancel");
            break;
        }
        default: dirty = false; break;
        }
    }
    if (src.error) { errno = src.error; return -1; }
    return 0;
}

static void draw_results(const results_t *list, const char *message) {
    text("\033[H\033[2J");
    int start = list->current / rows * rows;
    for (int i = start; i < list->count && i < start + rows; ++i) {
        const result_t *item = &list->items[i];
        char prefix[80];
        int width = snprintf(prefix, sizeof prefix, "%c %d  +%lld:%lld  ",
                             i == list->current ? '>' : ' ', i + 1,
                             (long long)item->pos.line + 1, (long long)item->pos.column + 1);
        if (i != start) text("\r\n");
        if (i == list->current) text("\033[7m");
        label(prefix, cols);
        label(item->path, cols - width);
        if (i == list->current) text("\033[0m");
    }
    char info[160];
    snprintf(info, sizeof info, "Results %d/%d  j/k move  Enter view  R reread  v edit  o GUI  q quit",
             list->current + 1, list->count);
    status(message ? message : info);
}

static int browse(results_t *list, int encoding) {
    if (enter()) return -1;
    bool menu = true, dirty = true;
    int action = 0;
    char skipped[80];
    snprintf(skipped, sizeof skipped, "Skipped %d invalid records  j/k move  Enter view  q quit", list->skipped);
    const char *message = list->skipped ? skipped : NULL;
    while (!quit && !exiting) {
        if (suspend_job) {
            suspend_job = 0;
            if (leave() || kill(getpid(), SIGSTOP) || enter()) return -1;
        }
        if (resize) { dimensions(); dirty = true; }
        if (menu) {
            if (dirty) draw_results(list, message);
            dirty = false;
            if (src.error) { errno = src.error; return -1; }
            int key = event(false, 150);
            if (key < 0) continue;
            if (key == 27 && event(false, 40) == '[') {
                int code = event(false, 40);
                if (code == 'A') key = 'k';
                if (code == 'B') key = 'j';
                if ((code == '5' || code == '6') && event(false, 40) == '~')
                    key = code == '5' ? 'b' : ' ';
            }
            message = NULL;
            dirty = true;
            switch (key) {
            case 'q': case 'Q': return 0;
            case 'j': case ']': ++list->current; break;
            case 'k': case '[': --list->current; break;
            case ' ': list->current += rows; break;
            case 'b': list->current -= rows; break;
            case 'g': list->current = 0; break;
            case 'G': list->current = list->count - 1; break;
            case '\n': case '\r': case 'v': case 'o': case 'R':
                menu = false;
                action = key;
                break;
            }
            if (list->current < 0) list->current = 0;
            if (list->current >= list->count) list->current = list->count - 1;
            continue;
        }

        char path[PATH_MAX];
        result_t *item = &list->items[list->current];
        result_t fresh = *item;
        int fd = open_result(list, &fresh, path, false, action == 'R');
        int open_error = fd < 0 ? errno : 0;
        if (fd >= 0 && action == 'R') accept_version(list, &fresh);
        int rc = fd < 0 ? CHANGED : page(fd, path, encoding, list, action == 'v' || action == 'o' ? action : 0);
        if (fd >= 0) close(fd);
        action = 0;
        if (quit || exiting) break;
        /* Reopening after a save may fail while still in the editor's tty mode. */
        if (!active && enter()) return -1;
        src.error = 0;
        if (rc == REREAD) { action = 'R'; continue; }
        if (rc == NEXT && list->current + 1 < list->count) { ++list->current; continue; }
        if (rc == PREVIOUS && list->current) { --list->current; continue; }
        if (open_error == ENOTDIR || open_error == ELOOP)
            message = "Directory changed or symlink refused  Restore path or reopen report";
        else if (rc == CHANGED) message = "Document changed or unavailable  R reread file  j/k move";
        else if (rc < 0 && src.problem) message = "Invalid document encoding  j/k move  Enter retry";
        else if (rc < 0) message = "Cannot read document  j/k move  Enter retry  q quit";
        else if (rc == OUT_OF_RANGE) message = "Position outside document  j/k move  Enter retry  q quit";
        menu = dirty = true;
    }
    return 0;
}

int main(int argc, char **argv) {
    int first = 1, selected = UNKNOWN;
    const char *positions = NULL, *base = NULL;
    while (first < argc) {
        if (!strcmp(argv[first], "--")) { ++first; break; }
        const char option[] = "--positions0-from=";
        const char directory[] = "--base-directory=";
        if (!strncmp(argv[first], directory, sizeof directory - 1) || !strcmp(argv[first], "--base-directory")) {
            const char *arg = argv[first++];
            const char *value = strchr(arg, '=');
            value = value ? value + 1 : first < argc ? argv[first++] : "";
            if (base || !*value) {
                fprintf(stderr, "more: expected one --base-directory=DIR\n");
                return 2;
            }
            base = value;
            continue;
        }
        if (!strncmp(argv[first], option, sizeof option - 1) || !strcmp(argv[first], "--positions0-from")) {
            const char *arg = argv[first++];
            const char *value = strchr(arg, '=');
            value = value ? value + 1 : first < argc ? argv[first++] : "";
            if (positions || !*value) {
                fprintf(stderr, "more: expected one --positions0-from=FILE\n");
                return 2;
            }
            positions = value;
            continue;
        }
        if (!strcmp(argv[first], "--encoding") && first + 1 < argc) {
            const char *e = argv[first + 1];
            if (!strcmp(e, "auto")) selected = UNKNOWN;
            else if (!strcmp(e, "utf-8") || !strcmp(e, "utf8")) selected = UTF8;
            else if (!strcmp(e, "utf-16le")) selected = UTF16LE;
            else if (!strcmp(e, "utf-16be")) selected = UTF16BE;
            else if (!strcmp(e, "windows-1250") || !strcmp(e, "cp1250")) selected = WINDOWS1250;
            else if (!strcmp(e, "iso-8859-2") || !strcmp(e, "latin2")) selected = LATIN2;
            else { fprintf(stderr, "more: unknown encoding: %s\n", e); return 2; }
            first += 2;
        } else break;
    }
    bool interactive = isatty(STDOUT_FILENO);
    if (base && !positions) {
        fprintf(stderr, "more: --base-directory requires --positions0-from=FILE\n");
        return 2;
    }
    results_t *list = NULL;
    if (positions) {
        if (first != argc || !interactive) {
            fprintf(stderr, "more: --positions0-from requires terminal output and no file operands\n");
            return 2;
        }
        list = calloc(1, sizeof *list);
        if (!list) { perror("more"); return 1; }
        bool bound = bind_base(list, base);
        if (!bound) perror("more: base directory");
        if (!bound || !read_results(list, positions)) {
            if (list->root >= 0) close(list->root);
            free(list);
            return 1;
        }
    }
    if (interactive) {
        setlocale(LC_CTYPE, "C.UTF-8");
        tty = open("/dev/tty", O_RDWR);
        if (tty < 0) { perror("more: /dev/tty"); return 1; }
        struct sigaction sa = {0};
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        for (size_t i = 0; i < sizeof signals / sizeof *signals; ++i)
            if (sigaction(signals[i], &sa, NULL)) { perror("more: sigaction"); return 1; }
    }
    int result = 0;
    if (list) {
        int rc = browse(list, selected);
        if (leave() || rc) { perror("more: terminal"); result = 1; }
        if (list->root >= 0) close(list->root);
        free(list);
        close(tty);
        return exiting ? 128 + exiting : result;
    }
    for (int i = first; (i == first || i < argc) && !quit && !exiting; ++i) {
        const char *name = i < argc ? argv[i] : "-";
        bool standard = !strcmp(name, "-");
        int fd = standard ? STDIN_FILENO : open(name, O_RDONLY);
        if (fd < 0) { perror(name); result = 1; continue; }
        if (interactive && isatty(fd)) {
            fprintf(stderr, "more: specify a file or pipe input\n");
            result = 1;
        } else {
            src.problem = NULL;
            int rc = interactive ? enter() : 0;
            if (!rc) rc = interactive ? page(fd, standard ? NULL : name, selected, NULL, 0) : copy_input(fd);
            int error = errno;
            leave();
            if (rc) {
                if (interactive && src.problem)
                    fprintf(stderr, "more: %s: UTF-16%s: %s at byte %lld\n", name,
                            src.encoding == UTF16LE ? "LE" : "BE", src.problem, (long long)src.problem_at);
                else { errno = error; perror(name); }
                result = 1;
            }
        }
        if (!standard) close(fd);
    }
    if (interactive) close(tty);
    return exiting ? 128 + exiting : result;
}
