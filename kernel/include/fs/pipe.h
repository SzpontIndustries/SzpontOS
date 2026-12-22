/*
 * SzpontOS - Kernel Pipe Channel Definitions
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#ifndef _FS_PIPE_H
#define _FS_PIPE_H

#include <kernel/types.h>
#include <sched/waitqueue.h>

#define PIPE_BUF_SIZE 4096

struct vfs_node;

typedef struct pipe_chan {
    char data[PIPE_BUF_SIZE];
    size_t head;
    size_t tail;
    size_t count;
    int readers;
    int writers;
    wait_queue_t read_wq;
    wait_queue_t write_wq;
    struct vfs_node *rnode;
    struct vfs_node *wnode;
    spinlock_t lock;
} pipe_chan_t;

struct vfs_ops;
extern struct vfs_ops g_fifo_ops;
extern struct vfs_ops g_pipe_read_ops;
extern struct vfs_ops g_pipe_write_ops;

#endif /* _FS_PIPE_H */
