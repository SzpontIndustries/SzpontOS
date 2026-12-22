/*
 * SzpontOS - Linux-compatible eventfd(2) Kernel Subsystem
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <fs/eventfd.h>
#include <mm/heap.h>
#include <mm/usercopy.h>
#include <sched/sched.h>
#include <kernel/string.h>
#include <kernel/kprint.h>

static bool eventfd_nonblock(vfs_node_t *node) {
    process_t *proc = sched_get_current_process();
    if (proc) {
        for (int i = 0; i < MAX_FD; ++i)
            if (proc->fds[i] && proc->fds[i]->node == node)
                return (proc->fds[i]->flags & EFD_NONBLOCK) != 0;
    }
    return (((eventfd_ctx_t *)node->device_data)->flags & EFD_NONBLOCK) != 0;
}

static bool eventfd_interrupted(void) {
    process_t *proc = sched_get_current_process();
    thread_t *thread = sched_get_current_thread();
    return proc && thread && ((proc->pending_signals | thread->thread_pending) & ~thread->blocked_signals);
}

static ssize_t eventfd_vfs_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    (void)offset;
    if (!node || !node->device_data || !buffer) return -14;
    if (size < sizeof(uint64_t)) return -22;
    eventfd_ctx_t *ctx = node->device_data;
    bool nonblock = eventfd_nonblock(node);
    for (;;) {
        wait_node_t waiter;
        if (!nonblock) wait_queue_prepare(&ctx->wq_read, &waiter, NULL);
        uint64_t flags;
        spinlock_acquire_irqsave(&ctx->lock, &flags);
        if (ctx->val) {
            uint64_t value = ctx->flags & EFD_SEMAPHORE ? 1 : ctx->val;
            /* Do not consume a notification on EFAULT. This syscall-facing
             * device never accepts a caller-supplied kernel address. */
            bool copied = copy_to_user((uintptr_t)buffer, &value, sizeof(value));
            if (copied) {
                ctx->val -= value;
                vfs_poll_notify(node, POLLOUT | POLLWRNORM);
            }
            spinlock_release_irqrestore(&ctx->lock, flags);
            if (!nonblock) wait_queue_cancel(&ctx->wq_read, &waiter);
            if (!copied) return -14;
            wait_queue_wake_all(&ctx->wq_write);
            return sizeof(value);
        }
        spinlock_release_irqrestore(&ctx->lock, flags);
        if (nonblock) return -11;
        if (eventfd_interrupted()) {
            wait_queue_cancel(&ctx->wq_read, &waiter);
            return -4;
        }
        wait_queue_commit_timeout(&ctx->wq_read, &waiter, 0, false);
    }
}

static ssize_t eventfd_vfs_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    (void)offset;
    if (!node || !node->device_data || !buffer) return -14;
    if (size < sizeof(uint64_t)) return -22;
    uint64_t value;
    if (!copy_from_user(&value, (uintptr_t)buffer, sizeof(value))) return -14;
    if (value == UINT64_MAX) return -22;
    eventfd_ctx_t *ctx = node->device_data;
    bool nonblock = eventfd_nonblock(node);
    for (;;) {
        wait_node_t waiter;
        if (!nonblock) wait_queue_prepare(&ctx->wq_write, &waiter, NULL);
        uint64_t flags;
        spinlock_acquire_irqsave(&ctx->lock, &flags);
        if (value <= EVENTFD_VAL_MAX - ctx->val) {
            ctx->val += value;
            if (value) vfs_poll_notify(node, POLLIN | POLLRDNORM);
            spinlock_release_irqrestore(&ctx->lock, flags);
            if (!nonblock) wait_queue_cancel(&ctx->wq_write, &waiter);
            wait_queue_wake_all(&ctx->wq_read);
            return sizeof(value);
        }
        spinlock_release_irqrestore(&ctx->lock, flags);
        if (nonblock) return -11;
        if (eventfd_interrupted()) {
            wait_queue_cancel(&ctx->wq_write, &waiter);
            return -4;
        }
        wait_queue_commit_timeout(&ctx->wq_write, &waiter, 0, false);
    }
}

static short eventfd_vfs_poll(file_descriptor_t *file, short events) {
    eventfd_ctx_t *ctx = file->node->device_data;
    uint64_t flags;
    spinlock_acquire_irqsave(&ctx->lock, &flags);
    short ready = 0;
    if (ctx->val) ready |= events & (POLLIN | POLLRDNORM);
    if (ctx->val < EVENTFD_VAL_MAX) ready |= events & (POLLOUT | POLLWRNORM);
    spinlock_release_irqrestore(&ctx->lock, flags);
    return ready;
}

static int eventfd_vfs_close(vfs_node_t *node) {
    if (!node) return 0;
    eventfd_ctx_t *ctx = node->device_data;
    if (ctx) {
        wait_queue_wake_all(&ctx->wq_read);
        wait_queue_wake_all(&ctx->wq_write);
        vfs_poll_wake(node);
        kfree(ctx);
    }
    kfree(node);
    return 0;
}

static vfs_ops_t g_eventfd_ops = {
    .read = eventfd_vfs_read,
    .write = eventfd_vfs_write,
    .close = eventfd_vfs_close,
    .poll = eventfd_vfs_poll,
};

int64_t sys_eventfd2(unsigned int initval, int flags) {
    if (flags & ~(EFD_SEMAPHORE | EFD_CLOEXEC | EFD_NONBLOCK)) return -22;
    process_t *proc = sched_get_current_process();
    if (!proc) return -1;
    int fd;
    for (fd = 0; fd < MAX_FD && proc->fds[fd]; ++fd) {}
    if (fd == MAX_FD) return -24;
    eventfd_ctx_t *ctx = kzalloc(sizeof(*ctx));
    vfs_node_t *node = kzalloc(sizeof(*node));
    file_descriptor_t *file = kzalloc(sizeof(*file));
    if (!ctx || !node || !file) {
        kfree(ctx);
        kfree(node);
        kfree(file);
        return -12;
    }
    spinlock_init(&ctx->lock);
    ctx->val = initval;
    ctx->flags = flags;
    wait_queue_init(&ctx->wq_read);
    wait_queue_init(&ctx->wq_write);
    ksnprintf(node->name, sizeof(node->name), "eventfd:[%d]", fd);
    node->flags = VFS_TYPE_CHARDEVICE;
    node->ops = &g_eventfd_ops;
    node->device_data = ctx;
    file->node = node;
    file->flags = O_RDWR | (flags & EFD_NONBLOCK);
    file->refcount = 1;
    proc->fd_cloexec[fd] = (flags & EFD_CLOEXEC) != 0;
    proc->fds[fd] = file;
    return fd;
}
