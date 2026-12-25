/*
 * SzpontOS - UNIX TTY & Line Discipline Driver
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/tty.h>
#include <drivers/keyboard.h>
#include <drivers/serial.h>
#include <drivers/framebuffer.h>
#include <drivers/speaker.h>
#include <arch/x86_64/io.h>
#include <sched/sched.h>
#include <sched/process.h>
#include <sched/waitqueue.h>
#include <kernel/signal.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>
#include <kernel/string.h>
#include <mm/usercopy.h>

#define TTY_LINE_BUF_SIZE 4096

typedef struct {
    termios_t termios;
    winsize_t winsize;
    pid_t foreground;
    char line[TTY_LINE_BUF_SIZE];
    size_t len, pos;
    bool ready;
} tty_state_t;

static tty_state_t console, serial;
static bool separate_serial;
static spinlock_t g_tty_lock = SPINLOCK_INIT;

bool tty_serial_separate(void) {
    return __atomic_load_n(&separate_serial, __ATOMIC_ACQUIRE);
}

static wait_queue_t g_tty_waitq;
static vfs_node_t *g_tty_poll_nodes[8];
static size_t g_tty_poll_node_count = 0;

static inline bool tty_put_user(void *dst, const void *src, size_t len) {
    if (!dst || len == 0) return true;
    if ((uintptr_t)dst <= USER_ADDR_MAX) {
        return copy_to_user((uintptr_t)dst, src, len);
    }
    memcpy(dst, src, len);
    return true;
}

static inline bool tty_get_user(void *dst, const void *src, size_t len) {
    if (!src || len == 0) return true;
    if ((uintptr_t)src <= USER_ADDR_MAX) {
        return copy_from_user(dst, (uintptr_t)src, len);
    }
    memcpy(dst, src, len);
    return true;
}

static int g_kbd_mode = 1; /* 1 = K_XLATE, 0 = K_RAW, 2 = K_MEDIUMRAW */

static void tty_output(tty_state_t *tty, char c) {
    if (tty == &console) fb_console_putc(c);
    /* Keep graphical boot diagnostics visible on headless machines. */
    if (tty == &serial || !tty_serial_separate() || fb_is_graphics_mode()) serial_putc(c);
}

static void tty_echo_char(tty_state_t *tty, char c) {
    if (c == '\n' && tty == &console) fb_console_putc('\r');
    if (c == '\b') {
        tty_output(tty, '\b');
        tty_output(tty, ' ');
    }
    if ((uint8_t)c >= 32 || c == '\t' || c == '\n' || c == '\b') tty_output(tty, c);
}

static void tty_echo_str(tty_state_t *tty, const char *s) {
    while (*s) tty_echo_char(tty, *s++);
}

void tty_init(void) {
    tty_state_t *tty = &console;
    tty->foreground = 1;
    spinlock_init(&g_tty_lock);
    wait_queue_init(&g_tty_waitq);

    /* Setup standard default POSIX termios flags */
    tty->termios.c_iflag = TTY_IFLAG_ICRNL;
    tty->termios.c_oflag = TTY_OFLAG_OPOST | TTY_OFLAG_ONLCR;
    tty->termios.c_lflag = TTY_LFLAG_ISIG | TTY_LFLAG_ICANON | TTY_LFLAG_ECHO | TTY_LFLAG_ECHOE | TTY_LFLAG_ECHOK;

    memset(tty->termios.c_cc, 0, sizeof(tty->termios.c_cc));
    tty->termios.c_cc[TTY_VINTR] = 0x03;  /* Ctrl+C */
    tty->termios.c_cc[TTY_VQUIT] = 0x1C;  /* Ctrl+\ */
    tty->termios.c_cc[TTY_VERASE] = 0x7F; /* Backspace / DEL */
    tty->termios.c_cc[TTY_VKILL] = 0x15;  /* Ctrl+U */
    tty->termios.c_cc[TTY_VEOF] = 0x04;   /* Ctrl+D */
    tty->termios.c_cc[TTY_VSUSP] = 0x1A;  /* Ctrl+Z */
    tty->termios.c_cc[TTY_VTIME] = 0;
    tty->termios.c_cc[TTY_VMIN] = 1;

    tty->winsize.ws_row = 25;
    tty->winsize.ws_col = 80;
    tty->winsize.ws_xpixel = 1280;
    tty->winsize.ws_ypixel = 960;

    tty->len = 0;
    tty->pos = 0;
    tty->ready = false;

    serial = console;
    klog_info("UNIX TTY: Driver initialized with canonical line discipline and signal support");
}

