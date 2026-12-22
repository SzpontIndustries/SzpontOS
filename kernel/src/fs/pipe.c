/* SzpontOS - Serialized pipe I/O and source-specific readiness notifications.
 * (C) Copyright by Szpont Industries. All rights reserved. */
#include <fs/pipe.h>
#include <fs/vfs.h>
#include <mm/usercopy.h>
#include <sched/sched.h>
#include <kernel/string.h>

static bool pipe_nonblock(vfs_node_t *node) {
    process_t *proc = sched_get_current_process();
    if (proc) {
        for (int i = 0; i < MAX_FD; ++i)
            if (proc->fds[i] && proc->fds[i]->node == node)
                return (proc->fds[i]->flags & 0x800) != 0;
    }
    return false;
}

static bool pipe_interrupted(void) {
    process_t *proc = sched_get_current_process();
    thread_t *thread = sched_get_current_thread();
    return proc && thread && ((proc->pending_signals | thread->thread_pending) & ~thread->blocked_signals);
}

static ssize_t pipe_read_op(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    (void)offset;
    if (!node || !node->device_data || !buffer) return -14;
    if (!size) return 0;
    pipe_chan_t *pipe = node->device_data;
    bool nonblock = pipe_nonblock(node);
    for (;;) {
        wait_node_t waiter;
        if (!nonblock) wait_queue_prepare(&pipe->read_wq, &waiter, NULL);
        uint64_t flags;
        spinlock_acquire_irqsave(&pipe->lock, &flags);
        if (pipe->count) {
            size_t count = MIN(size, pipe->count);
            size_t first = MIN(count, PIPE_BUF_SIZE - pipe->tail);
            bool copied = copy_to_user((uintptr_t)buffer, pipe->data + pipe->tail, first) &&
                          (first == count || copy_to_user((uintptr_t)buffer + first, pipe->data, count - first));
            if (copied) {
                pipe->tail = (pipe->tail + count) % PIPE_BUF_SIZE;
                pipe->count -= count;
                wait_queue_wake_all(&pipe->write_wq);
                vfs_poll_notify(pipe->wnode, POLLOUT | POLLWRNORM);
            }
            spinlock_release_irqrestore(&pipe->lock, flags);
            if (!nonblock) wait_queue_cancel(&pipe->read_wq, &waiter);
            return copied ? (ssize_t)count : -14;
        }
        bool eof = !pipe->writers;
        spinlock_release_irqrestore(&pipe->lock, flags);
        bool interrupted = pipe_interrupted();
        if (!nonblock && (eof || interrupted)) wait_queue_cancel(&pipe->read_wq, &waiter);
        if (eof) return 0;
        if (nonblock) return -11;
        if (interrupted) return -4;
        wait_queue_commit_timeout(&pipe->read_wq, &waiter, 0, false);
    }
}

static ssize_t pipe_write_op(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    (void)offset;
    if (!node || !node->device_data || !buffer) return -14;
    if (!size) return 0;
    pipe_chan_t *pipe = node->device_data;
    bool nonblock = pipe_nonblock(node);
    size_t done = 0;
    while (done < size) {
        wait_node_t waiter;
        if (!nonblock) wait_queue_prepare(&pipe->write_wq, &waiter, NULL);
        uint64_t flags;
        spinlock_acquire_irqsave(&pipe->lock, &flags);
        size_t space = PIPE_BUF_SIZE - pipe->count;
        if (!pipe->readers) {
            spinlock_release_irqrestore(&pipe->lock, flags);
            if (!nonblock) wait_queue_cancel(&pipe->write_wq, &waiter);
            return done ? (ssize_t)done : -32;
        }
        /* Writes <= PIPE_BUF are atomic, including their nonblocking failure. */
        if (space && (size > PIPE_BUF_SIZE || space >= size)) {
            size_t count = MIN(size - done, space);
            size_t first = MIN(count, PIPE_BUF_SIZE - pipe->head);
            bool copied = copy_from_user(pipe->data + pipe->head, (uintptr_t)buffer + done, first) &&
                          (first == count || copy_from_user(pipe->data, (uintptr_t)buffer + done + first, count - first));
            if (copied) {
                pipe->head = (pipe->head + count) % PIPE_BUF_SIZE;
                pipe->count += count;
                done += count;
                wait_queue_wake_all(&pipe->read_wq);
                vfs_poll_notify(pipe->rnode, POLLIN | POLLRDNORM);
            }
            spinlock_release_irqrestore(&pipe->lock, flags);
            if (!nonblock) wait_queue_cancel(&pipe->write_wq, &waiter);
            if (!copied) return done ? (ssize_t)done : -14;
            continue;
        }
        spinlock_release_irqrestore(&pipe->lock, flags);
        if (nonblock) return done ? (ssize_t)done : -11;
        if (pipe_interrupted()) {
            wait_queue_cancel(&pipe->write_wq, &waiter);
            return done ? (ssize_t)done : -4;
        }
        wait_queue_commit_timeout(&pipe->write_wq, &waiter, 0, false);
    }
    return done;
}

static short pipe_poll(file_descriptor_t *file, short events) {
    pipe_chan_t *pipe = file->node->device_data;
    uint64_t flags;
    spinlock_acquire_irqsave(&pipe->lock, &flags);
    short ready = 0;
    if ((file->flags & 3) != O_WRONLY) {
        if (pipe->count) ready |= events & (POLLIN | POLLRDNORM);
        if (!pipe->writers) ready |= POLLHUP;
    }
    if ((file->flags & 3) != O_RDONLY) {
        if (pipe->count < PIPE_BUF_SIZE) ready |= events & (POLLOUT | POLLWRNORM);
        if (!pipe->readers) ready |= POLLERR;
    }
    spinlock_release_irqrestore(&pipe->lock, flags);
    return ready;
}

vfs_ops_t g_pipe_read_ops = { .read = pipe_read_op, .poll = pipe_poll };
vfs_ops_t g_pipe_write_ops = { .write = pipe_write_op, .poll = pipe_poll };
vfs_ops_t g_fifo_ops = { .read = pipe_read_op, .write = pipe_write_op, .poll = pipe_poll };
