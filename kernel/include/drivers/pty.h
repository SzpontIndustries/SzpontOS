/*
 * SzpontOS - UNIX98 Pseudo-Terminal (PTY/PTS) Subsystem
 * Inspired by FreeBSD sys/kern/tty_pts.c
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#ifndef SZPONTOS_DRIVERS_PTY_H
#define SZPONTOS_DRIVERS_PTY_H

#include <fs/vfs.h>
#include <kernel/types.h>

#define MAX_PTS 256

/* POSIX / Linux PTY ioctls */
#ifndef TIOCGPTN
#define TIOCGPTN 0x80045430
#endif
#ifndef TIOCSPTLCK
#define TIOCSPTLCK 0x40045431
#endif
#ifndef TIOCGWINSZ
#define TIOCGWINSZ 0x5413
#endif
#ifndef TIOCSWINSZ
#define TIOCSWINSZ 0x5414
#endif

#ifndef _STRUCT_WINSIZE_DEFINED
#define _STRUCT_WINSIZE_DEFINED
struct winsize {
    unsigned short ws_row;
    unsigned short ws_col;
    unsigned short ws_xpixel;
    unsigned short ws_ypixel;
};
#endif

void pty_init(void);
bool pty_node_has_pollin(vfs_node_t *node);
bool pty_node_has_pollout(vfs_node_t *node);
bool pty_node_is_hungup(vfs_node_t *node);
bool pty_is_slave_node(vfs_node_t *node);
int pty_acquire(vfs_node_t *node, bool steal);

#endif /* SZPONTOS_DRIVERS_PTY_H */
