/* SzpontOS - Pinning open descriptions against concurrent descriptor close.
 * (C) Copyright by Szpont Industries. All rights reserved. */
#include <fs/vfs.h>
#include <sched/process.h>
#include <kernel/spinlock.h>

static spinlock_t g_fd_lock = SPINLOCK_INIT;

/* Transfer a reference only if the candidate slot is still free. */
bool fd_install_at(process_t *proc, int fd, file_descriptor_t *file, bool cloexec) {
    if (!proc || !file || fd < 0 || fd >= MAX_FD) return false;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_fd_lock, &flags);
    bool available = !proc->closing && !proc->fds[fd];
    if (available) {
        proc->fd_cloexec[fd] = cloexec;
        __atomic_store_n(&proc->fds[fd], file, __ATOMIC_RELEASE);
    }
    spinlock_release_irqrestore(&g_fd_lock, flags);
    return available;
}

bool fd_try_retain(file_descriptor_t *file) {
    if (!file) return false;
    uint32_t refs = __atomic_load_n(&file->refcount, __ATOMIC_RELAXED);
    while (refs && refs != UINT32_MAX) {
        if (__atomic_compare_exchange_n(&file->refcount, &refs, refs + 1, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return true;
    }
    return false;
}

file_descriptor_t *fd_get(process_t *proc, int fd) {
    if (!proc || fd < 0 || fd >= MAX_FD) return NULL;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_fd_lock, &flags);
    file_descriptor_t *file = proc->fds[fd];
    if (!fd_try_retain(file)) file = NULL;
    spinlock_release_irqrestore(&g_fd_lock, flags);
    return file;
}

/* Compare an unowned node identity without dereferencing it. */
file_descriptor_t *fd_get_by_node(process_t *proc, const vfs_node_t *node) {
    if (!proc || !node) return NULL;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_fd_lock, &flags);
    file_descriptor_t *result = NULL;
    for (int i = 0; i < MAX_FD; ++i) {
        file_descriptor_t *file = proc->fds[i];
        if (file && file->node == node && fd_try_retain(file)) {
            result = file;
            break;
        }
    }
    spinlock_release_irqrestore(&g_fd_lock, flags);
    return result;
}

file_descriptor_t *fd_take(process_t *proc, int fd) {
    if (!proc || fd < 0 || fd >= MAX_FD) return NULL;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_fd_lock, &flags);
    file_descriptor_t *file = proc->fds[fd];
    proc->fds[fd] = NULL;
    proc->fd_cloexec[fd] = false;
    spinlock_release_irqrestore(&g_fd_lock, flags);
    if (file && file->node && file->node->ops && file->node->ops->file_detach)
        file->node->ops->file_detach(file);
    return file;
}
