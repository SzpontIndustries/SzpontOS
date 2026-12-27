/*
 * SzpontOS - UNIX98 Pseudo-Terminal (PTY/PTS) Subsystem Implementation
 * Inspired by FreeBSD sys/kern/tty_pts.c
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/pty.h>
#include <drivers/rtc.h>
#include <drivers/tty.h>
#include <fs/devfs.h>
#include <fs/vfs.h>
#include <mm/heap.h>
#include <sched/sched.h>
#include <sched/process.h>
#include <sched/waitqueue.h>
#include <kernel/spinlock.h>
#include <kernel/signal.h>
#include <kernel/string.h>
#include <kernel/kprint.h>
#include <mm/usercopy.h>

static inline bool pty_put_user(void *dst, const void *src, size_t len) {
    if (!dst || len == 0) return true;
    if ((uintptr_t)dst <= USER_ADDR_MAX) {
        return copy_to_user((uintptr_t)dst, src, len);
    }
    memcpy(dst, src, len);
    return true;
}

static inline bool pty_get_user(void *dst, const void *src, size_t len) {
    if (!src || len == 0) return true;
    if ((uintptr_t)src <= USER_ADDR_MAX) {
        return copy_from_user(dst, (uintptr_t)src, len);
    }
    memcpy(dst, src, len);
    return true;
}

#define PTY_BUFFER_SIZE 4096
/* A visual kill or reprint can use eight bytes per input tab. Include
 * the reprint key (itself configurable as a tab) and a CR/LF prefix.
 * Ordinary output still has a 4 KiB high-water mark. */
#define PTY_OUTPUT_SIZE (8 * PTY_BUFFER_SIZE + 8 + 2)
#define PTY_NONBLOCK 0x0800U
#define PTY_READ_EVENTS (POLLIN | POLLRDNORM)
#define PTY_WRITE_EVENTS (POLLOUT | POLLWRNORM)

enum { TCGETS = 0x5401, TCSETS, TCSETSW, TCSETSF, TCSBRK = 0x5409, TCXONC, TCFLSH };
enum { TCIFLUSH, TCOFLUSH, TCIOFLUSH };
enum { TCOOFF, TCOON, TCIOFF, TCION };
enum { TIOCSCTTY = 0x540E, TIOCGPGRP, TIOCSPGRP, TIOCNOTTY = 0x5422, TIOCGSID = 0x5429 };

/* sys_open clones the devfs node. Poll watches use the clone's address. */
typedef struct pty_open {
    vfs_node_t *node;
    struct pty_open *next;
} pty_open_t;

typedef struct {
    uint32_t value, minimum;
    uint8_t remaining;
} pty_utf8_t;

typedef struct {
    uint32_t base;
    uint8_t width, suffix;
    bool after_joiner;
} pty_cluster_t;

typedef struct {
    size_t column;
    pty_utf8_t utf8;
    pty_cluster_t cluster;
    bool after_erase; /* Backspace closed the terminal's retained graphic. */
} pty_cursor_t;

typedef struct pty_pair {
    int index;
    bool allocated;
    bool locked;
    struct winsize ws;
    termios_t term;
    uint64_t read_epoch;

    /* Master -> Slave buffer */
    char m2s_buf[PTY_BUFFER_SIZE];
    size_t m2s_head;
    size_t m2s_tail;
    size_t m2s_count;
    size_t m2s_ready; /* Bytes before the editable canonical suffix. */
    uint8_t m2s_kind[PTY_BUFFER_SIZE];
    uint8_t echo_width[PTY_BUFFER_SIZE];
    /* Input boundaries are independent of ECHO and interleaved slave writes. */
    pty_cluster_t edit_cluster;
    pty_utf8_t edit_utf8;
    size_t edit_lead;
    bool literal_next;

    /* Slave -> Master buffer */
    char *s2m_buf;
    pty_cursor_t cursor;
    uint8_t *pending_width; /* Lead byte of an editable echo, or NULL for slave output. */
    size_t s2m_head;
    size_t s2m_tail;
    size_t s2m_count;
    bool stopped;
    bool manual_stop;
    /* TCIOFF/TCION must reach the peer even when normal output is stopped. */
    uint8_t flow[16];
    size_t flow_count;

    spinlock_t lock;
    wait_queue_t m2s_wq;
    wait_queue_t s2m_wq;
    pty_session_t session;
    vfs_node_t *master_node;
    vfs_node_t *slave_node;
    pty_open_t *slaves;
    bool slave_hung_up;
} pty_pair_t;

enum { PTY_DATA, PTY_SUFFIX, PTY_MARK, PTY_EOL, PTY_EOF };
enum { PTY_HIDDEN = 255 }; /* Distinguish unechoed data from visible zero-width suffixes. */

static void pty_rebuild_edit(pty_pair_t *pty, size_t count);

static pty_pair_t g_ptys[MAX_PTS];
static bool g_reserved[MAX_PTS]; /* Until devfs teardown and last slave close. */
static spinlock_t g_pty_global_lock = SPINLOCK_INIT;

static vfs_ops_t g_ptmx_ops;
static vfs_ops_t g_pty_master_ops;
static vfs_ops_t g_pty_slave_ops;
static vfs_ops_t g_pts_device_ops;

static void pty_notify_slaves_locked(pty_pair_t *pty, unsigned events) {
    for (pty_open_t *s = pty->slaves; s; s = s->next)
        vfs_poll_notify(s->node, events);
}

/* Each open has its own node. The VFS write callback lacks a file argument. */
static bool pty_nonblock(vfs_node_t *node) {
    process_t *p = sched_get_current_process();
    for (int i = 0; p && i < MAX_FD; ++i) {
        if (!p->fds[i]) continue;
        file_descriptor_t *file = fd_get(p, i);
        if (!file) continue;
        bool match = file->node == node;
        bool nonblock = file->flags & PTY_NONBLOCK;
        fd_release(file);
        if (match) return nonblock;
    }
    return false;
}

static bool pty_interrupted(void) {
    thread_t *t = sched_get_current_thread();
    process_t *p = sched_get_current_process();
    return !t || !p || process_exit_pending() ||
           ((p->pending_signals | t->thread_pending) & ~t->blocked_signals);
}

/* Always return with the pair locked. Register before releasing the lock so
 * even a single read, resume or close between prepare and commit wakes us. */
static int pty_wait_locked(pty_pair_t *pty, wait_queue_t *queue, bool nonblock) {
    if (nonblock) return -11;
    if (pty_interrupted()) return -4;
    wait_node_t wn;
    wait_queue_prepare(queue, &wn, NULL);
    spinlock_release(&pty->lock);
    wait_queue_commit_timeout(queue, &wn, 0, false);
    spinlock_acquire(&pty->lock);
    if (!pty->allocated || pty->slave_hung_up) return -5;
    return pty_interrupted() ? -4 : 0;
}

static bool pty_output_ready(pty_pair_t *pty) {
    return pty->flow_count || (!pty->stopped && pty->s2m_count);
}

static unsigned pty_post_flags(const pty_pair_t *pty) {
    return (pty->term.c_oflag & TTY_OFLAG_OPOST) ? pty->term.c_oflag : 0;
}

static size_t pty_tab_width(size_t column) {
    return 8 - column % 8;
}

/* poll cannot inspect the next byte. Allow room for either a tab at the
 * current stop or a newline, including caret notation on the echo side. */
static size_t pty_output_reserve(const pty_pair_t *pty, bool echo) {
    unsigned flags = pty_post_flags(pty);
    bool caret = echo && (pty->term.c_lflag & TTY_LFLAG_ECHOCTL);
    size_t n = (flags & TTY_OFLAG_ONLCR) || caret ? 2 : 1;
    if ((flags & TTY_OFLAG_TABDLY) == TTY_OFLAG_TAB3) {
        size_t tab = pty_tab_width(pty->cursor.column);
        if (tab > n) n = tab;
    }
    return n;
}

static bool pty_slave_writable(const pty_pair_t *pty) {
    return pty->allocated && !pty->stopped &&
           pty->s2m_count + pty_output_reserve(pty, false) <= PTY_BUFFER_SIZE;
}

static void pty_output_changed(pty_pair_t *pty) {
    if (pty_output_ready(pty)) vfs_poll_notify(pty->master_node, PTY_READ_EVENTS);
    if (pty_slave_writable(pty))
        pty_notify_slaves_locked(pty, PTY_WRITE_EVENTS);
    wait_queue_wake_all(&pty->m2s_wq);
    wait_queue_wake_all(&pty->s2m_wq);
}

