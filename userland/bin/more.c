/* (C) Copyright by Szpont Industries. All rights reserved. */
#define _XOPEN_SOURCE 700
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>

enum { BLOCK = 16384, HISTORY = 2 * 1024 * 1024, MAX_ROWS = 512, QUERY = 512 };
static int tty, rows, cols;
static off_t match, match_end;
static struct termios saved;
static volatile sig_atomic_t exiting, suspend_job, resize;
static bool quit, active;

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

static void leave(void) {
    if (!active) return;
    while (tcsetattr(tty, TCSAFLUSH, &saved) < 0 && errno == EINTR) {}
    const char *seq = "\033[0m\033[?25h\033[?1049l";
    write_all(seq, strlen(seq));
    active = false;
}

/* Absolute byte offsets survive both reflow and wraparound of the pipe cache.
 * Regular files use only a single aligned block and can be revisited freely. */
static struct {
    int fd, error;
    bool file, eof;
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
        if (src.end > HISTORY) src.first = src.end - HISTORY;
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
        int c = byte_at(pos);
        if (c < 0) break;
        if (c == '\n') { ++pos; break; }
        if (c == '\r' && byte_at(pos + 1) == '\n') { pos += 2; break; }
        char bytes[4] = { (char)c };
        int len = 1, width = 1;
        if (c == '\t') {
            if (col == cols) break;
            width = 8 - col % 8;
            if (width > cols - col) width = cols - col;
        } else {
            if (c >= 128) {
                mbstate_t state = {0};
                wchar_t wc;
                for (;;) {
                    size_t ret = mbrtowc(&wc, bytes + len - 1, 1, &state);
                    if (ret != (size_t)-2) {
                        width = ret == (size_t)-1 ? -1 : wcwidth(wc);
                        break;
                    }
                    int next = byte_at(pos + len);
                    if (next < 0 || len == 4) { width = -1; break; }
                    bytes[len++] = (char)next;
                }
            } else if (c < 32 || c == 127) width = -1;
            if (width < 0 || width > cols) {
                bytes[0] = '?';
                len = width = 1;
            }
            if (col + width > cols) break;
        }
        if (paint) {
            bool highlight = match >= 0 && pos >= match && pos < match_end;
            if (highlight != highlighted) text(highlight ? "\033[7m" : "\033[0m");
            highlighted = highlight;
            if (c == '\t') emit("        ", width);
            else emit(bytes, len);
        }
        col += width;
        pos += len;
    }
    if (highlighted) text("\033[0m");
    return pos;
}

/* Find the visual row containing anchor, or count rows before it. Scan back
 * by logical lines, then replay wrapping with a bounded list of row starts. */