void tty_register_poll_node(struct vfs_node *node) {
    if (!node)
        return;
    for (size_t i = 0; i < g_tty_poll_node_count; i++) {
        if (g_tty_poll_nodes[i] == node)
            return;
    }
    if (g_tty_poll_node_count < 8)
        g_tty_poll_nodes[g_tty_poll_node_count++] = node;
}

void tty_notify_input(void) {
    wait_queue_wake_all(&g_tty_waitq);
    for (size_t i = 0; i < g_tty_poll_node_count; i++) {
        if (g_tty_poll_nodes[i])
            vfs_poll_wake(g_tty_poll_nodes[i]);
    }
}

static void flush_line(tty_state_t *tty) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_tty_lock, &flags);
    memset(tty->line, 0, sizeof(tty->line));
    tty->len = 0;
    tty->pos = 0;
    tty->ready = false;
    spinlock_release_irqrestore(&g_tty_lock, flags);
}

void tty_flush(void) {
    flush_line(&console);
}

static bool input_available(tty_state_t *tty) {
    return tty == &serial ? serial_received() : keyboard_has_char();
}

static int tty_get_raw_key(tty_state_t *tty) {
    while (1) {
        if (process_exit_pending()) return -4;
        if (input_available(tty)) return (unsigned char)(tty == &serial ? serial_getc() : keyboard_getc());
        thread_t *curr = sched_get_current_thread();
        if (curr) {
            wait_node_t wn;
            wait_queue_prepare(&g_tty_waitq, &wn, NULL);
            if (input_available(tty)) {
                wait_queue_cancel(&g_tty_waitq, &wn);
                continue;
            }
            wait_queue_commit_timeout(&g_tty_waitq, &wn, 5, true);
        } else {
            keyboard_relax();
        }
    }
}