static void pty_flush_locked(pty_pair_t *pty, unsigned selector) {
    pty->pending_width = NULL;
    if (selector != TCOFLUSH) {
        pty->literal_next = false;
        ++pty->read_epoch;
        pty->m2s_head = pty->m2s_tail = pty->m2s_count = pty->m2s_ready = 0;
        pty_rebuild_edit(pty, 0);
    }
    if (selector != TCIFLUSH) {
        pty->cursor.utf8.remaining = 0;
        pty->cursor.cluster = (pty_cluster_t){0};
        pty->cursor.after_erase = false;
        pty->s2m_head = pty->s2m_tail = pty->s2m_count = 0;
        pty->flow_count = 0;
        pty_output_changed(pty);
    }
    vfs_poll_notify(pty->master_node, PTY_WRITE_EVENTS);
    wait_queue_wake_all(&pty->m2s_wq);
}

/* =========================================================================
 * Master Node Operations
 * ========================================================================= */

static ssize_t pty_read_output(vfs_node_t *node, size_t size, void *buffer, bool nonblock) {
    pty_pair_t *pty = (pty_pair_t *)node->device_data;
    if (!pty || !buffer || size == 0)
        return 0;

    char *dst = (char *)buffer;
    size_t read_bytes = 0;

    spinlock_acquire(&pty->lock);
    while (!pty_output_ready(pty)) {
        int rc = pty->slave_hung_up ? -5 : pty_wait_locked(pty, &pty->s2m_wq, nonblock);
        if (rc && !pty_output_ready(pty)) {
            spinlock_release(&pty->lock);
            return rc;
        }
    }
    if (pty->flow_count) {
        read_bytes = size < pty->flow_count ? size : pty->flow_count;
        if (!pty_put_user(dst, pty->flow, read_bytes)) {
            spinlock_release(&pty->lock);
            return -14;
        }
        pty->flow_count -= read_bytes;
        memmove(pty->flow, pty->flow + read_bytes, pty->flow_count);
    }
    while (!pty->stopped && read_bytes < size && pty->s2m_count > 0) {
        size_t n = PTY_OUTPUT_SIZE - pty->s2m_tail;
        if (n > pty->s2m_count) n = pty->s2m_count;
        if (n > size - read_bytes) n = size - read_bytes;
        if (!pty_put_user(dst + read_bytes, pty->s2m_buf + pty->s2m_tail, n)) {
            if (read_bytes) break;
            spinlock_release(&pty->lock);
            return -14;
        }
        read_bytes += n;
        pty->s2m_tail = (pty->s2m_tail + n) % PTY_OUTPUT_SIZE;
        pty->s2m_count -= n;
    }
    if (pty_slave_writable(pty))
        pty_notify_slaves_locked(pty, PTY_WRITE_EVENTS);
    spinlock_release(&pty->lock);
    wait_queue_wake_all(&pty->s2m_wq);
    wait_queue_wake_all(&pty->m2s_wq); /* echo space */
    vfs_poll_notify(node, PTY_WRITE_EVENTS);
    return (ssize_t)read_bytes;
}

static ssize_t pty_master_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    (void)offset;
    return pty_read_output(node, size, buffer, pty_nonblock(node));
}

static int pty_get_termios(pty_pair_t *pty, uintptr_t arg) {
    if (!arg) return -14;
    spinlock_acquire(&pty->lock);
    termios_t settings = pty->term;
    spinlock_release(&pty->lock);
    return copy_to_user(arg, &settings, sizeof(settings)) ? 0 : -14;
}

/* A valid 0xff needs escaping only if it survives seven-bit stripping. */
static size_t pty_input_reserve(const pty_pair_t *pty) {
    unsigned mask = TTY_IFLAG_PARMRK | TTY_IFLAG_ISTRIP;
    return (pty->term.c_iflag & mask) == TTY_IFLAG_PARMRK ? 2 : 1;
}

static void pty_publish_input(pty_pair_t *pty, bool complete) {
    if (!complete) {
        /* Even after earlier records drain, the editable line must leave
         * room for the largest encoding (also after TCSETS). */
        size_t editable = pty->m2s_count - pty->m2s_ready;
        if (PTY_BUFFER_SIZE - editable >= pty_input_reserve(pty)) return;
        pty->m2s_kind[(pty->m2s_head + PTY_BUFFER_SIZE - 1) % PTY_BUFFER_SIZE] = PTY_EOL;
    }
    pty->m2s_ready = pty->m2s_count;
    pty->cursor.after_erase = false;
    pty->pending_width = NULL;
    if (pty->term.c_lflag & TTY_LFLAG_ICANON) pty_rebuild_edit(pty, 0);
}

static void pty_apply_locked(pty_pair_t *pty, termios_t settings, bool flush) {
    bool was_canon = pty->term.c_lflag & TTY_LFLAG_ICANON;
    bool canon = settings.c_lflag & TTY_LFLAG_ICANON;
    if (was_canon != canon || settings.c_cc[TTY_VMIN] != pty->term.c_cc[TTY_VMIN] ||
        settings.c_cc[TTY_VTIME] != pty->term.c_cc[TTY_VTIME])
        ++pty->read_epoch;
    if (memcmp(&pty->term, &settings, sizeof(settings))) pty->literal_next = false;
    bool utf8_changed = (pty->term.c_iflag ^ settings.c_iflag) & TTY_IFLAG_IUTF8;
    if (was_canon != canon || utf8_changed) {
        pty->cursor.after_erase = false;
        pty->cursor.utf8.remaining = 0;
        pty->cursor.cluster = (pty_cluster_t){0};
        pty->pending_width = NULL;
    }
    pty->term = settings;
    if (was_canon != canon) pty_rebuild_edit(pty, 0);
    else if (canon && utf8_changed && !flush)
        pty_rebuild_edit(pty, pty->m2s_count - pty->m2s_ready);
    if (!(settings.c_iflag & TTY_IFLAG_IXON) && !pty->manual_stop && pty->stopped) {
        pty->stopped = false;
    }
    if (flush) {
        pty_flush_locked(pty, TCIFLUSH);
    } else if (was_canon && !canon) {
        /* EOF markers occupy ring slots but are not input bytes. */
        size_t kept = 0;
        for (size_t i = 0; i < pty->m2s_count; ++i) {
            size_t from = (pty->m2s_tail + i) % PTY_BUFFER_SIZE;
            if (pty->m2s_kind[from] == PTY_EOF) continue;
            size_t to = (pty->m2s_tail + kept++) % PTY_BUFFER_SIZE;
            pty->m2s_buf[to] = pty->m2s_buf[from];
            pty->m2s_kind[to] = PTY_DATA;
        }
        pty->m2s_head = (pty->m2s_tail + kept) % PTY_BUFFER_SIZE;
        pty->m2s_ready = pty->m2s_count = kept;
    } else if (!was_canon && canon && pty->m2s_count) {
        /* Deliver pending raw input as a record before the next edited line. */
        pty->m2s_kind[(pty->m2s_head + PTY_BUFFER_SIZE - 1) % PTY_BUFFER_SIZE] = PTY_EOL;
    }
    if (canon) pty_publish_input(pty, false);
    pty_notify_slaves_locked(pty, PTY_READ_EVENTS);
    vfs_poll_notify(pty->master_node, PTY_WRITE_EVENTS);
    pty_output_changed(pty);
}

static bool pty_cc(const pty_pair_t *pty, unsigned index, uint8_t c) {
    return c != 0 && c == pty->term.c_cc[index];
}

/* Only an operation larger than the normal queue may use the expansion
 * area, and only on an empty queue. No reader can see a partial edit. */
static bool pty_echo_fits(const pty_pair_t *pty, size_t n) {
    return !n || pty->s2m_count + n <= PTY_BUFFER_SIZE ||
           (!pty->s2m_count && n <= PTY_OUTPUT_SIZE);
}

static bool pty_master_writable(const pty_pair_t *pty) {
    if (pty->slave_hung_up || PTY_BUFFER_SIZE - pty->m2s_count < pty_input_reserve(pty)) return false;
    unsigned flags = pty->term.c_lflag;
    if (flags & TTY_LFLAG_ECHO) return pty_echo_fits(pty, pty_output_reserve(pty, true));
    if ((flags & TTY_LFLAG_ICANON) && (flags & TTY_LFLAG_ECHONL))
        return pty_echo_fits(pty, (pty_post_flags(pty) & TTY_OFLAG_ONLCR) ? 2 : 1);
    return true;
}

/* A backspace can shorten the next tab even as the queue grows. Recheck
 * writers on both sides when a cursor change can free a reservation. */