static off_t rewind_rows(off_t anchor, int count) {
    off_t p = anchor, starts[MAX_ROWS + 1];
    int lines = count;
    while (p > src.first) {
        int c = byte_at(p - 1);
        if (c < 0 || (c == '\n' && lines-- == 0)) break;
        --p;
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

static void status(const char *s) {
    char seq[40];
    snprintf(seq, sizeof seq, "\033[%d;1H\033[2K\033[7m", rows + 1);
    text(seq);
    int room = cols;
    while (*s && room > 0) {
        mbstate_t state = {0};
        wchar_t wc;
        size_t n = mbrtowc(&wc, s, 4, &state);
        if (n > 4 || !n) break;
        int w = wcwidth(wc);
        if (w > room) break;
        if (w >= 0) { emit(s, n); room -= w; }
        s += n;
    }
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

static int page(int fd) {
    memset(&src, 0, sizeof src);
    src.fd = fd;
    src.block = -1;
    struct stat st;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode)) {
        off_t start = lseek(fd, 0, SEEK_CUR);
        if (start >= 0 && st.st_size > start) {
            src.file = src.eof = true;
            src.first = start;
            src.end = st.st_size;
        }
    }
    off_t top = src.first, scan = 0;
    match = -1;
    char query[QUERY] = "", prompt[QUERY + 1] = "/";
    size_t typed = 1, matched = 0, prefix[QUERY] = {0};
    bool editing = false, searching = false, dirty = true, waiting = false;
    off_t next = top, bottom = top;
    const char *message = NULL;
    while (!quit && !exiting && !src.error) {
        if (suspend_job) {
            suspend_job = 0;
            leave();
            if (kill(getpid(), SIGSTOP) || enter()) return -1;
        }
        if (top < src.first) top = src.first;
        if (resize) {
            dimensions();
            top = rewind_rows(top, 0);
            dirty = true;
        }
        if (searching) {
            /* Incremental KMP keeps a match across reads, even after older
             * bytes have fallen out of the history window. */
            for (int i = 0; i < BLOCK && scan < src.end; ++i) {
                int c = byte_at(scan);
                if (c < 0) break;
                ++scan;
                while (matched && (unsigned char)query[matched] != c) matched = prefix[matched - 1];
                if ((unsigned char)query[matched] == c) ++matched;
                if (!query[matched]) {
                    match = scan - matched;
                    match_end = scan;
                    top = rewind_rows(match, 0);
                    searching = false;
                    break;
                }
            }
            if (searching && scan >= src.end && src.eof) {
                searching = false;
                message = "Not found";
            }
            if (searching) {
                int key = event(scan >= src.end, scan >= src.end ? 150 : 0);
                if (key == 'q') quit = true;
                if (key == 27) searching = false;
            }
            dirty = true;
            continue;
        }
        if (dirty) {
            text("\033[H\033[2J");
            bottom = next = top;
            for (int i = 0; i < rows && bottom < src.end; ++i) {
                if (i) text("\r\n");
                bottom = row(bottom, true);
                if (!i) next = bottom;
            }
            waiting = bottom >= src.end && !src.eof;
            dirty = false;
            status(editing ? prompt : message ? message : waiting ? "Reading...  q quit" :
                   bottom >= src.end ? "(END)  b back  / search  q quit" :
                   "--More--  Space next  Enter line  b back  / search  n repeat  q quit");
        }
        if (src.error || suspend_job || exiting || resize) continue;
        off_t old_end = src.end;
        int key = event(waiting, 150);
        if (key < 0) {
            if (waiting && (old_end != src.end || src.eof)) dirty = true;
            continue;
        }
        message = NULL;
        if (editing) {
            if (key == 27) { editing = false; dirty = true; continue; }
            if (key == '\r' || key == '\n') {
                editing = false;
                if (typed > 1) strcpy(query, prompt + 1);
                match = -1;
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
            if ((code == '5' || code == '6') && event(false, 40) == '~')
                key = code == '5' ? 'b' : ' ';
        }
        dirty = true;
        switch (key) {
        case 'q': case 'Q': quit = true; break;
        case ' ': case 'f': case '\r': case '\n': case 'j':
            if (bottom >= src.end && src.eof) return 0;
            if (bottom < src.end) top = key == ' ' || key == 'f' ? bottom : next;
            match = -1;
            break;
        case 'b': case 8: case 127: case 'k':
            top = rewind_rows(top, key == 'k' ? 1 : rows);
            match = -1;
            break;
        case 'g': top = src.first; match = -1; break;
        case '/':
            editing = true;
            typed = 1;
            prompt[1] = 0;
            break;
        case 'n':
            if (!*query) { message = "No previous search"; break; }
            for (size_t i = 1, j = 0; query[i]; ++i) {
                while (j && query[i] != query[j]) j = prefix[j - 1];
                if (query[i] == query[j]) ++j;
                prefix[i] = j;
            }
            scan = match >= top ? match + 1 : top;
            matched = 0;
            searching = true;
            status("Searching...  Esc cancel");
            break;
        default: dirty = false; break;
        }
    }
    if (src.error) { errno = src.error; return -1; }
    return 0;
}

int main(int argc, char **argv) {
    int first = argc > 1 && !strcmp(argv[1], "--") ? 2 : 1;
    bool interactive = isatty(STDOUT_FILENO);
    if (interactive) {
        setlocale(LC_CTYPE, "C.UTF-8");
        tty = open("/dev/tty", O_RDWR);
        if (tty < 0) { perror("more: /dev/tty"); return 1; }
        struct sigaction sa = {0};
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        int signals[] = {SIGINT, SIGQUIT, SIGHUP, SIGTERM, SIGTSTP, SIGCONT, SIGWINCH, SIGPIPE};
        for (size_t i = 0; i < sizeof signals / sizeof *signals; ++i)
            if (sigaction(signals[i], &sa, NULL)) { perror("more: sigaction"); return 1; }
    }
    int result = 0;
    for (int i = first; (i == first || i < argc) && !quit && !exiting; ++i) {
        const char *name = i < argc ? argv[i] : "-";
        bool standard = !strcmp(name, "-");
        int fd = standard ? STDIN_FILENO : open(name, O_RDONLY);
        if (fd < 0) { perror(name); result = 1; continue; }
        if (interactive && isatty(fd)) {
            fprintf(stderr, "more: specify a file or pipe input\n");
            result = 1;
        } else {
            int rc = interactive ? enter() : 0;
            if (!rc) rc = interactive ? page(fd) : copy_input(fd);
            int error = errno;
            leave();
            if (rc) { errno = error; perror(name); result = 1; }
        }
        if (!standard) close(fd);
    }
    if (interactive) close(tty);
    return exiting ? 128 + exiting : result;
}