ssize_t tty_read(void *buffer, size_t count, bool uart) {
    tty_state_t *tty = uart ? &serial : &console;
    if (!buffer || count == 0)
        return 0;

    if (tty == &console && g_kbd_mode == 4) { /* K_OFF */
        return -11; /* -EAGAIN */
    }

    /* Raw / Medium-Raw scancode mode (used by Xorg kbd_drv) */
    if (tty == &console && (g_kbd_mode == 0 || g_kbd_mode == 2)) {
        if (!keyboard_has_raw_scancode()) {
            return -11; /* -EAGAIN */
        }
        size_t nread = 0;
        uint8_t *dst = (uint8_t *)buffer;
        while (nread < count && keyboard_has_raw_scancode()) {
            uint8_t code = keyboard_get_raw_scancode();
            if (!tty_put_user(dst + nread, &code, 1)) return -14;
            ++nread;
        }
        return (ssize_t)nread;
    }

    char *buf = (char *)buffer;

    /* Raw Mode (ICANON disabled) */
    if (!(tty->termios.c_lflag & TTY_LFLAG_ICANON)) {
        size_t nread = 0;
        while (nread < count) {
            int key = tty_get_raw_key(tty);
            if (key < 0) return nread ? (ssize_t)nread : key;
            char c = (char)key;

            /* Check Signals if ISIG enabled (suppressed in graphics mode) */
            if ((tty->termios.c_lflag & TTY_LFLAG_ISIG) && (uart || !fb_is_graphics_mode())) {
                int sig = 0;
                if (c == (char)tty->termios.c_cc[TTY_VINTR]) {
                    sig = SIGINT;
                } else if (c == (char)tty->termios.c_cc[TTY_VSUSP]) {
                    sig = SIGTSTP;
                } else if (c == (char)tty->termios.c_cc[TTY_VQUIT]) {
                    sig = SIGQUIT;
                }

                if (sig != 0) {
                    if (tty->foreground > 1) process_signal_pgrp(tty->foreground, sig);
                    continue;
                }
            }

            /* ICRNL / INLCR / IGNCR Input Transformations */
            if (c == '\r') {
                if (tty->termios.c_iflag & TTY_IFLAG_IGNCR) {
                    continue;
                }
                if (tty->termios.c_iflag & TTY_IFLAG_ICRNL) {
                    c = '\n';
                }
            } else if (c == '\n') {
                if (tty->termios.c_iflag & TTY_IFLAG_INLCR) {
                    c = '\r';
                }
            }

            if (tty->termios.c_lflag & TTY_LFLAG_ECHO) {
                tty_echo_char(tty, c);
            }

            if (!tty_put_user(buf + nread, &c, 1)) return -14;
            ++nread;
            if (nread >= count || !input_available(tty)) {
                break;
            }
        }
        return (ssize_t)nread;
    }

    /* Canonical Mode (ICANON enabled) */
    while (!tty->ready) {
        int key = tty_get_raw_key(tty);
        if (key < 0) return key;
        char c = (char)key;

        /* Signal checks (suppressed in graphics mode) */
        if ((tty->termios.c_lflag & TTY_LFLAG_ISIG) && (uart || !fb_is_graphics_mode())) {
            int sig = 0;
            const char *echo_str = NULL;
            if (c == (char)tty->termios.c_cc[TTY_VINTR]) { /* Ctrl+C */
                sig = SIGINT;
                echo_str = "^C\n";
                tty->len = 0;
                tty->pos = 0;
            } else if (c == (char)tty->termios.c_cc[TTY_VSUSP]) { /* Ctrl+Z */
                sig = SIGTSTP;
                echo_str = "^Z\n";
            } else if (c == (char)tty->termios.c_cc[TTY_VQUIT]) { /* Ctrl+\ */
                sig = SIGQUIT;
                echo_str = "^\\\n";
            }

            if (sig != 0) {
                if (tty->foreground > 1) process_signal_pgrp(tty->foreground, sig);
                if (echo_str && (tty->termios.c_lflag & TTY_LFLAG_ECHO)) {
                    tty_echo_str(tty, echo_str);
                }
                continue;
            }
        }

        /* EOF (Ctrl+D) */
        if (c == (char)tty->termios.c_cc[TTY_VEOF]) {
            if (tty->len == 0) {
                return 0; /* EOF */
            }
            tty->ready = true;
            break;
        }

        /* Enter / Return */
        if (c == '\r' || c == '\n') {
            if (tty->termios.c_iflag & TTY_IFLAG_ICRNL)
                c = '\n';
            if (tty->len < TTY_LINE_BUF_SIZE - 1) {
                tty->line[tty->len++] = '\n';
            }
            if (tty->termios.c_lflag & TTY_LFLAG_ECHO) {
                tty_echo_char(tty, '\n');
            }
            tty->ready = true;
            break;
        }

        /* Backspace / Erase */
        if (c == '\b' || c == 0x7F || c == (char)tty->termios.c_cc[TTY_VERASE]) {
            if (tty->len > 0) {
                tty->len--;
                if (tty->termios.c_lflag & TTY_LFLAG_ECHO) {
                    tty_echo_char(tty, '\b');
                }
            }
            continue;
        }

        /* Kill Line (Ctrl+U) */
        if (c == (char)tty->termios.c_cc[TTY_VKILL]) {
            while (tty->len > 0) {
                tty->len--;
                if (tty->termios.c_lflag & TTY_LFLAG_ECHO) {
                    tty_echo_char(tty, '\b');
                }
            }
            continue;
        }

        /* Word Erase (Ctrl+W) */
        if (c == 0x17) {
            while (tty->len > 0 && tty->line[tty->len - 1] == ' ') {
                tty->len--;
                if (tty->termios.c_lflag & TTY_LFLAG_ECHO)
                    tty_echo_char(tty, '\b');
            }
            while (tty->len > 0 && tty->line[tty->len - 1] != ' ') {
                tty->len--;
                if (tty->termios.c_lflag & TTY_LFLAG_ECHO)
                    tty_echo_char(tty, '\b');
            }
            continue;
        }

        /* Regular printable character */
        if (tty->len < TTY_LINE_BUF_SIZE - 1) {
            tty->line[tty->len++] = c;
            if (tty->termios.c_lflag & TTY_LFLAG_ECHO) {
                tty_echo_char(tty, c);
            }
        }
    }

    /* Copy from canonical line buffer to user buffer */
    size_t remaining = tty->len - tty->pos;
    size_t to_copy = count < remaining ? count : remaining;

    if (!tty_put_user(buf, tty->line + tty->pos, to_copy)) return -14;
    memset(tty->line + tty->pos, 0, to_copy);
    tty->pos += to_copy;

    if (tty->pos >= tty->len) {
        tty->len = 0;
        tty->pos = 0;
        tty->ready = false;
    }

    return (ssize_t)to_copy;
}