static void pty_recheck_writers(pty_pair_t *pty) {
    unsigned flags = pty_post_flags(pty);
    if ((flags & TTY_OFLAG_TABDLY) != TTY_OFLAG_TAB3 && !(flags & TTY_OFLAG_ONOCR)) return;
    wait_queue_wake_all(&pty->m2s_wq);
    if (pty->s2m_count + 8 <= PTY_BUFFER_SIZE) return;
    if (pty_master_writable(pty)) vfs_poll_notify(pty->master_node, PTY_WRITE_EVENTS);
    if (pty_slave_writable(pty)) pty_notify_slaves_locked(pty, PTY_WRITE_EVENTS);
}

/* Share wcwidth's generated, freestanding data. Low bits encode width + 1. */
struct unicode_range { uint32_t last; uint16_t flags, mapping; };
struct case_delta { int upper, lower; };
#include "../../../libc/src/wchar/unicode.inc"

static unsigned pty_cell_width(uint32_t cp) {
    if (cp < 128) return 1;
    size_t lo = 0, hi = sizeof(unicode_ranges) / sizeof(unicode_ranges[0]) - 1;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (unicode_ranges[mid].last < cp) lo = mid + 1;
        else hi = mid;
    }
    unsigned encoded = unicode_ranges[lo].flags & 3;
    return encoded ? encoded - 1 : 1; /* U+FFFD for nonprintables */
}

static bool pty_regional(uint32_t cp) {
    return cp >= 0x1f1e6 && cp <= 0x1f1ff;
}

static bool pty_pictograph(uint32_t cp) {
    return (cp >= 0x1f000 && cp <= 0x1faff && !pty_regional(cp)) ||
           (cp >= 0x2190 && cp <= 0x2bff) || cp == 0xa9 || cp == 0xae ||
           cp == 0x203c || cp == 0x2049 || cp == 0x2122 || cp == 0x2139 ||
           cp == 0x3030 || cp == 0x303d || cp == 0x3297 || cp == 0x3299;
}

/* TerminalSession::put_codepoint: return only newly occupied columns.
 * A nonzero suffix means this scalar belongs to the preceding graphic. */
static unsigned pty_cluster_push(pty_cluster_t *g, uint32_t cp) {
    unsigned width = pty_cell_width(cp);
    bool pair = pty_regional(cp) && pty_regional(g->base) && !g->suffix;
    bool joined = g->after_joiner && pty_pictograph(cp);
    bool toned = cp >= 0x1f3fb && cp <= 0x1f3ff && pty_pictograph(g->base);
    /* Consecutive orphan marks form one invisible edit, never a base for
     * the next printable character. Marks and Cf have zero libc width. */
    if (!g->base || (width && !pair && !joined && !toned)) {
        *g = (pty_cluster_t){.base = cp, .width = width};
        return width;
    }
    g->after_joiner = cp == 0x200d && pty_pictograph(g->base);
    if (g->suffix == 16) return 0; /* Cell::max_suffix; keep consuming joins */
    ++g->suffix;
    bool key = g->base == '#' || g->base == '*' || (g->base >= '0' && g->base <= '9');
    if (g->width == 1 && (pair || joined || toned || (key && cp == 0x20e3) ||
                          (cp == 0xfe0f && (key || pty_pictograph(g->base))))) {
        g->width = 2;
        return 1;
    }
    return 0;
}

static pty_utf8_t pty_utf8_start(uint8_t c) {
    if (c >= 0xc2 && c <= 0xdf) return (pty_utf8_t){c & 31, 0x80, 1};
    if (c >= 0xe0 && c <= 0xef) return (pty_utf8_t){c & 15, 0x800, 2};
    if (c >= 0xf0 && c <= 0xf4) return (pty_utf8_t){c & 7, 0x10000, 3};
    return (pty_utf8_t){0};
}

/* Caller has checked the continuation tag and remaining byte count. */
static bool pty_utf8_append(pty_utf8_t *u, uint8_t c) {
    u->value = (u->value << 6) | (c & 63);
    --u->remaining;
    return !u->remaining && u->value >= u->minimum && u->value <= 0x10ffff &&
           (u->value < 0xd800 || u->value > 0xdfff);
}

/* Translate once, before touching the ring or decoder. OCRNL's result is
 * not another input newline, nor is ONLCR's inserted CR subject to ONOCR. */
static size_t pty_transform(const pty_pair_t *pty, size_t column, uint8_t c,
                            bool caret, uint8_t bytes[8]) {
    if (caret && ((c < ' ' && c != '\t') || c == 127)) {
        bytes[0] = '^';
        bytes[1] = c ^ 0x40;
        return 2;
    }
    unsigned flags = pty_post_flags(pty);
    if (c == '\r') {
        if (!column && (flags & TTY_OFLAG_ONOCR)) return 0;
        if (flags & TTY_OFLAG_OCRNL) c = '\n';
    } else if (c == '\n' && (flags & TTY_OFLAG_ONLCR)) {
        bytes[0] = '\r';
        bytes[1] = '\n';
        return 2;
    } else if (c == '\t' && (flags & TTY_OFLAG_TABDLY) == TTY_OFLAG_TAB3) {
        size_t n = pty_tab_width(column);
        memset(bytes, ' ', n);
        return n;
    } else if ((flags & TTY_OFLAG_OLCUC) && c >= 'a' && c <= 'z') {
        c -= 'a' - 'A';
    }
    bytes[0] = c;
    return 1;
}

static void pty_track_byte(pty_pair_t *pty, pty_cursor_t *cursor, uint8_t c) {
    /* Provisionally count a lead as one replacement cell. An interrupted
     * sequence keeps that cell; only a valid completion corrects it. */
    pty_utf8_t *u = &cursor->utf8;
    if (u->remaining && (c & 0xc0) == 0x80) {
        bool valid = pty_utf8_append(u, c);
        if (!u->remaining) {
            cursor->after_erase = false;
            unsigned width = pty_cluster_push(&cursor->cluster, valid ? u->value : 0xfffd);
            cursor->column = cursor->column - 1 + width;
            if (cursor == &pty->cursor && pty->pending_width) {
                *pty->pending_width = width;
                pty->pending_width = NULL;
            }
        }
        return;
    }
    if (cursor == &pty->cursor) pty->pending_width = NULL;
    if (u->remaining) cursor->cluster = (pty_cluster_t){0};
    u->remaining = 0;
    if (c >= 128 && (pty->term.c_iflag & TTY_IFLAG_IUTF8)) {
        *u = pty_utf8_start(c);
        if (!u->remaining) cursor->cluster = (pty_cluster_t){.base = 0xfffd, .width = 1};
        ++cursor->column;
        return;
    }
    cursor->after_erase = false;
    cursor->cluster = (pty_cluster_t){0};
    if (c == '\r' || (c == '\n' && (pty_post_flags(pty) & TTY_OFLAG_ONLRET))) cursor->column = 0;
    else if (c == '\t') cursor->column += pty_tab_width(cursor->column);
    else if (c == '\b' && cursor->column) --cursor->column;
    else if (c >= ' ' && c != 127) {
        cursor->cluster = (pty_cluster_t){.base = c, .width = 1};
        ++cursor->column;
    }
}

static void pty_output_byte(pty_pair_t *pty, uint8_t c) {
    pty->s2m_buf[pty->s2m_head] = c;
    pty->s2m_head = (pty->s2m_head + 1) % PTY_OUTPUT_SIZE;
    ++pty->s2m_count;
    pty_track_byte(pty, &pty->cursor, c);
}

/* Use the same translation for sizing and emitting. A quoted newline is
 * data (^J with ECHOCTL), unlike the newline terminating a record. */
static size_t pty_echo(pty_pair_t *pty, uint8_t c, bool newline, pty_cursor_t *preview) {
    uint8_t bytes[8];
    bool caret = !newline && (pty->term.c_lflag & TTY_LFLAG_ECHOCTL);
    size_t column = preview ? preview->column : pty->cursor.column;
    size_t n = pty_transform(pty, column, c, caret, bytes);
    for (size_t i = 0; i < n; ++i) {
        if (preview) pty_track_byte(pty, preview, bytes[i]);
        else pty_output_byte(pty, bytes[i]);
    }
    return n;
}

static void pty_echo_data(pty_pair_t *pty, size_t slot) {
    uint8_t c = pty->m2s_buf[slot];
    size_t before = pty->cursor.column;
    bool continuation = pty->cursor.utf8.remaining && (c & 0xc0) == 0x80;
    size_t emitted = pty_echo(pty, c, false, NULL);
    /* Continuations are charged to the lead, never to both slots. */
    pty->echo_width[slot] = !continuation && pty->cursor.column > before ? pty->cursor.column - before : 0;
    if (emitted && !continuation && pty->cursor.utf8.remaining)
        pty->pending_width = &pty->echo_width[slot];
}

static size_t pty_back(size_t head, size_t n) {
    return (head + PTY_BUFFER_SIZE - n) % PTY_BUFFER_SIZE;
}

/* A pending scalar is one independently erasable replacement. Only after
 * validation may its lead become part of the previous cluster. */
static void pty_edit_byte(pty_pair_t *pty, size_t slot) {
    uint8_t c = pty->m2s_buf[slot];
    pty_utf8_t *u = &pty->edit_utf8;
    pty_cluster_t *g = &pty->edit_cluster;
    pty->m2s_kind[slot] = PTY_DATA;
    if (!(pty->term.c_iflag & TTY_IFLAG_IUTF8)) return;
    if (u->remaining && (c & 0xc0) == 0x80) {
        pty->m2s_kind[slot] = PTY_SUFFIX;
        if (pty_utf8_append(u, c)) {
            pty_cluster_push(g, u->value);
            if (g->suffix) pty->m2s_kind[pty->edit_lead] = PTY_SUFFIX;
        } else if (!u->remaining) *g = (pty_cluster_t){.base = 0xfffd, .width = 1};
        return;
    }
    if (u->remaining) *g = (pty_cluster_t){0};
    *u = pty_utf8_start(c);
    if (u->remaining) pty->edit_lead = slot;
    else if (c >= ' ' && c < 127) pty_cluster_push(g, c);
    else if (c >= 128) *g = (pty_cluster_t){.base = 0xfffd, .width = 1};
    else *g = (pty_cluster_t){0};
}

static void pty_rebuild_edit(pty_pair_t *pty, size_t count) {
    pty->edit_cluster = (pty_cluster_t){0};
    pty->edit_utf8.remaining = 0;
    for (; count; --count) {
        size_t slot = pty_back(pty->m2s_head, count);
        if (pty->m2s_kind[slot] != PTY_MARK) pty_edit_byte(pty, slot);
    }
}

static size_t pty_cluster_size(const pty_pair_t *pty, size_t head, size_t left) {
    size_t n = 0;
    while (n < left) {
        ++n;
        uint8_t kind = pty->m2s_kind[pty_back(head, n)];
        if (kind != PTY_SUFFIX && kind != PTY_MARK) break;
    }
    return n;
}

/* Size and emit the same visual operation, using the cells charged when
 * the bytes were echoed, even across ECHO, TAB3 and IUTF8 changes. */
static size_t pty_clear_echo(pty_pair_t *pty, size_t count, bool emit) {
    size_t length = 0;
    for (size_t i = 1; i <= count; ++i) {
        size_t slot = pty_back(pty->m2s_head, i);
        unsigned width = pty->echo_width[slot];
        if (width == PTY_HIDDEN) continue;
        bool tab = pty->m2s_buf[slot] == '\t';
        length += width * (tab ? 1 : 3);
        if (!emit) continue;
        for (unsigned j = 0; j < width; ++j) {
            pty_output_byte(pty, '\b');
            if (!tab) {
                pty_output_byte(pty, ' ');
                pty_output_byte(pty, '\b');
            }
        }
    }
    return length;
}

/* After erasing an intervening graphic, Szponterm cannot attach a suffix
 * to the exposed base. On the final continuation, redraw just that cluster
 * (including the provisional replacement), never a hidden input byte.
 * The replay consists solely of graphic bytes, so its byte cost is exact. */
static size_t pty_resume_echo(const pty_pair_t *pty, uint8_t c) {
    if (!pty->cursor.after_erase || pty->edit_utf8.remaining != 1 || (c & 0xc0) != 0x80)
        return 0;
    pty_utf8_t u = pty->edit_utf8;
    if (!pty_utf8_append(&u, c)) return 0;
    size_t prefix = (pty->m2s_head + PTY_BUFFER_SIZE - pty->edit_lead) % PTY_BUFFER_SIZE;
    size_t count = prefix;
    pty_cluster_t g = pty->edit_cluster;
    pty_cluster_push(&g, u.value);
    if (g.suffix) {
        size_t left = pty->m2s_count - pty->m2s_ready - prefix;
        count += pty_cluster_size(pty, pty->edit_lead, left);
    } else if (pty->cursor.utf8.remaining) {
        return 0; /* An ordinary new base is already being echoed. */
    }
    for (size_t i = 1; i <= count; ++i)
        if (pty->echo_width[pty_back(pty->m2s_head, i)] == PTY_HIDDEN) return 0;
    return count;
}