ssize_t tty_write(const void *buffer, size_t count, bool uart) {
    tty_state_t *tty = uart ? &serial : &console;
    if (!buffer || count == 0)
        return 0;
    char chunk[256];

    for (size_t i = 0; i < count; i++) {
        size_t index = i % sizeof(chunk);
        if (!index && !tty_get_user(chunk, (const char *)buffer + i, MIN(count - i, sizeof(chunk)))) return -14;
        char c = chunk[index];
        if (c == '\a') {
            speaker_beep(800, 50); /* Terminal Bell */
            continue;
        }

        if (c == '\n' && (tty->termios.c_oflag & TTY_OFLAG_ONLCR)) {
            if (!uart) fb_console_putc('\r'); /* serial_putc translates LF itself */
        }
        tty_output(tty, c);
    }

    return (ssize_t)count;
}

int tty_ioctl(uint64_t request, void *arg, bool uart) {
    tty_state_t *tty = uart ? &serial : &console;
    if (uart && (request >> 8) == 0x4b) return -25;
    switch (request) {
    case 0x5401: /* TCGETS */
        if (!arg)
            return -1;
        if (!tty_put_user(arg, &tty->termios, sizeof(termios_t)))
            return -14; /* -EFAULT */
        return 0;

    case 0x5402: /* TCSETS */
    case 0x5403: /* TCSETSW */
    case 0x5404: /* TCSETSF */
        if (!arg)
            return -1;
        if (!tty_get_user(&tty->termios, arg, sizeof(termios_t)))
            return -14; /* -EFAULT */
        if (request == 0x5404) flush_line(tty);
        return 0;

    case 0x5413: { /* TIOCGWINSZ */
        if (!arg)
            return -1;
        size_t cols = fb_get_cols();
        size_t rows = fb_get_rows();
        tty->winsize.ws_col = (cols > 0) ? (uint16_t)cols : 80;
        tty->winsize.ws_row = (rows > 0) ? (uint16_t)rows : 24;
        tty->winsize.ws_xpixel = (uint16_t)fb_get_width();
        tty->winsize.ws_ypixel = (uint16_t)fb_get_height();
        if (!tty_put_user(arg, &tty->winsize, sizeof(winsize_t)))
            return -14; /* -EFAULT */
        return 0;
    }

    case 0x5414: /* TIOCSWINSZ */
        if (!arg)
            return -1;
        if (!tty_get_user(&tty->winsize, arg, sizeof(winsize_t)))
            return -14; /* -EFAULT */
        return 0;

    case 0x540F: /* TIOCGPGRP */ {
        if (!arg)
            return -1;
        pid_t pgrp = tty->foreground ? tty->foreground : 1;
        if (!tty_put_user(arg, &pgrp, sizeof(pid_t)))
            return -14; /* -EFAULT */
        return 0;
    }

    case 0x5410: /* TIOCSPGRP */ {
        if (!arg)
            return -1;
        pid_t pgrp = 1;
        if (!tty_get_user(&pgrp, arg, sizeof(pid_t)))
            return -14; /* -EFAULT */
        if (pgrp > 0)
            tty->foreground = pgrp;
        return 0;
    }

    case 0x540E: /* TIOCSCTTY */ {
        process_t *curr = sched_get_current_process();
        if (curr) {
            if (uart && !curr->euid) __atomic_store_n(&separate_serial, true, __ATOMIC_RELEASE);
            curr->has_ctty = true;
            if (!curr->ctty) {
                curr->ctty = vfs_lookup(uart ? "/dev/serial" : "/dev/console");
            }
            if (curr->pgid > 1) {
                tty->foreground = curr->pgid;
            }
        }
        return 0;
    }

    case 0x5422: /* TIOCNOTTY */ {
        process_t *curr = sched_get_current_process();
        if (curr) {
            curr->has_ctty = false;
            curr->ctty = NULL;
        }
        return 0;
    }

    case 0x541B: { /* FIONREAD */
        if (!arg)
            return -1;
        int avail = tty_has_input(uart) ? 1 : 0;
        if (!tty_put_user(arg, &avail, sizeof(int)))
            return -14; /* -EFAULT */
        return 0;
    }

    case 0x4B3A: { /* KDSETMODE (0 = KD_TEXT, 1 = KD_GRAPHICS) */
        uintptr_t mode = (uintptr_t)arg;
        if (mode == 1) {
            fb_set_graphics_mode(true);
        } else {
            fb_set_graphics_mode(false);
        }
        return 0;
    }

    case 0x4B3B: { /* KDGETMODE */
        if (!arg)
            return -1;
        int mode = fb_is_graphics_mode() ? 1 : 0;
        if (!tty_put_user(arg, &mode, sizeof(int)))
            return -14; /* -EFAULT */
        return 0;
    }

    case 0x5600: { /* VT_OPENQRY */
        if (!arg)
            return -1;
        int one = 1;
        if (!tty_put_user(arg, &one, sizeof(int)))
            return -14; /* -EFAULT */
        return 0;
    }

    case 0x5603: { /* VT_GETSTATE */
        if (!arg)
            return -1;
        uint16_t st[3] = {1, 0, 1}; /* v_active, v_signal, v_state */
        if (!tty_put_user(arg, st, sizeof(st)))
            return -14; /* -EFAULT */
        return 0;
    }

    case 0x5601: { /* VT_GETMODE */
        if (!arg)
            return -1;
        uint8_t zero_buf[8] = {0};
        if (!tty_put_user(arg, zero_buf, sizeof(zero_buf)))
            return -14; /* -EFAULT */
        return 0;
    }

    case 0x5602: /* VT_SETMODE */
    case 0x5604: /* VT_SENDSIG */
    case 0x5605: /* VT_RELDISP */
    case 0x5606: /* VT_ACTIVATE */
    case 0x5607: /* VT_WAITACTIVE */
    case 0x5608: /* VT_DISALLOCATE */
        return 0;

    case 0x4B44: { /* KDGKBMODE */
        if (!arg)
            return -1;
        if (!tty_put_user(arg, &g_kbd_mode, sizeof(int)))
            return -14; /* -EFAULT */
        return 0;
    }

    case 0x4B45: { /* KDSKBMODE */
        int mode = (int)(uintptr_t)arg;
        if (mode < 0 || mode > 4) {
            return -22; /* -EINVAL */
        }
        g_kbd_mode = mode;
        return 0;
    }

    case 0x4B64: { /* KDGETLED / KDGKBLED */
        if (!arg)
            return -22;
        int leds = (int)keyboard_get_led_mask();
        if (!tty_put_user(arg, &leds, sizeof(int)))
            return -14;
        return 0;
    }

    case 0x4B65: { /* KDSETLED / KDSKBLED */
        uintptr_t leds = (uintptr_t)arg;
        keyboard_set_leds((leds & 0x02) != 0, (leds & 0x04) != 0, (leds & 0x01) != 0);
        return 0;
    }

    case 0x4B33: { /* KDGKBTYPE */
        if (!arg)
            return -22;
        uint8_t kbtype = 0x02; /* KB_101 */
        if (!tty_put_user(arg, &kbtype, sizeof(kbtype)))
            return -14;
        return 0;
    }

    case 0x540B: { /* TCFLSH */
        int queue = (int)(uintptr_t)arg;
        if (queue == 0 /* TCIFLUSH */ || queue == 2 /* TCIOFLUSH */) {
            flush_line(tty);
            if (uart) {
                for (int i = 0; i < 16 && serial_received(); ++i) (void)serial_getc();
            } else {
                keyboard_flush();
                keyboard_raw_flush();
            }
        }
        return 0;
    }

    case 0x4B2F: /* KIOCSOUND */
    case 0x4B30: /* KDMKTONE */
        return 0;

    case 0x4B46: /* KDGKBENT */
        return -1;

    case 0x80045430: /* TIOCGPTN */
        return -25; /* -ENOTTY: Console /dev/tty is not a pseudo-terminal */

    default:
        return 0; /* Graceful fallback */
    }
}

bool tty_has_input(bool uart) {
    tty_state_t *tty = uart ? &serial : &console;
    if (tty == &console && (g_kbd_mode == 0 || g_kbd_mode == 2))
        return keyboard_has_raw_scancode();
    if (tty == &console && g_kbd_mode == 4)
        return false; /* K_OFF */
    if (tty->len > tty->pos || tty->ready)
        return true;
    return input_available(tty);
}