static bool pty_erase(pty_pair_t *pty, uint8_t c, bool word, bool kill) {
    unsigned flags = pty->term.c_lflag;
    bool echo = flags & TTY_LFLAG_ECHO;
    bool visual = echo && (flags & TTY_LFLAG_ECHOE) &&
                  (!kill || ((flags & TTY_LFLAG_ECHOK) && (flags & TTY_LFLAG_ECHOKE)));
    size_t left = pty->m2s_count - pty->m2s_ready;
    if (!left) return true;
    size_t head = pty->m2s_head, length = 0;
    bool seen_word = false;
    do {
        size_t n = pty_cluster_size(pty, head, left);
        size_t slot = pty_back(head, n);
        uint8_t ch = pty->m2s_buf[slot];
        if (word) {
            bool in_word = ch >= 128 || ch == '_' || (ch >= '0' && ch <= '9') ||
                           (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
            if (seen_word && !in_word) break;
            seen_word |= in_word;
        }
        head = slot;
        left -= n;
    } while (left && (word || kill));

    size_t removed = pty->m2s_count - pty->m2s_ready - left;
    if (visual) {
        length = pty_clear_echo(pty, removed, false);
        if (!pty_echo_fits(pty, length)) return false;
        if (length) {
            pty_clear_echo(pty, removed, true);
            pty->cursor.after_erase = left != 0;
        }
    } else if (echo) {
        bool newline = kill && (flags & TTY_LFLAG_ECHOK);
        pty_cursor_t preview = pty->cursor;
        length = pty_echo(pty, c, false, &preview);
        if (newline) length += pty_echo(pty, '\n', true, &preview);
        if (!pty_echo_fits(pty, length)) return false;
        pty_echo(pty, c, false, NULL);
        if (newline) pty_echo(pty, '\n', true, NULL);
    }
    if (pty->pending_width) {
        size_t lead = pty->pending_width - pty->echo_width;
        if ((lead + PTY_BUFFER_SIZE - head) % PTY_BUFFER_SIZE < removed) pty->pending_width = NULL;
    }
    pty->m2s_head = head;
    pty->m2s_count = pty->m2s_ready + left;
    size_t tail = pty_cluster_size(pty, head, left);
    pty_rebuild_edit(pty, tail);
    /* An interrupted scalar can now be completed against its original base. */
    if (pty->edit_utf8.remaining && tail < left)
        pty_rebuild_edit(pty, tail + pty_cluster_size(pty, pty_back(head, tail), left - tail));
    return true;
}

static bool pty_reprint(pty_pair_t *pty, uint8_t c) {
    if (!(pty->term.c_lflag & TTY_LFLAG_ECHO)) return true;
    size_t n = pty->m2s_count - pty->m2s_ready;
    pty_cursor_t preview = pty->cursor;
    size_t length = pty_echo(pty, c, false, &preview);
    length += pty_echo(pty, '\n', true, &preview);
    for (size_t i = n; i; --i) {
        size_t slot = pty_back(pty->m2s_head, i);
        if (pty->m2s_kind[slot] != PTY_MARK)
            length += pty_echo(pty, pty->m2s_buf[slot], false, &preview);
    }
    if (!pty_echo_fits(pty, length)) return false;
    pty_echo(pty, c, false, NULL);
    pty_echo(pty, '\n', true, NULL);
    for (size_t i = n; i; --i) {
        size_t slot = pty_back(pty->m2s_head, i);
        if (pty->m2s_kind[slot] != PTY_MARK) pty_echo_data(pty, slot);
    }
    return true;
}

/* Pair locked. A failed reservation must also preserve a pending VLNEXT. */
static bool pty_input(pty_pair_t *pty, uint8_t c) {
    unsigned flags = pty->term.c_lflag;
    bool canon = flags & TTY_LFLAG_ICANON;
    bool special = canon && !pty->literal_next;
    bool ext = special && (flags & TTY_LFLAG_IEXTEN);
    bool echo = flags & TTY_LFLAG_ECHO;
    if (special && pty_cc(pty, TTY_VERASE, c)) return pty_erase(pty, c, false, false);
    if (special && pty_cc(pty, TTY_VKILL, c)) return pty_erase(pty, c, false, true);
    if (ext && pty_cc(pty, TTY_VWERASE, c)) return pty_erase(pty, c, true, false);
    if (ext && pty_cc(pty, TTY_VREPRINT, c)) return pty_reprint(pty, c);
    if (ext && pty_cc(pty, TTY_VLNEXT, c)) {
        /* With XOFF active the next byte cannot resume output, even if it
         * is VSTART. Leave room for its longest possible echo. */
        size_t reserve = echo && pty->stopped ? pty_output_reserve(pty, true) : 0;
        if (echo && (flags & TTY_LFLAG_ECHOCTL)) reserve += 2;
        if (!pty_echo_fits(pty, reserve)) return false;
        if (echo && (flags & TTY_LFLAG_ECHOCTL)) {
            pty_output_byte(pty, '^');
            pty_output_byte(pty, '\b');
        }
        pty->literal_next = true;
        return true;
    }
    bool eof = special && pty_cc(pty, TTY_VEOF, c);
    bool newline = special && c == '\n';
    bool eol = newline || (special && pty_cc(pty, TTY_VEOL, c)) ||
               (ext && pty_cc(pty, TTY_VEOL2, c));
    if (eof && pty->m2s_count > pty->m2s_ready) {
        pty->m2s_kind[pty_back(pty->m2s_head, 1)] = PTY_EOL;
    } else {
        /* Reserve the complete encoding before changing echo or edit state.
         * EOF is a queue token, never an input byte. */
        size_t slots = !eof && c == 0xff ? pty_input_reserve(pty) : 1;
        if (PTY_BUFFER_SIZE - pty->m2s_count < slots) return false;
        size_t slot = pty->m2s_head;
        bool show = !eof && (echo || (newline && (flags & TTY_LFLAG_ECHONL)));
        bool echo_nl = newline || (!canon && c == '\n');
        pty_cursor_t preview = pty->cursor;
        if (show) {
            size_t replay = canon && !eol ? pty_resume_echo(pty, c) : 0;
            size_t length = pty_echo(pty, c, echo_nl, &preview);
            if (replay) length += pty_clear_echo(pty, replay, false) + replay;
            if (!pty_echo_fits(pty, length)) return false;
            if (replay) {
                pty_clear_echo(pty, replay, true);
                for (size_t i = replay; i; --i) pty_echo_data(pty, pty_back(slot, i));
            }
        }
        pty->m2s_buf[slot] = c;
        if (show) {
            if (echo_nl) pty_echo(pty, c, true, NULL);
            else pty_echo_data(pty, slot);
        } else pty->echo_width[slot] = PTY_HIDDEN;
        pty->m2s_kind[slot] = PTY_DATA;
        if (canon && !eof && !eol) pty_edit_byte(pty, slot);
        if (slots == 2) {
            /* The second byte belongs to the same editable character. */
            slot = (slot + 1) % PTY_BUFFER_SIZE;
            pty->m2s_buf[slot] = c;
            pty->m2s_kind[slot] = PTY_MARK;
            pty->echo_width[slot] = PTY_HIDDEN;
        }
        if (eof || eol) pty->m2s_kind[slot] = eof ? PTY_EOF : PTY_EOL;
        pty->m2s_head = (slot + 1) % PTY_BUFFER_SIZE;
        pty->m2s_count += slots;
    }
    pty->literal_next = false;
    pty_publish_input(pty, !canon || eof || eol);
    return true;
}

static ssize_t pty_master_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    (void)offset;
    pty_pair_t *pty = (pty_pair_t *)node->device_data;
    if (!pty || !buffer || size == 0)
        return 0;

    char input[128];
    size_t written = 0;
    bool nonblock = pty_nonblock(node);
    int error = 0;

    while (written < size) {
        if (!(written % sizeof(input))) {
            size_t n = size - written;
            if (n > sizeof(input)) n = sizeof(input);
            if (!pty_get_user(input, (const char *)buffer + written, n)) {
                if (!written) return -14;
                break;
            }
        }
        uint8_t c = input[written++ % sizeof(input)];
        spinlock_acquire(&pty->lock);
        if (pty->slave_hung_up) {
            --written;
            error = -5;
            spinlock_release(&pty->lock);
            break;
        }

        /* VLNEXT quotes control processing, not input byte normalization. */
        if (pty->term.c_iflag & TTY_IFLAG_ISTRIP) c &= 0x7f;
        if ((pty->term.c_iflag & TTY_IFLAG_IUCLC) && (pty->term.c_lflag & TTY_LFLAG_IEXTEN) &&
            c >= 'A' && c <= 'Z') c += 'a' - 'A';
        bool quoted = pty->literal_next;
        if (!quoted && (pty->term.c_iflag & TTY_IFLAG_IXON)) {
            bool stop = pty_cc(pty, TTY_VSTOP, c);
            bool start = pty_cc(pty, TTY_VSTART, c);
            if (!pty->manual_stop && (stop || start || (pty->term.c_iflag & TTY_IFLAG_IXANY))) {
                if (pty->stopped != stop) {
                    pty->stopped = stop;
                    pty_output_changed(pty);
                }
            }
            if (stop || start) {
                spinlock_release(&pty->lock);
                continue;
            }
        }

        /* Signal handling if ISIG is enabled: route strictly to foreground process group */
        if (!quoted && c && (pty->term.c_lflag & TTY_LFLAG_ISIG)) {
            int sig = 0;
            if (pty_cc(pty, TTY_VINTR, c)) {
                sig = SIGINT;
            } else if (pty_cc(pty, TTY_VQUIT, c)) {
                sig = SIGQUIT;
            } else if (pty_cc(pty, TTY_VSUSP, c)) {
                sig = SIGTSTP;
            }

            if (sig != 0) {
                if (!(pty->term.c_lflag & TTY_LFLAG_NOFLSH)) pty_flush_locked(pty, TCIOFLUSH);
                if (pty->term.c_lflag & TTY_LFLAG_ECHO) {
                    pty_cursor_t preview = pty->cursor;
                    if (!pty_echo_fits(pty, pty_echo(pty, c, false, &preview))) goto blocked;
                    pty_echo(pty, c, false, NULL);
                }
                process_signal_ctty(&pty->session, sig);
                spinlock_release(&pty->lock);
                continue;
            }
        }

        /* Input processing (c_iflag) */
        if (!quoted && c == '\r') {
            if (pty->term.c_iflag & TTY_IFLAG_IGNCR) {
                spinlock_release(&pty->lock);
                continue;
            }
            if (pty->term.c_iflag & TTY_IFLAG_ICRNL) {
                c = '\n';
            }
        } else if (!quoted && c == '\n') {
            if (pty->term.c_iflag & TTY_IFLAG_INLCR) {
                c = '\r';
            }
        }

        if (!pty_input(pty, c)) {
blocked:
            written--;
            if (!written) error = pty_wait_locked(pty, &pty->m2s_wq, nonblock);
            spinlock_release(&pty->lock);
            if (written || error) break;
            continue;
        }
        spinlock_release(&pty->lock);
    }

    if (written > 0) {
        wait_queue_wake_all(&pty->m2s_wq);
        spinlock_acquire(&pty->lock);
        if (pty->m2s_ready) pty_notify_slaves_locked(pty, PTY_READ_EVENTS);
        if (pty_output_ready(pty)) {
            wait_queue_wake_all(&pty->s2m_wq);
            vfs_poll_notify(node, PTY_READ_EVENTS);
            pty_recheck_writers(pty);
        }
        spinlock_release(&pty->lock);
        vfs_poll_notify(node, PTY_WRITE_EVENTS);
    }

    return written ? (ssize_t)written : error;
}

static int pty_background_io(pty_pair_t *pty, int sig);

/* Unlike ordinary writes, changing the controlling terminal is subject to
 * SIGTTOU regardless of TOSTOP. Recheck ownership after every sleep. */
static int pty_control_locked(pty_pair_t *pty) {
    while (pty->allocated && !pty->slave_hung_up) {
        int rc = pty_background_io(pty, SIGTTOU);
        if (rc <= 0) return rc;
    }
    return -5;
}

static int pty_termios_ioctl(pty_pair_t *pty, uint64_t request, uintptr_t arg) {
    termios_t settings;
    bool setting = request == TCSETS || request == TCSETSW || request == TCSETSF;
    if (setting && !copy_from_user(&settings, arg, sizeof(settings))) return -14;
    if ((request == TCFLSH && arg > TCIOFLUSH) || (request == TCXONC && arg > TCION) ||
        (request == TCSBRK && arg > 0x7fffffff)) return -22;

    spinlock_acquire(&pty->lock);
    int rc;
    for (;;) {
        rc = pty_control_locked(pty);
        if (rc) break;
        if (request == TCFLSH) {
            pty_flush_locked(pty, arg);
            break;
        }
        if (request == TCXONC) {
            if (arg == TCOOFF || arg == TCOON) {
                pty->manual_stop = pty->stopped = arg == TCOOFF;
            } else {
                uint8_t c = pty->term.c_cc[arg == TCIOFF ? TTY_VSTOP : TTY_VSTART];
                if (!c) break;
                if (pty->flow_count == sizeof(pty->flow)) {
                    rc = pty_wait_locked(pty, &pty->s2m_wq, false);
                    if (rc) break;
                    continue;
                }
                pty->flow[pty->flow_count++] = c;
            }
            pty_output_changed(pty);
            break;
        }
        /* A PTY has no physical break line. Both forms of TCSBRK wait
         * for delivery to the master, just like TCSETSW and TCSETSF. */
        if (request != TCSETS && (pty->s2m_count || pty->flow_count)) {
            rc = pty_wait_locked(pty, &pty->s2m_wq, false);
            if (rc) break;
            continue;
        }
        if (setting) pty_apply_locked(pty, settings, request == TCSETSF);
        break;
    }
    spinlock_release(&pty->lock);
    return rc;
}

static int pty_terminal_ioctl(pty_pair_t *pty, bool master, uint64_t request, uintptr_t arg) {
    if (!arg) return -14;
    struct winsize ws;
    pid_t group;
    if (request == TIOCSWINSZ && !copy_from_user(&ws, arg, sizeof(ws))) return -14;
    if (request == TIOCSPGRP && !copy_from_user(&group, arg, sizeof(group))) return -14;

    spinlock_acquire(&pty->lock);
    if (!pty->allocated) {
        spinlock_release(&pty->lock);
        return -5;
    }
    int result = 0;
    switch (request) {
    case TIOCGWINSZ:
        ws = pty->ws;
        break;
    case TIOCSWINSZ:
        if (pty->ws.ws_row != ws.ws_row || pty->ws.ws_col != ws.ws_col ||
            pty->ws.ws_xpixel != ws.ws_xpixel || pty->ws.ws_ypixel != ws.ws_ypixel) {
            pty->ws = ws;
            /* Serialize publication and SIGWINCH with TIOCSPGRP. Like
             * process_ctty_set_pgrp below, take the process lock second. */
            process_signal_ctty(&pty->session, SIGWINCH);
        }
        break;
    case TIOCGPGRP:
    case TIOCGSID:
        result = process_ctty_query(&pty->session, master, request == TIOCGSID, &group);
        break;
    case TIOCSPGRP:
        result = master ? -25 : pty_control_locked(pty);
        if (!result) result = process_ctty_set_pgrp(&pty->session, group);
        break;
    }
    spinlock_release(&pty->lock);
    if (result) return result;
    if (request == TIOCGWINSZ && !copy_to_user(arg, &ws, sizeof(ws))) return -14;
    if ((request == TIOCGPGRP || request == TIOCGSID) && !copy_to_user(arg, &group, sizeof(group))) return -14;
    return result;
}

static int pty_common_ioctl(pty_pair_t *pty, bool master, uint64_t request, uintptr_t arg) {
    switch (request) {
    case TIOCGPTN:
        return copy_to_user(arg, &pty->index, sizeof(int)) ? 0 : -14;
    case TIOCGWINSZ:
    case TIOCSWINSZ:
    case TIOCGPGRP:
    case TIOCSPGRP:
    case TIOCGSID:
        return pty_terminal_ioctl(pty, master, request, arg);
    case TCGETS:
        return pty_get_termios(pty, arg);
    case TCSETS: case TCSETSW: case TCSETSF:
    case TCSBRK: case TCXONC: case TCFLSH:
        return pty_termios_ioctl(pty, request, arg);
    default:
        return -25; /* ENOTTY */
    }
}

static int pty_master_ioctl(vfs_node_t *node, uint64_t request, uintptr_t arg) {
    pty_pair_t *pty = node->device_data;
    if (!pty) return -5;
    if (request != TIOCSPTLCK) return pty_common_ioctl(pty, true, request, arg);
    int lck;
    if (!copy_from_user(&lck, arg, sizeof(lck))) return -14;
    spinlock_acquire(&pty->lock);
    pty->locked = lck != 0;
    spinlock_release(&pty->lock);
    return 0;
}

/* =========================================================================
 * Slave Node Operations
 * ========================================================================= */

/* Signal under pair -> process lock, then drop both before parking. */
static int pty_background_io(pty_pair_t *pty, int sig) {
    int rc = process_ctty_background(&pty->session, sig);
    if (rc <= 0) return rc;
    spinlock_release(&pty->lock);
    process_t *p = sched_get_current_process();
    if (p->status == PROCESS_STOPPED) sched_yield();
    spinlock_acquire(&pty->lock);
    return p->closing ? -4 : 1;
}

/* Copy a ready prefix, committing each contiguous span only after usercopy.
 * Canonical EOF is a zero-length record, never a literal control byte. */
static int pty_drain_locked(pty_pair_t *pty, char *dst, size_t size, size_t *done) {
    while (*done < size && pty->m2s_ready) {
        size_t tail = pty->m2s_tail;
        size_t n = PTY_BUFFER_SIZE - tail;
        if (n > pty->m2s_ready) n = pty->m2s_ready;
        if (n > size - *done) n = size - *done;
        bool eof = pty->m2s_kind[tail] == PTY_EOF;
        if (eof) {
            n = 1;
        } else {
            if (pty->term.c_lflag & TTY_LFLAG_ICANON) {
                for (size_t i = 0; i < n; ++i) {
                    if (pty->m2s_kind[tail + i] == PTY_EOL) {
                        n = i + 1;
                        break;
                    }
                }
            }
            if (!pty_put_user(dst + *done, pty->m2s_buf + tail, n)) return -14;
            *done += n;
        }
        pty->m2s_tail = (tail + n) % PTY_BUFFER_SIZE;
        pty->m2s_count -= n;
        pty->m2s_ready -= n;
        if (pty->m2s_kind[tail + n - 1] == PTY_EOL || eof) break;
    }
    return 0;
}

static ssize_t pty_read_input(vfs_node_t *node, void *buffer, size_t size, bool nonblock) {
    pty_pair_t *pty = node ? node->device_data : NULL;
    if (!pty || !size) return 0;
    if (!buffer) return -14;
    size_t done = 0;
    uint64_t deadline = 0, epoch = 0;
    for (;;) {
        spinlock_acquire(&pty->lock);
        if (epoch != pty->read_epoch) {
            if (done) break; /* Do not mix records across mode changes. */
            epoch = pty->read_epoch;
            deadline = 0;
        }
        int bg = pty->allocated ? pty_background_io(pty, SIGTTIN) : 0;
        if (bg) {
            spinlock_release(&pty->lock);
            if (done) return (ssize_t)done;
            if (bg < 0) return bg;
            continue;
        }
        bool canon = pty->term.c_lflag & TTY_LFLAG_ICANON;
        size_t minimum = canon ? 1 : pty->term.c_cc[TTY_VMIN];
        if (minimum > size) minimum = size;
        unsigned time = canon ? 0 : pty->term.c_cc[TTY_VTIME];
        if (pty->m2s_ready) {
            size_t before = pty->m2s_ready;
            int error = pty_drain_locked(pty, buffer, size, &done);
            if (before != pty->m2s_ready) {
                vfs_poll_notify(pty->master_node, PTY_WRITE_EVENTS);
                wait_queue_wake_all(&pty->m2s_wq);
            }
            if (error) {
                spinlock_release(&pty->lock);
                return done ? (ssize_t)done : error;
            }
            if (canon || nonblock || done >= minimum) break;
            deadline = 0; /* Only new bytes renew the inter-byte timer. */
        }
        if (!pty->allocated || (!minimum && !time)) break;
        if (nonblock) {
            spinlock_release(&pty->lock);
            return -11; /* EAGAIN */
        }
        if (pty_interrupted()) {
            spinlock_release(&pty->lock);
            return done ? (ssize_t)done : -4; /* EINTR */
        }
        uint64_t wait_ms = 0;
        if (time && (!minimum || done)) {
            uint64_t now = rtc_get_monotonic_ns();
            if (!deadline) deadline = now + time * 100000000ULL;
            if (now >= deadline) break;
            wait_ms = (deadline - now + 999999) / 1000000;
        }
        /* Enqueue before unlocking so input, TCSETS and hangup cannot race
         * the transition to sleep. The scheduler rechecks pending signals. */
        wait_node_t wn;
        wait_queue_prepare(&pty->m2s_wq, &wn, NULL);
        spinlock_release(&pty->lock);
        wait_queue_commit_timeout(&pty->m2s_wq, &wn, wait_ms, deadline != 0);
    }
    spinlock_release(&pty->lock);
    return (ssize_t)done;
}

static ssize_t pty_slave_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    (void)offset;
    return pty_read_input(node, buffer, size, false);
}

static ssize_t pty_file_read(file_descriptor_t *file, void *buffer, size_t size) {
    if (file->node->ops == &g_pty_master_ops)
        return pty_read_output(file->node, size, buffer, file->flags & PTY_NONBLOCK);
    return pty_read_input(file->node, buffer, size, file->flags & PTY_NONBLOCK);
}

static ssize_t pty_slave_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    (void)offset;
    if (!node || !buffer || size == 0)
        return 0;

    pty_pair_t *pty = (pty_pair_t *)node->device_data;
    if (!pty) return -5;
    bool nonblock = pty_nonblock(node);
    char data[256];
    size_t written = 0;
    size_t end = 0;

    while (written < size) {
        if (written == end) {
            size_t n = size - written;
            if (n > sizeof(data)) n = sizeof(data);
            if (!pty_get_user(data, (const char *)buffer + written, n))
                return written ? (ssize_t)written : -14;
            end += n;
        }
        spinlock_acquire(&pty->lock);
        if (!pty->allocated) {
            spinlock_release(&pty->lock);
            return written > 0 ? (ssize_t)written : -5; /* -EIO */
        }

        int bg = (pty->term.c_lflag & TTY_LFLAG_TOSTOP) ? pty_background_io(pty, SIGTTOU) : 0;
        if (bg) {
            spinlock_release(&pty->lock);
            if (bg < 0) return written ? (ssize_t)written : bg;
            continue;
        }
        size_t before = pty->s2m_count;
        while (!pty->stopped && written < end) {
            uint8_t bytes[8];
            size_t n = pty_transform(pty, pty->cursor.column, data[written % sizeof(data)], false, bytes);
            if (n && pty->s2m_count + n > PTY_BUFFER_SIZE) break;
            for (size_t i = 0; i < n; ++i) pty_output_byte(pty, bytes[i]);
            ++written;
        }
        if (pty->s2m_count != before) {
            vfs_poll_notify(pty->master_node, PTY_READ_EVENTS);
            wait_queue_wake_all(&pty->s2m_wq);
            pty_recheck_writers(pty);
        }
        int rc = written < end ? pty_wait_locked(pty, &pty->s2m_wq, nonblock) : 0;
        spinlock_release(&pty->lock);
        if (rc) return written ? (ssize_t)written : rc;
    }

    return (ssize_t)written;
}

int pty_acquire(vfs_node_t *node, bool steal) {
    pty_pair_t *pty = node->device_data;
    spinlock_acquire(&pty->lock);
    int rc = pty->allocated ? process_ctty_acquire(&pty->session, steal) : -5;
    spinlock_release(&pty->lock);
    return rc;
}

static int pty_slave_ioctl(vfs_node_t *node, uint64_t request, uintptr_t arg) {
    if (!node)
        return -22;
    pty_pair_t *pty = (pty_pair_t *)node->device_data;
    if (!pty || !pty->allocated)
        return -5; /* -EIO */

    switch (request) {
    case TIOCSCTTY:
        return pty_acquire(node, arg == 1);
    case TIOCNOTTY: {
        spinlock_acquire(&pty->lock);
        int result = pty->allocated ? process_ctty_detach(&pty->session, false) : -5;
        spinlock_release(&pty->lock);
        return result;
    }
    default:
        return pty_common_ioctl(pty, false, request, arg);
    }
}

/* Devfs owns one reference shared by both aliases. A lookup pins the
 * template, not the pair: open still has to validate the generation. */
typedef struct {
    vfs_node_t node;
    uint32_t refs;
} pts_device_t;

static int pts_retain(vfs_node_t *node) {
    pts_device_t *device = (pts_device_t *)node;
    __atomic_add_fetch(&device->refs, 1, __ATOMIC_RELAXED);
    return 0;
}

static int pts_release(vfs_node_t *node) {
    pts_device_t *device = (pts_device_t *)node;
    if (!__atomic_sub_fetch(&device->refs, 1, __ATOMIC_ACQ_REL)) kfree(device);
    return 0;
}

static int pty_slave_open(vfs_node_t *node, uint32_t flags) {
    (void)flags;
    pty_pair_t *pty = node ? (pty_pair_t *)node->device_data : NULL;
    if (!pty) return -19; /* -ENODEV */
    pty_open_t *entry = kmalloc(sizeof(*entry));
    if (!entry) return -12;
    spinlock_acquire(&g_pty_global_lock);
    spinlock_acquire(&pty->lock);
    if (!pty->allocated || pty->locked || node->inode != pty->slave_node->inode) {
        spinlock_release(&pty->lock);
        spinlock_release(&g_pty_global_lock);
        kfree(entry);
        return -5;
    }
    node->ops = &g_pty_slave_ops;
    entry->node = node;
    entry->next = pty->slaves;
    pty->slaves = entry;
    pty->slave_hung_up = false;
    vfs_poll_notify(pty->master_node, PTY_WRITE_EVENTS);
    spinlock_release(&pty->lock);
    spinlock_release(&g_pty_global_lock);
    return 0;
}

static int pty_slave_close(vfs_node_t *node) {
    pty_pair_t *pty = node ? (pty_pair_t *)node->device_data : NULL;
    if (!pty) return 0;
    spinlock_acquire(&g_pty_global_lock);
    spinlock_acquire(&pty->lock);
    pty_open_t **link = &pty->slaves;
    while (*link && (*link)->node != node) link = &(*link)->next;
    pty_open_t *entry = *link;
    if (entry) *link = entry->next;
    if (!pty->slaves) {
        pty->literal_next = false;
        pty->slave_hung_up = true;
        pty->manual_stop = pty->stopped = false;
        wait_queue_wake_all(&pty->m2s_wq);
        wait_queue_wake_all(&pty->s2m_wq);
        if (pty->master_node) vfs_poll_notify(pty->master_node, POLLHUP | PTY_READ_EVENTS);
        if (!pty->slave_node) g_reserved[pty->index] = false;
    }
    spinlock_release(&pty->lock);
    spinlock_release(&g_pty_global_lock);
    kfree(entry);
    kfree(node);
    return 0;
}

/* =========================================================================
 * /dev/ptmx Multiplexer
 * ========================================================================= */

static int ptmx_open(vfs_node_t *node, uint32_t flags) {
    (void)flags;
    spinlock_acquire(&g_pty_global_lock);

    int idx = -1;
    for (int i = 0; i < MAX_PTS; i++) {
        if (!g_reserved[i]) {
            idx = i;
            break;
        }
    }

    if (idx < 0) {
        spinlock_release(&g_pty_global_lock);
        return -24; /* -EMFILE */
    }

    pts_device_t *device = kzalloc(sizeof(*device));
    if (!device) {
        spinlock_release(&g_pty_global_lock);
        return -12;
    }
    device->refs = 1;
    vfs_node_t *slave = &device->node;
    char *output = kmalloc(PTY_OUTPUT_SIZE);
    if (!output) {
        kfree(slave);
        spinlock_release(&g_pty_global_lock);
        return -12;
    }
    g_reserved[idx] = true;
    pty_pair_t *pty = &g_ptys[idx];
    memset(pty, 0, sizeof(pty_pair_t));
    pty->s2m_buf = output;
    pty->index = idx;
    pty->allocated = true;
    pty->locked = true;
    pty->ws.ws_col = 80;
    pty->ws.ws_row = 24;
    pty->lock = SPINLOCK_INIT;
    wait_queue_init(&pty->m2s_wq);
    wait_queue_init(&pty->s2m_wq);

    /* Setup standard default POSIX termios flags */
    pty->term.c_iflag = TTY_IFLAG_ICRNL | TTY_IFLAG_IXON | TTY_IFLAG_IUTF8;
    pty->term.c_oflag = TTY_OFLAG_OPOST | TTY_OFLAG_ONLCR;
    pty->term.c_cflag = TTY_CFLAG_CS8 | TTY_CFLAG_CREAD;
    pty->term.c_lflag = TTY_LFLAG_ISIG | TTY_LFLAG_ICANON | TTY_LFLAG_IEXTEN |
                        TTY_LFLAG_ECHO | TTY_LFLAG_ECHOE | TTY_LFLAG_ECHOK |
                        TTY_LFLAG_ECHOCTL | TTY_LFLAG_ECHOKE;
    pty->term.c_cc[TTY_VINTR] = 0x03;
    pty->term.c_cc[TTY_VQUIT] = 0x1C;
    pty->term.c_cc[TTY_VERASE] = 0x7F;
    pty->term.c_cc[TTY_VKILL] = 0x15;
    pty->term.c_cc[TTY_VEOF] = 0x04;
    pty->term.c_cc[TTY_VSUSP] = 0x1A;
    pty->term.c_cc[TTY_VTIME] = 0;
    pty->term.c_cc[TTY_VMIN] = 1;
    pty->term.c_cc[TTY_VSTART] = 0x11;
    pty->term.c_cc[TTY_VSTOP] = 0x13;
    pty->term.c_cc[TTY_VWERASE] = 0x17;
    pty->term.c_cc[TTY_VLNEXT] = 0x16;
    pty->term.c_cc[TTY_VREPRINT] = 0x12;

    /* Setup dedicated master node for this open handle */
    ksnprintf(node->name, sizeof(node->name), "ptmx_%d", idx);
    node->flags = VFS_TYPE_CHARDEVICE;
    node->permissions = 0666;
    node->ops = &g_pty_master_ops;
    node->device_data = pty;
    pty->master_node = node;

    /* Create slave device in /dev/pts/N and /dev/ptsN */
    char slave_name[32];
    ksnprintf(slave_name, sizeof(slave_name), "pts%d", idx);
    static uint32_t generation;
    slave->inode = ++generation; /* Reject stale /dev/tty clones after reuse. */
    slave->flags = VFS_TYPE_CHARDEVICE;
    slave->permissions = 0666;
    slave->ops = &g_pts_device_ops;
    slave->rdev = (136u << 8) | idx;
    slave->device_data = pty;
    pty->slave_node = slave;
    pty->session.node = slave;
    pty->session.input = &pty->m2s_wq;
    pty->session.output = &pty->s2m_wq;

    char slave_dir_name[32];
    ksnprintf(slave_dir_name, sizeof(slave_dir_name), "pts/%d", idx);
    int rc = devfs_register_device(slave_name, slave);
    if (rc || devfs_register_device_path(slave_dir_name, slave)) {
        if (rc) pts_release(slave);
        else devfs_unregister_device(slave_name);
        pty->allocated = g_reserved[idx] = false;
        kfree(output);
        spinlock_release(&g_pty_global_lock);
        return -28;
    }
    ksnprintf(slave->name, sizeof(slave->name), "pts%d", idx);

    spinlock_release(&g_pty_global_lock);
    return 0;
}

static int pty_master_close(vfs_node_t *node) {
    pty_pair_t *pty = node ? (pty_pair_t *)node->device_data : NULL;
    if (pty) {
        int idx = pty->index;
        spinlock_acquire(&pty->lock);
        pty->allocated = false;
        char *output = pty->s2m_buf;
        pty->s2m_buf = NULL;
        vfs_node_t *slave = pty->slave_node;
        process_ctty_detach(&pty->session, true);
        pty->m2s_ready = pty->m2s_count;
        pty_notify_slaves_locked(pty, POLLHUP | PTY_READ_EVENTS);
        pty->master_node = NULL;
        spinlock_release(&pty->lock);
        kfree(output);
        wait_queue_wake_all(&pty->m2s_wq);
        wait_queue_wake_all(&pty->s2m_wq);
        vfs_poll_wake(slave);

        /* Unregister and clean up slave devices in DevFS */
        char slave_dir_name[32];
        ksnprintf(slave_dir_name, sizeof(slave_dir_name), "pts/%d", idx);
        devfs_unregister_device_path(slave_dir_name);

        char slave_name[32];
        ksnprintf(slave_name, sizeof(slave_name), "pts%d", idx);
        devfs_unregister_device(slave_name);

        /* A blocked file_read still owns its clone. Never reset its wait
         * queue or expose input from another terminal while it unwinds. */
        spinlock_acquire(&g_pty_global_lock);
        spinlock_acquire(&pty->lock);
        pty->slave_node = NULL;
        pty->session.node = NULL;
        if (!pty->slaves) g_reserved[idx] = false;
        spinlock_release(&pty->lock);
        spinlock_release(&g_pty_global_lock);
    }
    kfree(node);
    return 0;
}

static short pty_poll(file_descriptor_t *file, short events);

static int pty_file_ioctl(file_descriptor_t *file, uint64_t request, void *arg) {
    if (request == 0x541B) { /* FIONREAD: exclude canonical EOF markers and unfinished lines. */
        pty_pair_t *pty = file->node->device_data;
        if (!pty) return -5;
        spinlock_acquire(&pty->lock);
        int count;
        if (file->node == pty->master_node) {
            count = pty->flow_count + (pty->stopped ? 0 : pty->s2m_count);
        } else {
            count = pty->m2s_ready;
            if (pty->term.c_lflag & TTY_LFLAG_ICANON) {
                for (size_t i = 0; i < pty->m2s_ready; ++i)
                    if (pty->m2s_kind[(pty->m2s_tail + i) % PTY_BUFFER_SIZE] == PTY_EOF) --count;
            }
        }
        spinlock_release(&pty->lock);
        return copy_to_user((uintptr_t)arg, &count, sizeof(count)) ? 0 : -14;
    }
    if (request != 0x5421) return file->node->ops->ioctl(file->node, request, (uintptr_t)arg);
    int enabled;
    if (!copy_from_user(&enabled, (uintptr_t)arg, sizeof(enabled))) return -14;
    if (enabled) file->flags |= PTY_NONBLOCK;
    else file->flags &= ~PTY_NONBLOCK;
    return 0;
}

static vfs_ops_t g_ptmx_ops = {.open = ptmx_open};

static vfs_ops_t g_pts_device_ops = {
    .open = pty_slave_open,
    .retain = pts_retain,
    .close = pts_release,
};

static vfs_ops_t g_pty_master_ops = {
    .read = pty_master_read,
    .file_read = pty_file_read,
    .write = pty_master_write,
    .ioctl = pty_master_ioctl,
    .file_ioctl = pty_file_ioctl,
    .poll = pty_poll,
    .close = pty_master_close,
};

static vfs_ops_t g_pty_slave_ops = {
    .open = pty_slave_open,
    .close = pty_slave_close,
    .read = pty_slave_read,
    .file_read = pty_file_read,
    .file_ioctl = pty_file_ioctl,
    .poll = pty_poll,
    .write = pty_slave_write,
    .ioctl = pty_slave_ioctl,
};

void pty_init(void) {
    memset(g_ptys, 0, sizeof(g_ptys));
    vfs_node_t *ptmx = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    ptmx->flags = VFS_TYPE_CHARDEVICE;
    ptmx->permissions = 0666;
    ptmx->ops = &g_ptmx_ops;
    devfs_register_device("ptmx", ptmx);
    klog_info("PTY: UNIX98 pseudo-terminal multiplexer /dev/ptmx registered");
}

static short pty_ready(vfs_node_t *node) {
    if (!node || !node->device_data) return POLLHUP;
    pty_pair_t *pty = node->device_data;
    short ready = 0;
    spinlock_acquire(&pty->lock);
    if (node == pty->master_node) {
        if (pty->slave_hung_up) ready |= POLLHUP | PTY_READ_EVENTS;
        if (pty_output_ready(pty)) ready |= PTY_READ_EVENTS;
        if (pty_master_writable(pty)) ready |= PTY_WRITE_EVENTS;
    } else {
        /* poll has no request length. Only an untimed minimum requires
         * more than one byte; an empty immediate read is not input. */
        size_t threshold = 1;
        if (!(pty->term.c_lflag & TTY_LFLAG_ICANON) && !pty->term.c_cc[TTY_VTIME] &&
            pty->term.c_cc[TTY_VMIN]) threshold = pty->term.c_cc[TTY_VMIN];
        if (!pty->allocated) ready |= POLLHUP | PTY_READ_EVENTS;
        if (pty->m2s_ready >= threshold) ready |= PTY_READ_EVENTS;
        if (pty_slave_writable(pty)) ready |= PTY_WRITE_EVENTS;
    }
    spinlock_release(&pty->lock);
    return ready;
}

static short pty_poll(file_descriptor_t *file, short events) {
    return pty_ready(file->node) & (events | POLLHUP);
}

bool pty_node_has_pollin(vfs_node_t *node) {
    return pty_ready(node) & POLLIN;
}

bool pty_node_has_pollout(vfs_node_t *node) {
    return pty_ready(node) & POLLOUT;
}

bool pty_node_is_hungup(vfs_node_t *node) {
    return pty_ready(node) & POLLHUP;
}

bool pty_is_slave_node(vfs_node_t *node) {
    return node && (node->ops == &g_pty_slave_ops || node->ops == &g_pts_device_ops);
}
