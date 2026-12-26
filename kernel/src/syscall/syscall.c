#include <syscall/syscall.h>
#include <sched/process.h>
#include <sched/sched.h>
#include <sched/futex.h>
#include <kernel/module.h>
#include <kernel/signal.h>
#include <net/socket.h>
#include <mm/pmm.h>
#include <mm/heap.h>
#include <mm/vmm.h>
#include <mm/shm.h>
#include <mm/usercopy.h>
#include <fs/vfs.h>
#include <fs/bcache.h>
#include <fs/elf.h>
#include <fs/pipe.h>
#include <fs/eventfd.h>
#include <fs/epoll.h>
#include <fs/inotify.h>
#include <fs/timerfd.h>
#include <fs/signalfd.h>
#include <fs/memfd.h>
#include <drivers/serial.h>
#include <drivers/framebuffer.h>
#include <drivers/keyboard.h>
#include <drivers/usb.h>
#include <drivers/block.h>
#include <uapi/linux/szpont_block.h>
#include <uapi/linux/szpont_session.h>
#include <drivers/rtc.h>
#include <drivers/random.h>
#include <arch/x86_64/gdt.h>
#include <arch/x86_64/pit.h>
#include <arch/x86_64/io.h>
#include <kernel/smp.h>
#include <kernel/string.h>
#include <kernel/kprint.h>
#include <kernel/sysctl.h>
#include <kernel/kqueue.h>
#include <drivers/power.h>
#include <drivers/tty.h>
#include <drivers/evdev.h>
#include <drivers/pty.h>
#include <drivers/drm.h>
#include <drivers/mouse.h>
#include <drivers/ps2_mouse.h>
#include <drivers/xhci.h>
#include <drivers/ehci.h>

struct pollfd {
    int fd;
    short events;
    short revents;
};
#define POLLIN 0x0001
#define POLLPRI 0x0002
#define POLLOUT 0x0004
#define POLLERR 0x0008
#define POLLHUP 0x0010
#define POLLNVAL 0x0020

#define CLONE_VM 0x00000100ULL
#define CLONE_FS 0x00000200ULL
#define CLONE_FILES 0x00000400ULL
#define CLONE_SIGHAND 0x00000800ULL
#define CLONE_PIDFD 0x00001000ULL
#define CLONE_VFORK 0x00002000ULL
#define CLONE_THREAD 0x00010000ULL
#define CLONE_NEWNS 0x00020000ULL
#define CLONE_SYSVSEM 0x00040000ULL
#define CLONE_SETTLS 0x00080000ULL
#define CLONE_PARENT_SETTID 0x00100000ULL
#define CLONE_CHILD_CLEARTID 0x00200000ULL
#define CLONE_CHILD_SETTID 0x01000000ULL
#define CLONE_NEWCGROUP 0x02000000ULL
#define CLONE_NEWUTS 0x04000000ULL
#define CLONE_NEWIPC 0x08000000ULL
#define CLONE_NEWUSER 0x10000000ULL
#define CLONE_NEWPID 0x20000000ULL
#define CLONE_NEWNET 0x40000000ULL
#define CLONE_CLEAR_SIGHAND 0x100000000ULL
#define CLONE_INTO_CGROUP 0x200000000ULL

#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

extern void arch_enter_user_mode(uintptr_t rip, uintptr_t rsp);
extern void arch_syscall_return(void);
extern void syscall_arch_init(void);

static void build_at_path(int dirfd, const char *pathname, char *out, size_t out_len);

#define S_IFMT 0170000
#define S_IFIFO 0010000
#define S_IFCHR 0020000
#define S_IFDIR 0040000
#define S_IFBLK 0060000
#define S_IFREG 0100000
#define S_IFLNK 0120000
#define S_IFSOCK 0140000

struct stat {
    uint32_t st_dev;
    uint32_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t st_rdev;
    off_t st_size;
    uint64_t st_blksize, st_blocks;
    vfs_times_t times;
};

struct sysinfo {
    long uptime;
    unsigned long loads[3];
    unsigned long totalram;
    unsigned long freeram;
    unsigned long sharedram;
    unsigned long bufferram;
    unsigned long totalswap;
    unsigned long freeswap;
    unsigned short procs;
    unsigned long totalhigh;
    unsigned long freehigh;
    unsigned int mem_unit;
};

struct utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
};

/*
 * Usercopy helpers for syscall layer:
 * Validates userspace pointers page-by-page through HHDM and returns EFAULT (-14)
 * on invalid addresses, while safely permitting kernel-space buffers (> USER_ADDR_MAX).
 */
static inline bool put_user_buffer(void *dst, const void *src, size_t len) {
    if (!dst || len == 0)
        return true;
    if ((uintptr_t)dst > USER_ADDR_MAX) {
        memcpy(dst, src, len);
        return true;
    }
    return copy_to_user((uintptr_t)dst, src, len);
}

static inline bool get_user_buffer(void *dst, const void *src, size_t len) {
    if (!src || len == 0)
        return true;
    if ((uintptr_t)src > USER_ADDR_MAX) {
        memcpy(dst, src, len);
        return true;
    }
    return copy_from_user(dst, (uintptr_t)src, len);
}

static inline bool get_user_string(char *dst, const char *src, size_t max_len) {
    if (!src || !dst || max_len == 0)
        return false;
    if ((uintptr_t)src > USER_ADDR_MAX) {
        strncpy(dst, src, max_len - 1);
        dst[max_len - 1] = '\0';
        return true;
    }
    return copy_string_from_user(dst, (uintptr_t)src, max_len) >= 0;
}

/* Validate all pages, including permissions at every paging level. */
static bool user_buffer(const void *buf, size_t count, bool write) {
    process_t *proc = sched_get_current_process();
    return proc && vmm_user_access(proc->pagemap, (uintptr_t)buf, count, write);
}

static uint64_t user_protection(int prot) {
    /* PROT_NONE retains the frame as a supervisor-only leaf, so protection
     * can be restored and munmap/fork can still find its physical owner. */
    uint64_t flags = prot ? VMM_FLAG_USER : 0;
    if (prot & 2)
        flags |= VMM_FLAG_WRITABLE;
    if (!(prot & 4))
        flags |= VMM_FLAG_NO_EXECUTE;
    return flags;
}

/* Block operations may sleep. Stage transfers in bounded kernel memory so
 * drivers never retain a userspace address across an I/O completion. */
static ssize_t staged_user_io(file_descriptor_t *file, uintptr_t user, size_t count, off_t off, bool write, bool append) {
    vfs_node_t *node = file->node;
    if ((write && (file->flags & 3) == O_RDONLY) || (!write && (file->flags & 3) == O_WRONLY))
        return -9;
    size_t capacity = MIN(count, 128UL * 1024);
    void *tmp = kmalloc(capacity);
    if (!tmp) return -12;
    size_t done = 0;
    ssize_t result = 0;
    while (done < count) {
        size_t n = MIN(capacity, count - done);
        if (write && !copy_from_user(tmp, user + done, n)) {
            result = -14;
            break;
        }
        if (write && node->flags == VFS_TYPE_BLOCKDEVICE)
            result = block_file_write_locked(file, off + done, n, tmp);
        else if (append) result = node->ops->append(node, n, tmp, &file->offset);
        else result = write ? node->ops->write(node, off + done, n, tmp) : node->ops->read(node, off + done, n, tmp);
        if (result <= 0) break;
        if (!write && !copy_to_user(user + done, tmp, (size_t)result)) {
            result = -14;
            break;
        }
        done += result;
        if ((size_t)result < n) break;
    }
    kfree(tmp);
    return done ? (ssize_t)done : result;
}

static ssize_t block_user_io(file_descriptor_t *file, uintptr_t user, size_t count, off_t off, bool write, bool append) {
    bool raw = write && file->node->flags == VFS_TYPE_BLOCKDEVICE;
    if (raw) {
        int rc = block_file_write_begin(file, off, count);
        if (rc) return rc;
    }
    ssize_t result = staged_user_io(file, user, count, off, write, append);
    if (raw) block_file_write_end(file);
    return result;
}

static int64_t sys_read(int fd, void *buf, size_t count) {
    if (count == 0)
        return 0;

    if (!user_buffer(buf, count, true))
        return -14; /* EFAULT */

    process_t *proc = sched_get_current_process();
    if (!proc || fd < 0 || fd >= MAX_FD)
        return -1;

    file_descriptor_t *f = fd_get(proc, fd);
    if (!f || !f->node) {
        if (f) fd_release(f);
        if (fd == 0) {
            char *p = (char *)buf;
            size_t read_bytes = 0;
            while (read_bytes < count) {
                char c = 0;
                while (!c) {
                    if (process_exit_pending()) return -4;
                    if (keyboard_has_char()) {
                        c = keyboard_getc();
                    } else if (!tty_serial_separate() && serial_received()) {
                        c = serial_getc();
                    } else {
                        __asm__ volatile("sti" ::: "memory");
                        if (sched_get_current_thread() != NULL) {
                            sched_yield();
                        }
                        keyboard_relax();
                    }
                }

                /* Ctrl+C */
                if (c == 0x03) {
                    if (proc && proc->pid > 1) {
                        if (proc->pgid > 1)
                            process_signal_pgrp(proc->pgid, SIGINT);
                        else
                            process_send_signal(proc, SIGINT);
                    }
                    p[0] = 0x03;
                    return 1;
                }

                /* Ctrl+D / EOF */
                if (c == 0x04) {
                    if (read_bytes == 0)
                        return 0;
                    break;
                }

                p[read_bytes++] = c;
                if (c == '\r' || c == '\n') {
                    break;
                }
            }
            return (int64_t)read_bytes;
        }
        return -1;
    }

    if (f->node->ops && f->node->ops->file_read) {
        ssize_t result = f->node->ops->file_read(f, buf, count);
        fd_release(f);
        return result;
    }
    if (!f->node->ops || !f->node->ops->read) {
        fd_release(f);
        return -1;
    }

    ssize_t bytes = (f->node->flags == VFS_TYPE_BLOCKDEVICE || vfs_managed_node(f->node))
        ? block_user_io(f, (uintptr_t)buf, count, f->offset, false, false)
        : f->node->ops->read(f->node, f->offset, count, buf);
    if (bytes > 0) {
        f->offset += bytes;
    }
    fd_release(f);
    return bytes;
}

static int64_t sys_write(int fd, const void *buf, size_t count) {
    if (count == 0)
        return 0;

    if (!user_buffer(buf, count, false))
        return -14; /* EFAULT */

    process_t *proc = sched_get_current_process();
    if (!proc || fd < 0 || fd >= MAX_FD)
        return -1;

    file_descriptor_t *f = fd_get(proc, fd);
    if (!f || !f->node) {
        if (f) fd_release(f);
        if (fd == 1 || fd == 2) {
            fb_console_write((const char *)buf, count);
            serial_write((const char *)buf, count);
            return (int64_t)count;
        }
        return -1;
    }

    if (!f->node->ops || !f->node->ops->write) {
        fd_release(f);
        if (fd == 1 || fd == 2) {
            fb_console_write((const char *)buf, count);
            serial_write((const char *)buf, count);
            return (int64_t)count;
        }
        return -1;
    }

    bool append = (f->flags & O_APPEND) && f->node->ops->append;
    ssize_t bytes = (f->node->flags == VFS_TYPE_BLOCKDEVICE || vfs_managed_node(f->node))
        ? block_user_io(f, (uintptr_t)buf, count, f->offset, true, append)
        : f->node->ops->write(f->node, f->offset, count, buf);
    if (bytes > 0 && !append) {
        f->offset += bytes;
    }
    if (bytes > 0 && f->node->flags == VFS_TYPE_FILE) vfs_notify_change(f->open_path, IN_MODIFY);
    fd_release(f);
    return bytes;
}

__attribute__((unused)) static void ensure_std_fd(process_t *proc, int fd) {
    if (!proc || fd < 0 || fd >= 3)
        return;
    if (!proc->fds[fd]) {
        vfs_node_t *tty = vfs_lookup("/dev/tty");
        if (tty) {
            file_descriptor_t *f = (file_descriptor_t *)kzalloc(sizeof(file_descriptor_t));
            f->node = tty;
            f->flags = (fd == 0) ? O_RDONLY : O_WRONLY;
            f->refcount = 1;
            proc->fds[fd] = f;
        }
    }
}

static int64_t open_path(const char *kpath, int flags, mode_t mode, vfs_node_t *required_parent) {
    process_t *proc = sched_get_current_process();
    if (!proc || !kpath)
        return -22; /* EINVAL */

    char full_path[256];
    if (vfs_resolve_path(kpath, full_path, sizeof(full_path)) != 0)
        return -2; /* ENOENT */

    /* Special handling for /dev/tty (process controlling terminal) */
    vfs_node_t *node = NULL;
    if (strcmp(full_path, "/dev/tty") == 0) {
        if (!proc->has_ctty || !proc->ctty) {
            return -6; /* -ENXIO: No controlling terminal */
        }
        node = proc->ctty;
    } else {
        node = (flags & 0x20000) ? vfs_lookup_nofollow(full_path) : vfs_lookup(full_path);
        if (node && node->flags == VFS_TYPE_SYMLINK) return -40;
    }
    bool newly_created = false;
    if (!node) {
        /* File doesn't exist. Check if O_CREAT is set */
        if (flags & O_CREAT) {
            char parent_path[256];
            char file_name[128];
            strncpy(parent_path, full_path, sizeof(parent_path) - 1);
            parent_path[sizeof(parent_path) - 1] = '\0';

            char *last_slash = strrchr(parent_path, '/');
            if (strlen(last_slash ? last_slash + 1 : parent_path) >= sizeof(file_name)) return -36;
            if (!last_slash || last_slash == parent_path) {
                strcpy(file_name, last_slash ? last_slash + 1 : parent_path);
                strcpy(parent_path, "/");
            } else {
                strcpy(file_name, last_slash + 1);
                *last_slash = '\0';
            }

            vfs_node_t *parent = vfs_lookup(parent_path);
            if (required_parent && parent != required_parent) return -11;
            if (!parent)
                return -2; /* ENOENT */
            if (parent->flags != VFS_TYPE_DIRECTORY)
                return -20; /* ENOTDIR */

            if (vfs_check_permission(parent, VFS_WRITE | VFS_EXEC) != 0) {
                return -13; /* EACCES: Permission denied in parent directory */
            }

            if (vfs_readonly(parent)) return -30;
            if (!parent->ops || !parent->ops->create)
                return -38; /* ENOSYS */

            mode_t actual_mode = (mode ? mode : 0666) & ~proc->umask;
            int r;
            if (parent->ops->create_pinned)
                r = parent->ops->create_pinned(parent, file_name, actual_mode, &node);
            else
                r = parent->ops->create(parent, file_name, actual_mode);
            if (r != 0)
                return (r < 0) ? r : -5;

            if (node) __atomic_store_n(&node->mount, parent->mount, __ATOMIC_RELEASE);
            else node = vfs_lookup(full_path);
            if (!node)
                return -2;
            newly_created = true;
            inotify_emit(parent_path, file_name, IN_CREATE, 0);
        } else {
            return -2; /* ENOENT: File not found */
        }
    } else {
        if ((flags & O_CREAT) && (flags & O_EXCL)) {
            return -17; /* EEXIST */
        }
    }

    /* Check access permissions (POSIX: permission check is bypassed for newly created file) */
    int access_mask = 0;
    if ((flags & 3) == O_RDONLY) {
        access_mask = VFS_READ;
    } else if ((flags & 3) == O_WRONLY) {
        access_mask = VFS_WRITE;
    } else if ((flags & 3) == O_RDWR) {
        access_mask = VFS_READ | VFS_WRITE;
    }

    if (vfs_readonly(node) && ((access_mask & VFS_WRITE) || (flags & O_TRUNC))) return -30;
    if ((flags & 0x10000) && node->flags != VFS_TYPE_DIRECTORY) return -20;
    if (node->flags == VFS_TYPE_DIRECTORY && (access_mask & VFS_WRITE)) return -21;
    if (!newly_created && vfs_check_permission(node, access_mask) != 0) {
        return -13; /* EACCES: Permission denied */
    }

    /* Truncate if O_TRUNC requested with write permission */
    if ((flags & O_TRUNC) && (access_mask & VFS_WRITE) && node->flags == VFS_TYPE_FILE) {
        int rc = vfs_truncate_node(node, newly_created ? NULL : full_path, 0);
        if (rc < 0) return rc;
    }

    /* Call open operation if defined */
    vfs_node_t *open_node = node;
    if (node->ops && node->ops->open) {
        vfs_node_t *cloned = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
        if (!cloned) return -12;
        memcpy(cloned, node, sizeof(vfs_node_t));
        int r = cloned->ops->open(cloned, flags);
        if (r < 0) {
            kfree(cloned);
            return r;
        }
        open_node = cloned;
    }

    /* Find free file descriptor */
    int fd = -1;
    for (int i = 0; i < MAX_FD; i++) {
        if (!proc->fds[i]) {
            fd = i;
            break;
        }
    }
    if (fd == -1) {
        if (open_node != node) {
            kfree(open_node);
        }
        return -1;
    }

    file_descriptor_t *f = (file_descriptor_t *)kzalloc(sizeof(file_descriptor_t));
    if (!f) {
        if (open_node != node) kfree(open_node);
        return -12;
    }
    if (open_node->flags == VFS_TYPE_DIRECTORY || open_node->flags == VFS_TYPE_FILE) {
        f->open_path = kmalloc(strlen(full_path) + 1);
        if (!f->open_path) {
            kfree(f);
            if (open_node != node) kfree(open_node);
            return -12;
        }
        strcpy(f->open_path, full_path);
    }
    int retained = vfs_retain_file(open_node);
    if (retained) {
        kfree(f->open_path);
        kfree(f);
        return retained;
    }
    f->node = open_node;
    f->flags = flags;
    f->offset = (flags & O_APPEND) ? (off_t)open_node->length : 0;
    f->refcount = 1;

    proc->fds[fd] = f;
    proc->fd_cloexec[fd] = (flags & 0x80000) ? true : false; /* O_CLOEXEC */

    /* POSIX controlling terminal acquisition for session leaders */
    if (!(flags & O_NOCTTY)) {
        if (proc->sid == proc->pid && (!proc->has_ctty || !proc->ctty)) {
            if (open_node->flags == VFS_TYPE_CHARDEVICE &&
                (strncmp(open_node->name, "console", 7) == 0 ||
                 strncmp(open_node->name, "serial", 6) == 0 ||
                 strncmp(open_node->name, "pts", 3) == 0 ||
                 strncmp(full_path, "/dev/pts", 8) == 0 ||
                 pty_is_slave_node(open_node))) {
                if (pty_is_slave_node(open_node)) {
                    process_ctty_acquire(open_node);
                } else {
                    proc->has_ctty = true;
                    proc->ctty = node;
                }
            }
        }
    }

    return fd;
}

static int64_t sys_open(const char *path, int flags, mode_t mode) {
    char name[256];
    if (copy_string_from_user(name, (uintptr_t)path, sizeof(name)) < 0) return -14;
    return open_path(name, flags, mode, NULL);
}

static int64_t sys_pipe2(int *pipefd, int flags) {
    if (!pipefd)
        return -22; /* -EINVAL */
    if (flags & ~(0x00080000 /* O_CLOEXEC */ | 0x0800 /* O_NONBLOCK */))
        return -22; /* -EINVAL */

    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;

    int fd0 = -1, fd1 = -1;
    for (int i = 0; i < MAX_FD; i++) {
        if (!proc->fds[i]) {
            if (fd0 == -1)
                fd0 = i;
            else if (fd1 == -1) {
                fd1 = i;
                break;
            }
        }
    }
    if (fd0 == -1 || fd1 == -1)
        return -24; /* -EMFILE */

    pipe_chan_t *p = (pipe_chan_t *)kzalloc(sizeof(pipe_chan_t));
    if (!p)
        return -12; /* -ENOMEM */
    p->readers = 1;
    p->writers = 1;
    wait_queue_init(&p->read_wq);
    wait_queue_init(&p->write_wq);

    vfs_node_t *rnode = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!rnode) {
        kfree(p);
        return -12;
    }
    strcpy(rnode->name, "pipe_read");
    rnode->flags = VFS_TYPE_PIPE;
    rnode->device_data = p;
    rnode->ops = &g_pipe_read_ops;

    vfs_node_t *wnode = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!wnode) {
        kfree(rnode);
        kfree(p);
        return -12;
    }
    strcpy(wnode->name, "pipe_write");
    wnode->flags = VFS_TYPE_PIPE;
    wnode->device_data = p;
    wnode->ops = &g_pipe_write_ops;
    p->rnode = rnode;
    p->wnode = wnode;

    file_descriptor_t *f0 = (file_descriptor_t *)kzalloc(sizeof(file_descriptor_t));
    if (!f0) {
        kfree(wnode);
        kfree(rnode);
        kfree(p);
        return -12;
    }
    f0->node = rnode;
    f0->flags = O_RDONLY | (flags & 0x0800 /* O_NONBLOCK */);
    f0->refcount = 1;

    file_descriptor_t *f1 = (file_descriptor_t *)kzalloc(sizeof(file_descriptor_t));
    if (!f1) {
        kfree(f0);
        kfree(wnode);
        kfree(rnode);
        kfree(p);
        return -12;
    }
    f1->node = wnode;
    f1->flags = O_WRONLY | (flags & 0x0800 /* O_NONBLOCK */);
    f1->refcount = 1;

    int kfds[2] = {fd0, fd1};
    if (!put_user_buffer(pipefd, kfds, sizeof(kfds))) {
        kfree(f0);
        kfree(f1);
        kfree(rnode);
        kfree(wnode);
        kfree(p);
        return -14; /* -EFAULT */
    }
    proc->fd_cloexec[fd0] = proc->fd_cloexec[fd1] = (flags & 0x80000) != 0;
    proc->fds[fd0] = f0;
    proc->fds[fd1] = f1;
    return 0;
}

static int64_t sys_pipe(int *pipefd) {
    return sys_pipe2(pipefd, 0);
}

static int64_t sys_close(int fd) {
    process_t *proc = sched_get_current_process();
    file_descriptor_t *f = fd_take(proc, fd);
    if (!f) return -9;

    fd_release(f);
    return 0;
}

static int64_t sys_dup(int oldfd) {
    process_t *proc = sched_get_current_process();
    if (!proc || oldfd < 0 || oldfd >= MAX_FD || !proc->fds[oldfd])
        return -1;

    for (int i = 0; i < MAX_FD; i++) {
        if (!proc->fds[i]) {
            proc->fds[i] = proc->fds[oldfd];
            __atomic_add_fetch(&proc->fds[i]->refcount, 1, __ATOMIC_RELAXED);
            proc->fd_cloexec[i] = false; /* dup clears cloexec per POSIX */
            return i;
        }
    }
    return -1;
}

static int64_t sys_dup2(int oldfd, int newfd) {
    process_t *proc = sched_get_current_process();
    if (!proc || oldfd < 0 || oldfd >= MAX_FD || newfd < 0 || newfd >= MAX_FD || !proc->fds[oldfd])
        return -1;

    if (oldfd == newfd)
        return newfd;

    if (proc->fds[newfd]) {
        sys_close(newfd);
    }

    proc->fds[newfd] = proc->fds[oldfd];
    __atomic_add_fetch(&proc->fds[newfd]->refcount, 1, __ATOMIC_RELAXED);
    proc->fd_cloexec[newfd] = false; /* dup2 clears cloexec per POSIX */
    return newfd;
}

static int64_t sys_dup3(int oldfd, int newfd, int flags) {
    if (oldfd == newfd)
        return -22; /* -EINVAL */
    if (flags & ~0x00080000 /* O_CLOEXEC */)
        return -22; /* -EINVAL */

    process_t *proc = sched_get_current_process();
    if (!proc || oldfd < 0 || oldfd >= MAX_FD || newfd < 0 || newfd >= MAX_FD || !proc->fds[oldfd])
        return -9; /* -EBADF */

    if (proc->fds[newfd]) {
        sys_close(newfd);
    }

    proc->fds[newfd] = proc->fds[oldfd];
    __atomic_add_fetch(&proc->fds[newfd]->refcount, 1, __ATOMIC_RELAXED);
    proc->fd_cloexec[newfd] = (flags & 0x00080000 /* O_CLOEXEC */) ? true : false;
    return newfd;
}

static int64_t sys_fcntl(int fd, int cmd, uint64_t arg) {
    process_t *proc = sched_get_current_process();
    if (!proc || fd < 0 || fd >= MAX_FD)
        return -1;
    if (!proc->fds[fd])
        return -1;

    switch (cmd) {
    case 0: /* F_DUPFD */
    case 1030: /* F_DUPFD_CLOEXEC */ {
        int min_fd = (int)arg;
        if (min_fd < 0 || min_fd >= MAX_FD)
            return -1;
        for (int i = min_fd; i < MAX_FD; i++) {
            if (!proc->fds[i]) {
                proc->fds[i] = proc->fds[fd];
                __atomic_add_fetch(&proc->fds[i]->refcount, 1, __ATOMIC_RELAXED);
                proc->fd_cloexec[i] = (cmd == 1030);
                return i;
            }
        }
        return -1;
    }
    case 1: /* F_GETFD */
        return proc->fd_cloexec[fd] ? 1 : 0;
    case 2: /* F_SETFD */
        proc->fd_cloexec[fd] = (arg & 1) ? true : false;
        return 0;
    case 3: /* F_GETFL */
        return proc->fds[fd]->flags;
    case 4: /* F_SETFL */
        /* Access mode and creation flags are not mutable status flags. In
         * particular, clearing NONBLOCK must not turn a pipe writer into a
         * read end for poll or final-close accounting. */
        proc->fds[fd]->flags = (proc->fds[fd]->flags & ~(O_APPEND | 0x800U)) |
                               ((uint32_t)arg & (O_APPEND | 0x800U));
        return 0;
    case 1033: /* F_ADD_SEALS */
    case 1034: /* F_GET_SEALS */
        return memfd_fcntl(proc->fds[fd], cmd, arg);
    default:
        return 0;
    }
}

static int64_t sys_brk(uintptr_t new_brk) {
    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;

    if (new_brk == 0 || new_brk < proc->brk_start) {
        return proc->brk_current;
    }

    /* Guard: Prevent heap from expanding into mmap area (0x600000000000) or exceeding 256 MiB */
    if (new_brk >= 0x0000600000000000ULL || (new_brk - proc->brk_start) > (256 * 1024 * 1024ULL)) {
        return proc->brk_current;
    }

    if (new_brk > proc->brk_current) {
        uintptr_t start_page = ALIGN_DOWN(proc->brk_current, PAGE_SIZE);
        uintptr_t end_page = ALIGN_UP(new_brk, PAGE_SIZE);

        for (uintptr_t p = start_page; p < end_page; p += PAGE_SIZE) {
            if (!vmm_alloc_user_page(proc->pagemap, p, VMM_FLAG_WRITABLE)) {
                return proc->brk_current; /* Return current brk on allocation failure */
            }
        }
    }

    proc->brk_current = new_brk;
    return proc->brk_current;
}

static inline uint32_t vfs_type_to_dt(uint32_t vfs_type) {
    switch (vfs_type) {
    case 1: /* VFS_TYPE_FILE */
        return 8; /* DT_REG */
    case 2: /* VFS_TYPE_DIRECTORY */
        return 4; /* DT_DIR */
    case 3: /* VFS_TYPE_CHARDEVICE */
        return 2; /* DT_CHR */
    case 4: /* VFS_TYPE_BLOCKDEVICE */
        return 6; /* DT_BLK */
    case 5: /* VFS_TYPE_PIPE */
        return 1; /* DT_FIFO */
    case 6: /* VFS_TYPE_SYMLINK */
        return 10; /* DT_LNK */
    case 7: /* VFS_TYPE_SOCKET */
        return 12; /* DT_SOCK */
    default:
        return 0; /* DT_UNKNOWN */
    }
}

static int64_t sys_getdents(int fd, void *dirp, size_t count) {
    process_t *proc = sched_get_current_process();
    if (!proc || fd < 0 || fd >= MAX_FD || !proc->fds[fd] || !dirp)
        return -1;

    file_descriptor_t *f = proc->fds[fd];
    if (!f->node || !f->node->ops || !f->node->ops->readdir)
        return -1;

    vfs_dirent_t *dent = NULL;
    if (f->node->ops->readdir_checked) {
        int rc = f->node->ops->readdir_checked(f->node, (uint32_t)f->offset, &dent);
        if (rc) return rc;
    } else dent = f->node->ops->readdir(f->node, (uint32_t)f->offset);
    if (!dent)
        return 0;

    vfs_dirent_t out;
    memset(&out, 0, sizeof(out));
    strncpy(out.name, dent->name, sizeof(out.name) - 1);
    out.inode = dent->inode;
    out.type = vfs_type_to_dt(dent->type);

    size_t copy_size = sizeof(vfs_dirent_t);
    if (copy_size > count)
        copy_size = count;

    if (!put_user_buffer(dirp, &out, copy_size))
        return -14; /* -EFAULT */
    f->offset++;
    return copy_size;
}

static int64_t sys_stat(const char *path, struct stat *buf) {
    if (!path || !buf)
        return -22;

    char kpath[256];
    if (!get_user_string(kpath, path, sizeof(kpath)))
        return -14; /* -EFAULT */

    char full_path[256];
    if (vfs_resolve_path(kpath, full_path, sizeof(full_path)) != 0)
        return -2;

    vfs_node_t *node = vfs_lookup(full_path);
    if (!node)
        return -2;

    struct stat kbuf;
    memset(&kbuf, 0, sizeof(struct stat));
    kbuf.st_dev = vfs_device_id(node);
    kbuf.st_ino = node->inode;
    kbuf.st_nlink = node->nlink;
    if (node->ops && node->ops->get_times) node->ops->get_times(node, &kbuf.times);

    uint32_t type_flag = S_IFREG;
    if (node->flags == VFS_TYPE_DIRECTORY)
        type_flag = S_IFDIR;
    else if (node->flags == VFS_TYPE_CHARDEVICE)
        type_flag = S_IFCHR;
    else if (node->flags == VFS_TYPE_BLOCKDEVICE)
        type_flag = S_IFBLK;
    else if (node->flags == VFS_TYPE_PIPE)
        type_flag = S_IFIFO;
    else if (node->flags == VFS_TYPE_SYMLINK)
        type_flag = S_IFLNK;
    else if (node->flags == VFS_TYPE_SOCKET)
        type_flag = S_IFSOCK;

    kbuf.st_mode = type_flag | (node->permissions & 07777);
    kbuf.st_size = node->length;
    kbuf.st_uid = node->uid;
    kbuf.st_gid = node->gid;
    kbuf.st_rdev = node->rdev;

    if (!put_user_buffer(buf, &kbuf, sizeof(struct stat)))
        return -14; /* -EFAULT */
    return 0;
}

static int64_t sys_lstat(const char *path, struct stat *buf) {
    if (!path || !buf)
        return -22;

    char kpath[256];
    if (!get_user_string(kpath, path, sizeof(kpath)))
        return -14; /* -EFAULT */

    char full_path[256];
    if (vfs_resolve_path(kpath, full_path, sizeof(full_path)) != 0)
        return -2;

    int error;
    vfs_node_t *node = vfs_lookup_nofollow_checked(full_path, &error);
    if (!node)
        return error;

    struct stat kbuf;
    memset(&kbuf, 0, sizeof(struct stat));
    kbuf.st_dev = vfs_device_id(node);
    kbuf.st_ino = node->inode;
    kbuf.st_nlink = node->nlink;
    if (node->ops && node->ops->get_times) node->ops->get_times(node, &kbuf.times);

    uint32_t type_flag = S_IFREG;
    if (node->flags == VFS_TYPE_DIRECTORY)
        type_flag = S_IFDIR;
    else if (node->flags == VFS_TYPE_CHARDEVICE)
        type_flag = S_IFCHR;
    else if (node->flags == VFS_TYPE_BLOCKDEVICE)
        type_flag = S_IFBLK;
    else if (node->flags == VFS_TYPE_PIPE)
        type_flag = S_IFIFO;
    else if (node->flags == VFS_TYPE_SYMLINK)
        type_flag = S_IFLNK;
    else if (node->flags == VFS_TYPE_SOCKET)
        type_flag = S_IFSOCK;

    kbuf.st_mode = type_flag | (node->permissions & 07777);
    kbuf.st_size = node->length;
    kbuf.st_uid = node->uid;
    kbuf.st_gid = node->gid;
    kbuf.st_rdev = node->rdev;

    if (!put_user_buffer(buf, &kbuf, sizeof(struct stat)))
        return -14; /* -EFAULT */
    return 0;
}

static int64_t sys_fstat(int fd, struct stat *buf) {
    process_t *proc = sched_get_current_process();
    if (!proc || fd < 0 || fd >= MAX_FD || !proc->fds[fd] || !buf)
        return -1;

    file_descriptor_t *f = proc->fds[fd];
    if (!f->node)
        return -1;

    struct stat kbuf;
    memset(&kbuf, 0, sizeof(struct stat));
    kbuf.st_dev = vfs_device_id(f->node);
    kbuf.st_ino = f->node->inode;
    kbuf.st_nlink = f->node->nlink;
    if (f->node->ops && f->node->ops->get_times) f->node->ops->get_times(f->node, &kbuf.times);

    uint32_t type_flag = S_IFREG;
    if (f->node->flags == VFS_TYPE_DIRECTORY)
        type_flag = S_IFDIR;
    else if (f->node->flags == VFS_TYPE_CHARDEVICE)
        type_flag = S_IFCHR;
    else if (f->node->flags == VFS_TYPE_BLOCKDEVICE)
        type_flag = S_IFBLK;
    else if (f->node->flags == VFS_TYPE_PIPE)
        type_flag = S_IFIFO;
    else if (f->node->flags == VFS_TYPE_SYMLINK)
        type_flag = S_IFLNK;
    else if (f->node->flags == VFS_TYPE_SOCKET)
        type_flag = S_IFSOCK;

    kbuf.st_mode = type_flag | (f->node->permissions & 07777);
    kbuf.st_size = f->node->length;
    kbuf.st_uid = f->node->uid;
    kbuf.st_gid = f->node->gid;
    kbuf.st_rdev = f->node->rdev;

    if (!put_user_buffer(buf, &kbuf, sizeof(struct stat)))
        return -14; /* -EFAULT */
    return 0;
}

static int64_t sys_uname(struct utsname *buf) {
    if (!buf)
        return -22;

    struct utsname kubuf;
    memset(&kubuf, 0, sizeof(struct utsname));
    strcpy(kubuf.sysname, "SzpontOS");

    char hostname[64] = "szpontos";
    vfs_node_t *node = vfs_lookup("/etc/hostname");
    if (node && node->ops && node->ops->read) {
        char file_buf[64];
        ssize_t bytes = node->ops->read(node, 0, sizeof(file_buf) - 1, (uint8_t *)file_buf);
        if (bytes > 0) {
            file_buf[bytes] = '\0';
            while (bytes > 0 && (file_buf[bytes - 1] == '\n' || file_buf[bytes - 1] == '\r' ||
                                 file_buf[bytes - 1] == ' ' || file_buf[bytes - 1] == '\t')) {
                file_buf[bytes - 1] = '\0';
                bytes--;
            }
            if (bytes > 0) {
                strncpy(hostname, file_buf, sizeof(hostname) - 1);
                hostname[sizeof(hostname) - 1] = '\0';
            }
        }
    }
    strcpy(kubuf.nodename, hostname);
    strcpy(kubuf.release, "0.1.0");
    strcpy(kubuf.version, "SzpontOS 0.1.0 (Higher-Half x86_64)");
    strcpy(kubuf.machine, "x86_64");

    if (!put_user_buffer(buf, &kubuf, sizeof(struct utsname)))
        return -14; /* -EFAULT */
    return 0;
}

static int64_t sys_getcwd(char *buf, size_t size) {
    process_t *proc = sched_get_current_process();
    if (!proc || !buf || size == 0)
        return -22;

    size_t cwd_len = strlen(proc->cwd) + 1;
    if (size < cwd_len)
        return -34; /* -ERANGE */

    if (!put_user_buffer(buf, proc->cwd, cwd_len))
        return -14; /* -EFAULT */
    return (int64_t)buf;
}

static int64_t sys_chdir(const char *path) {
    process_t *proc = sched_get_current_process();
    if (!proc || !path)
        return -22;

    char kpath[256];
    if (!get_user_string(kpath, path, sizeof(kpath)))
        return -14; /* -EFAULT */

    char full_path[256];
    if (kpath[0] == '/') {
        strncpy(full_path, kpath, sizeof(full_path) - 1);
    } else {
        if (strcmp(proc->cwd, "/") == 0) {
            ksnprintf(full_path, sizeof(full_path), "/%s", kpath);
        } else {
            ksnprintf(full_path, sizeof(full_path), "%s/%s", proc->cwd, kpath);
        }
    }
    full_path[sizeof(full_path) - 1] = '\0';

    vfs_node_t *node = vfs_lookup(full_path);
    if (!node || node->flags != VFS_TYPE_DIRECTORY)
        return -1;

    if (vfs_check_permission(node, VFS_EXEC) != 0) {
        return -1; /* EACCES */
    }

    char norm_cwd[256];
    vfs_normalize_path(full_path, norm_cwd, sizeof(norm_cwd));
    vfs_set_cwd_mount(proc, node->mount);
    strncpy(proc->cwd, norm_cwd, sizeof(proc->cwd) - 1);
    proc->cwd[sizeof(proc->cwd) - 1] = '\0';
    return 0;
}

static int64_t sys_fchdir(int fd) {
    process_t *proc = sched_get_current_process();
    if (!proc || fd < 0 || fd >= MAX_FD || !proc->fds[fd] || !proc->fds[fd]->node)
        return -9; /* -EBADF */

    vfs_node_t *node = proc->fds[fd]->node;
    if (node->flags != VFS_TYPE_DIRECTORY)
        return -20; /* -ENOTDIR */

    if (vfs_check_permission(node, VFS_EXEC) != 0)
        return -13; /* -EACCES */

    char full_path[256];
    if (proc->fds[fd]->open_path) {
        strcpy(full_path, proc->fds[fd]->open_path);
    } else if (node->name[0] == '/') {
        strncpy(full_path, node->name, sizeof(full_path) - 1);
    } else {
        ksnprintf(full_path, sizeof(full_path), "/%s", node->name);
    }
    full_path[sizeof(full_path) - 1] = '\0';

    char norm_cwd[256];
    vfs_normalize_path(full_path, norm_cwd, sizeof(norm_cwd));
    vfs_set_cwd_mount(proc, node->mount);
    strncpy(proc->cwd, norm_cwd, sizeof(proc->cwd) - 1);
    proc->cwd[sizeof(proc->cwd) - 1] = '\0';
    return 0;
}

static int64_t sys_setuid(uid_t uid) {
    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;

    if (proc->euid == 0) {
        proc->uid = uid;
        proc->euid = uid;
        proc->suid = uid;
        return 0;
    }

    if (uid == proc->uid || uid == proc->euid || uid == proc->suid) {
        proc->euid = uid;
        return 0;
    }

    return -1; /* EPERM */
}

static int64_t sys_setgid(gid_t gid) {
    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;

    if (proc->euid == 0) {
        proc->gid = gid;
        proc->egid = gid;
        proc->sgid = gid;
        return 0;
    }

    if (gid == proc->gid || gid == proc->egid || gid == proc->sgid) {
        proc->egid = gid;
        return 0;
    }

    return -1; /* EPERM */
}

static int64_t sys_seteuid(uid_t euid) {
    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;
    if (proc->euid == 0 || euid == proc->uid || euid == proc->suid) {
        proc->euid = euid;
        return 0;
    }
    return -1; /* EPERM */
}

static int64_t sys_setegid(gid_t egid) {
    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;
    if (proc->euid == 0 || egid == proc->gid || egid == proc->sgid) {
        proc->egid = egid;
        return 0;
    }
    return -1; /* EPERM */
}

static int64_t sys_setreuid(uid_t ruid, uid_t euid) {
    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;
    uid_t old_ruid = proc->uid;
    uid_t old_euid = proc->euid;
    if (ruid != (uid_t)-1) {
        if (proc->euid == 0 || ruid == proc->uid || ruid == proc->euid) {
            proc->uid = ruid;
        } else
            return -1;
    }
    if (euid != (uid_t)-1) {
        if (old_euid == 0 || euid == old_ruid || euid == old_euid || euid == proc->suid) {
            proc->euid = euid;
        } else
            return -1;
    }
    if (ruid != (uid_t)-1 || (euid != (uid_t)-1 && euid != old_ruid)) {
        proc->suid = proc->euid;
    }
    return 0;
}

static int64_t sys_setregid(gid_t rgid, gid_t egid) {
    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;
    gid_t old_rgid = proc->gid;
    gid_t old_egid = proc->egid;
    if (rgid != (gid_t)-1) {
        if (proc->euid == 0 || rgid == proc->gid || rgid == proc->egid) {
            proc->gid = rgid;
        } else
            return -1;
    }
    if (egid != (gid_t)-1) {
        if (proc->euid == 0 || egid == old_rgid || egid == old_egid || egid == proc->sgid) {
            proc->egid = egid;
        } else
            return -1;
    }
    if (rgid != (gid_t)-1 || (egid != (gid_t)-1 && egid != old_rgid)) {
        proc->sgid = proc->egid;
    }
    return 0;
}

static int64_t sys_setresuid(uid_t ruid, uid_t euid, uid_t suid) {
    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;
    if (proc->euid == 0) {
        if (ruid != (uid_t)-1)
            proc->uid = ruid;
        if (euid != (uid_t)-1)
            proc->euid = euid;
        if (suid != (uid_t)-1)
            proc->suid = suid;
        return 0;
    }
    if ((ruid != (uid_t)-1 && ruid != proc->uid && ruid != proc->euid && ruid != proc->suid) ||
        (euid != (uid_t)-1 && euid != proc->uid && euid != proc->euid && euid != proc->suid) ||
        (suid != (uid_t)-1 && suid != proc->uid && suid != proc->euid && suid != proc->suid)) {
        return -1;
    }
    if (ruid != (uid_t)-1)
        proc->uid = ruid;
    if (euid != (uid_t)-1)
        proc->euid = euid;
    if (suid != (uid_t)-1)
        proc->suid = suid;
    return 0;
}

static int64_t sys_getresuid(uid_t *ruid, uid_t *euid, uid_t *suid) {
    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;
    if (ruid) {
        uid_t kruid = proc->uid;
        if (!put_user_buffer(ruid, &kruid, sizeof(uid_t)))
            return -14; /* -EFAULT */
    }
    if (euid) {
        uid_t keuid = proc->euid;
        if (!put_user_buffer(euid, &keuid, sizeof(uid_t)))
            return -14; /* -EFAULT */
    }
    if (suid) {
        uid_t ksuid = proc->suid;
        if (!put_user_buffer(suid, &ksuid, sizeof(uid_t)))
            return -14; /* -EFAULT */
    }
    return 0;
}

static int64_t sys_setresgid(gid_t rgid, gid_t egid, gid_t sgid) {
    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;
    if (proc->euid == 0) {
        if (rgid != (gid_t)-1)
            proc->gid = rgid;
        if (egid != (gid_t)-1)
            proc->egid = egid;
        if (sgid != (gid_t)-1)
            proc->sgid = sgid;
        return 0;
    }
    if ((rgid != (gid_t)-1 && rgid != proc->gid && rgid != proc->egid && rgid != proc->sgid) ||
        (egid != (gid_t)-1 && egid != proc->gid && egid != proc->egid && egid != proc->sgid) ||
        (sgid != (gid_t)-1 && sgid != proc->gid && sgid != proc->egid && sgid != proc->sgid)) {
        return -1;
    }
    if (rgid != (gid_t)-1)
        proc->gid = rgid;
    if (egid != (gid_t)-1)
        proc->egid = egid;
    if (sgid != (gid_t)-1)
        proc->sgid = sgid;
    return 0;
}

static int64_t sys_getresgid(gid_t *rgid, gid_t *egid, gid_t *sgid) {
    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;
    if (rgid) {
        gid_t krgid = proc->gid;
        if (!put_user_buffer(rgid, &krgid, sizeof(gid_t)))
            return -14; /* -EFAULT */
    }
    if (egid) {
        gid_t kegid = proc->egid;
        if (!put_user_buffer(egid, &kegid, sizeof(gid_t)))
            return -14; /* -EFAULT */
    }
    if (sgid) {
        gid_t ksgid = proc->sgid;
        if (!put_user_buffer(sgid, &ksgid, sizeof(gid_t)))
            return -14; /* -EFAULT */
    }
    return 0;
}

static int64_t sys_sysctl_syscall(const char *name, void *oldp, size_t *oldlenp, const void *newp, size_t newlen) {
    return sysctl_byname(name, oldp, oldlenp, newp, newlen);
}

static int64_t sys_syslog_syscall(int type, char *bufp, int len) {
    if (type == 2 || type == 3 || type == 4) {
        if (!bufp || len <= 0)
            return 0;
        char *kbuf = (char *)kmalloc((size_t)len);
        if (!kbuf)
            return -12; /* -ENOMEM */
        size_t n = klog_read_ring(kbuf, (size_t)len, 0);
        if (n > 0) {
            if (!put_user_buffer(bufp, kbuf, n)) {
                kfree(kbuf);
                return -14; /* -EFAULT */
            }
        }
        kfree(kbuf);
        return (int64_t)n;
    }
    if (type == 9 || type == 10) {
        return (int64_t)klog_get_ring_size();
    }
    return 0;
}

static int64_t sys_chmod(const char *path, mode_t mode) {
    if (!path)
        return -22;
    char kpath[256];
    if (!get_user_string(kpath, path, sizeof(kpath)))
        return -14; /* -EFAULT */
    return vfs_chmod(kpath, mode);
}

/* The null-path form of utimensat pins the open inode throughout the update. */
static int64_t sys_futimens(int fd, uintptr_t user_times) {
    enum { NOW = 1073741823, OMIT = 1073741822 };
    struct timespec_kernel times[2] = {{0, NOW}, {0, NOW}}, now;
    if (user_times && !copy_from_user(times, user_times, sizeof(times))) return -14;
    bool current = times[0].tv_nsec == NOW && times[1].tv_nsec == NOW;
    rtc_get_timespec(&now);
    for (int i = 0; i < 2; ++i) {
        int64_t ns = times[i].tv_nsec;
        if (ns == NOW) times[i] = now;
        else if (ns != OMIT && (ns < 0 || ns >= 1000000000)) return -22;
    }
    process_t *proc = sched_get_current_process();
    file_descriptor_t *file = fd_get(proc, fd);
    if (!file) return -9;
    vfs_node_t *node = file->node;
    int rc;
    if (!node) rc = -9;
    else if (times[0].tv_nsec == OMIT && times[1].tv_nsec == OMIT) rc = 0;
    else if (vfs_readonly(node)) rc = -30;
    else if (proc->euid && proc->euid != node->uid && (!current || vfs_check_permission(node, VFS_WRITE)))
        rc = current ? -13 : -1;
    else if (!node->ops || !node->ops->set_times) rc = -95;
    else {
        rc = node->ops->set_times(node, times[0].tv_nsec == OMIT ? NULL : &times[0],
                                  times[1].tv_nsec == OMIT ? NULL : &times[1]);
        if (!rc) vfs_notify_change(file->open_path, IN_ATTRIB | (node->flags == VFS_TYPE_DIRECTORY ? IN_ISDIR : 0));
    }
    fd_release(file);
    return rc;
}

static int64_t sys_fchmod(int fd, mode_t mode) {
    process_t *proc = sched_get_current_process();
    file_descriptor_t *f = fd_get(proc, fd);
    if (!f) return -9;
    int rc = -1;
    if (f->node && (!proc->euid || proc->euid == f->node->uid))
        rc = vfs_chmod_node(f->node, f->open_path, mode);
    fd_release(f);
    return rc;
}

static int64_t sys_chown(const char *path, uid_t uid, gid_t gid) {
    if (!path)
        return -22;
    char kpath[256];
    if (!get_user_string(kpath, path, sizeof(kpath)))
        return -14; /* -EFAULT */
    return vfs_chown(kpath, uid, gid);
}

static int64_t sys_fchown(int fd, uid_t uid, gid_t gid) {
    process_t *proc = sched_get_current_process();
    file_descriptor_t *f = fd_get(proc, fd);
    if (!f) return -9;
    int rc = f->node && !proc->euid ? vfs_chown_node(f->node, f->open_path, uid, gid) : -1;
    fd_release(f);
    return rc;
}

static int64_t sys_mkdir(const char *path, mode_t mode) {
    if (!path)
        return -22;
    char kpath[256];
    if (!get_user_string(kpath, path, sizeof(kpath)))
        return -14; /* -EFAULT */
    process_t *proc = sched_get_current_process();
    mode_t actual_mode = (mode ? mode : 0777) & ~(proc ? proc->umask : 0022);
    return vfs_mkdir(kpath, actual_mode);
}

static int64_t sys_access(const char *path, int mode) {
    if (!path)
        return -22;
    char kpath[256];
    if (!get_user_string(kpath, path, sizeof(kpath)))
        return -14; /* -EFAULT */
    return vfs_access(kpath, mode);
}

static int64_t sys_rename(const char *oldpath, const char *newpath) {
    if (!oldpath || !newpath)
        return -22;
    char kold[256];
    char knew[256];
    if (!get_user_string(kold, oldpath, sizeof(kold)) || !get_user_string(knew, newpath, sizeof(knew)))
        return -14; /* -EFAULT */
    return vfs_rename(kold, knew, 0);
}

static int64_t sys_fversion(int fd, uintptr_t out) {
    file_descriptor_t *file = fd_get(sched_get_current_process(), fd);
    if (!file) return -9;
    vfs_node_t *node = file->node;
    file_version_t version;
    int rc = -95;
    if (node && node->ops && node->ops->version)
        rc = node->ops->version(node, &version);
    fd_release(file);
    if (rc) return rc;
    return copy_to_user(out, &version, sizeof(version)) ? 0 : -14;
}

static int64_t sys_tree_op(unsigned op, uintptr_t path, uintptr_t to, uintptr_t data, uint64_t epoch) {
    if (!op) return vfs_epoch();
    char name[256], target[256];
    if (copy_string_from_user(name, path, sizeof(name)) < 0 ||
        (to && copy_string_from_user(target, to, sizeof(target)) < 0)) return -14;
    if (op == 4) {
        file_version_t versions[3];
        if (!copy_from_user(versions, data, sizeof(versions))) return -14;
        if (!epoch || !versions[2].filesystem || (!to && versions[1].filesystem)) return -22;
        publish_guard_t guard = {.source = versions[0], .destination = versions[1],
                                 .parent = versions[2], .epoch = epoch};
        return vfs_publish(name, to ? target : NULL,
                           to && !guard.destination.filesystem ? RENAME_NOREPLACE : 0, &guard);
    }
    if (op == 3) {
        file_version_t pair[2];
        if (!copy_from_user(pair, data, sizeof(pair))) return -14;
        publish_guard_t guard = {.source = pair[0], .parent = pair[1], .tree = true, .epoch = epoch};
        if (to && !epoch) return -22;
        return vfs_publish(name, to ? target : NULL, to ? RENAME_NOREPLACE : 0, &guard);
    }
    file_version_t version;
    int rc;
    if (op == 1) {
        vfs_node_t *node = vfs_lookup_nofollow_checked(name, &rc);
        if (!node) return rc ? rc : -2;
        if (!node->ops || !node->ops->version) return -95;
        rc = node->ops->version(node, &version);
    } else if (op == 2) {
        if (!user_buffer((void *)data, sizeof(version), true)) return -14;
        rc = vfs_stage(name, to ? target : NULL, &version);
    } else return -22;
    if (rc) return rc;
    return copy_to_user(data, &version, sizeof(version)) ? 0 : -14;
}

static int64_t sys_publish_file(uintptr_t from, uintptr_t to, unsigned flags,
                                uintptr_t source, uintptr_t destination) {
    if ((flags & ~RENAME_NOREPLACE) || (!to && flags) || (!!destination != (to && !flags)))
        return -22;
    char oldpath[256], newpath[256];
    publish_guard_t guard = {0};
    if (copy_string_from_user(oldpath, from, sizeof(oldpath)) < 0 ||
        (to && copy_string_from_user(newpath, to, sizeof(newpath)) < 0) ||
        !copy_from_user(&guard.source, source, sizeof(guard.source)) ||
        (destination && !copy_from_user(&guard.destination, destination, sizeof(guard.destination))))
        return -14;
    return vfs_publish(oldpath, to ? newpath : NULL, flags, &guard);
}

static int64_t sys_renameat2(const char *oldpath, const char *newpath, unsigned flags) {
    if (!oldpath || !newpath || (flags & ~RENAME_NOREPLACE)) return -22;
    char kold[256], knew[256];
    if (!get_user_string(kold, oldpath, sizeof(kold)) || !get_user_string(knew, newpath, sizeof(knew)))
        return -14;
    return vfs_rename(kold, knew, flags);
}

static int64_t sys_rmdir(const char *path) {
    if (!path)
        return -22;
    char kpath[256];
    if (!get_user_string(kpath, path, sizeof(kpath)))
        return -14; /* -EFAULT */
    return vfs_rmdir(kpath);
}

static int64_t sys_truncate(const char *path, off_t length) {
    if (!path || length < 0)
        return -22;
    char kpath[256];
    if (!get_user_string(kpath, path, sizeof(kpath)))
        return -14; /* -EFAULT */
    return vfs_truncate(kpath, length);
}

static int64_t sys_ftruncate(int fd, off_t length) {
    file_descriptor_t *f = fd_get(sched_get_current_process(), fd);
    if (!f) return -9;
    int rc = -1;
    if (f->node && length >= 0 && (f->flags & 3) != O_RDONLY) {
        if (vfs_readonly(f->node)) rc = -30;
        else if (f->node->flags == VFS_TYPE_BLOCKDEVICE) rc = -22;
        else rc = vfs_truncate_node(f->node, f->open_path, length);
    }
    fd_release(f);
    return rc;
}

static int64_t sys_umask(mode_t mask) {
    process_t *proc = sched_get_current_process();
    if (!proc)
        return 022;
    mode_t old = proc->umask;
    proc->umask = mask & 0777;
    return old;
}

static int64_t sys_symlink(const char *target, const char *linkpath) {
    if (!target || !linkpath)
        return -22;
    char ktarget[256];
    char klink[256];
    if (!get_user_string(ktarget, target, sizeof(ktarget)) || !get_user_string(klink, linkpath, sizeof(klink)))
        return -14; /* -EFAULT */
    return vfs_symlink(ktarget, klink);
}

static int64_t sys_readlink(const char *path, char *buf, size_t bufsiz) {
    if (!path || !buf || bufsiz == 0)
        return -22;
    char kpath[256];
    if (!get_user_string(kpath, path, sizeof(kpath)))
        return -14; /* -EFAULT */
    char kbuf[256];
    size_t kbufsiz = (bufsiz < sizeof(kbuf)) ? bufsiz : sizeof(kbuf);
    ssize_t ret = vfs_readlink(kpath, kbuf, kbufsiz);
    if (ret > 0) {
        if (!put_user_buffer(buf, kbuf, (size_t)ret))
            return -14; /* -EFAULT */
    }
    return ret;
}

static int64_t sys_link(const char *oldpath, const char *newpath) {
    if (!oldpath || !newpath)
        return -22; /* -EINVAL */
    char kold[256];
    char knew[256];
    if (!get_user_string(kold, oldpath, sizeof(kold)) || !get_user_string(knew, newpath, sizeof(knew)))
        return -14; /* -EFAULT */
    return (int64_t)vfs_link(kold, knew);
}

static int64_t sys_linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, int flags) {
    (void)flags;
    char full_old[256];
    char full_new[256];
    build_at_path(olddirfd, oldpath, full_old, sizeof(full_old));
    build_at_path(newdirfd, newpath, full_new, sizeof(full_new));
    return (int64_t)vfs_link(full_old, full_new);
}

static int64_t sys_fork(void);
static int64_t sys_vfork(void);

static int64_t sys_gettid(void) {
    thread_t *curr = sched_get_current_thread();
    return curr ? (int64_t)curr->tid : -1;
}

static int64_t sys_set_tid_address(uintptr_t tidptr) {
    thread_t *curr = sched_get_current_thread();
    if (!curr)
        return -1;
    curr->clear_child_tid = tidptr;
    return (int64_t)curr->tid;
}

static int64_t sys_arch_prctl(int code, uintptr_t addr) {
    thread_t *curr = sched_get_current_thread();
    if (!curr)
        return -1;

    if (code == ARCH_SET_FS) {
        curr->fs_base = addr;
        wrmsr(0xC0000100, addr);
        return 0;
    } else if (code == ARCH_GET_FS) {
        if (!addr)
            return -22;
        if (!put_user_buffer((void *)addr, &curr->fs_base, sizeof(uintptr_t)))
            return -14; /* -EFAULT */
        return 0;
    } else if (code == ARCH_SET_GS) {
        wrmsr(0xC0000101, addr);
        return 0;
    }
    return -1;
}

#define PR_SET_PDEATHSIG 1
#define PR_GET_PDEATHSIG 2
#define PR_GET_DUMPABLE 3
#define PR_SET_DUMPABLE 4
#define PR_SET_NAME 15
#define PR_GET_NAME 16
#define PR_SET_NO_NEW_PRIVS 38
#define PR_GET_NO_NEW_PRIVS 39
#define PR_SET_SECCOMP 22
#define PR_GET_SECCOMP 21
#define TASK_COMM_LEN 16

static int64_t sys_prctl(int option, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5) {
    process_t *proc = sched_get_current_process();
    thread_t *curr = sched_get_current_thread();
    if (!proc || !curr)
        return -3; /* -ESRCH */

    switch (option) {
    case PR_SZPONT_SUPERVISE:
    case PR_SZPONT_DRAIN:
        if (arg2 || arg3 || arg4 || arg5) return -22;
        if (option == PR_SZPONT_SUPERVISE) return process_supervise_children();
        if (!proc->supervises_children) return -1;
        return process_revoke_scope(proc->pid);
    case PR_SZPONT_TERMINAL:
    case PR_SZPONT_LOGIN:
    case PR_SZPONT_REVOKE:
        if (proc->euid != 0) return -1;
        if (arg3 || arg4 || arg5) return -22;
        if (option == PR_SZPONT_REVOKE) {
            if (arg2 <= 1 || arg2 > 0x7fffffff) return -22;
            return process_revoke_scope((pid_t)arg2);
        }
        if (arg2) return -22;
        return process_register_scope(option == PR_SZPONT_TERMINAL);
    case PR_SET_NAME: {
        char name[TASK_COMM_LEN];
        memset(name, 0, sizeof(name));
        /* Linux truncates to 15 chars + NUL; only fault on bad addresses. */
        if (copy_string_from_user(name, (uintptr_t)arg2, sizeof(name)) < 0) {
            char longname[TASK_COMM_LEN];
            if (!copy_from_user(longname, (uintptr_t)arg2, sizeof(longname)))
                return -14; /* -EFAULT */
            longname[sizeof(longname) - 1] = '\0';
            memcpy(name, longname, sizeof(name));
        }
        memcpy(curr->name, name, sizeof(curr->name));
        /* The first thread is the one ps/top identify the process by. */
        if (process_is_main_thread(proc, curr)) {
            memset(proc->name, 0, sizeof(proc->name));
            memcpy(proc->name, name, sizeof(name));
        }
        return 0;
    }
    case PR_GET_NAME: {
        char name[TASK_COMM_LEN];
        memset(name, 0, sizeof(name));
        const char *src = curr->name;
        if (!src[0]) {
            const char *slash = strrchr(proc->name, '/');
            src = slash ? slash + 1 : proc->name;
        }
        strncpy(name, src, sizeof(name) - 1);
        if (!copy_to_user((uintptr_t)arg2, name, sizeof(name)))
            return -14; /* -EFAULT */
        return 0;
    }
    case PR_SET_NO_NEW_PRIVS:
        if (arg2 != 1 || arg3 || arg4 || arg5)
            return -22; /* -EINVAL */
        proc->no_new_privs = true;
        return 0;
    case PR_GET_NO_NEW_PRIVS:
        if (arg2 || arg3 || arg4 || arg5)
            return -22; /* -EINVAL */
        return proc->no_new_privs ? 1 : 0;
    case PR_SET_PDEATHSIG:
        if (arg3 || arg4 || arg5)
            return -22; /* -EINVAL */
        if (arg2 > 64)
            return -22; /* -EINVAL: not a valid signal number */
        curr->pdeathsig = (int)arg2;
        return 0;
    case PR_GET_PDEATHSIG:
        if (arg3 || arg4 || arg5)
            return -22; /* -EINVAL */
        if (!arg2)
            return -14; /* -EFAULT */
        {
            int sig = curr->pdeathsig;
            if (!copy_to_user((uintptr_t)arg2, &sig, sizeof(sig)))
                return -14; /* -EFAULT */
        }
        return 0;
    case PR_SET_DUMPABLE:
        if ((arg2 != 0 && arg2 != 1) || arg3 || arg4 || arg5)
            return -22; /* -EINVAL */
        proc->dumpable = (arg2 == 1);
        return 0;
    case PR_GET_DUMPABLE:
        if (arg2 || arg3 || arg4 || arg5)
            return -22; /* -EINVAL */
        return proc->dumpable ? 1 : 0;
    case PR_SET_SECCOMP:
    case PR_GET_SECCOMP:
        /* No seccomp-bpf support: report as invalid so sandboxes fall back. */
        return -22; /* -EINVAL */
    default:
        return -22; /* -EINVAL */
    }
}

static int64_t sys_sched_getaffinity(pid_t pid, size_t len, uintptr_t user_mask) {
    process_t *proc = sched_get_current_process();
    thread_t *curr = sched_get_current_thread();
    if (!proc || !curr)
        return -3; /* -ESRCH */

    /* SMP_MAX_CPUS == 64, so the kernel cpumask is one 64-bit word.
     * Linux requires len >= 8 and a multiple of sizeof(unsigned long). */
    if (len < sizeof(uint64_t) || (len & (sizeof(uint64_t) - 1)) != 0)
        return -22; /* -EINVAL */
    if (pid < 0)
        return -3; /* -ESRCH */
    if (pid != 0 && pid != proc->pid && pid != curr->tid &&
        !process_get_by_pid(pid) && !process_get_thread_by_tid(proc, pid))
        return -3; /* -ESRCH */

    /* Build cpumask from online CPUs reported by MADT/SMP. */
    uint32_t count = smp_get_cpu_count();
    if (count == 0)
        count = 1;
    if (count > 64)
        count = 64;
    uint64_t mask = 0;
    for (uint32_t i = 0; i < count; i++) {
        cpu_t *cpu = smp_get_cpu(i);
        if (cpu && cpu->online)
            mask |= (1ULL << i);
    }
    if (mask == 0)
        mask = 1ULL;
    if (!copy_to_user(user_mask, &mask, sizeof(mask)))
        return -14; /* -EFAULT */
    if (len > sizeof(mask)) {
        /* Zero-fill the tail so large glibc cpu_set_t buffers compare cleanly. */
        uint64_t zero = 0;
        uintptr_t base = user_mask + sizeof(mask);
        size_t tail = len - sizeof(mask);
        if (tail > 1024)
            tail = 1024; /* Sanity cap: never zero unbounded user memory */
        for (size_t off = 0; off < tail; off += sizeof(zero)) {
            size_t chunk = tail - off < sizeof(zero) ? tail - off : sizeof(zero);
            if (!copy_to_user(base + off, &zero, chunk))
                return -14; /* -EFAULT */
        }
    }
    return (int64_t)sizeof(mask);
}

#define MADV_NORMAL 0
#define MADV_RANDOM 1
#define MADV_SEQUENTIAL 2
#define MADV_WILLNEED 3
#define MADV_DONTNEED 4
#define MADV_FREE 8
#define MADV_DONTFORK 10
#define MADV_DOFORK 11
#define MADV_MERGEABLE 12
#define MADV_UNMERGEABLE 13
#define MADV_HUGEPAGE 14
#define MADV_NOHUGEPAGE 15
#define MADV_DONTDUMP 16
#define MADV_DODUMP 17
#define MADV_COLD 20
#define MADV_PAGEOUT 21

static int64_t sys_madvise(void *addr, size_t len, int advice) {
    if (len == 0)
        return 0;
    if (((uintptr_t)addr & (PAGE_SIZE - 1)) || !vmm_user_range((uintptr_t)addr, len))
        return -22; /* -EINVAL */

    switch (advice) {
    case MADV_NORMAL:
    case MADV_RANDOM:
    case MADV_SEQUENTIAL:
    case MADV_WILLNEED:
    case MADV_MERGEABLE:
    case MADV_UNMERGEABLE:
    case MADV_HUGEPAGE:
    case MADV_NOHUGEPAGE:
    case MADV_DONTDUMP:
    case MADV_DODUMP:
    case MADV_DONTFORK:
    case MADV_DOFORK:
    case MADV_FREE:
    case MADV_COLD:
    case MADV_PAGEOUT:
        /* Pure hints: nothing to tune, and MADV_FREE may legally keep the old contents.
         * DONTFORK/DOFORK are accepted as no-ops (children inherit mappings). */
        return 0;
    case MADV_DONTNEED: {
        /* Linux semantics for private anonymous pages: discard contents, next
         * access reads back zeroes. Borrowed pages (SHM/memfd/DRM) are left
         * intact so MADV_DONTNEED never zeroes shared memory objects. */
        process_t *proc = sched_get_current_process();
        if (!proc || !proc->pagemap)
            return -22; /* -EINVAL */
        uintptr_t start = (uintptr_t)addr;
        size_t span = ALIGN_UP(len, PAGE_SIZE);
        uintptr_t end = start + span;
        for (uintptr_t v = start; v < end; v += PAGE_SIZE) {
            if (vmm_is_user_page_borrowed(proc->pagemap, v))
                continue;
            uintptr_t phys = vmm_user_page_phys(proc->pagemap, v, true);
            if (phys == 0) {
                /* Read-only or unmapped page: nothing to discard. Skip rather
                 * than fail so mixed PROT_NONE guards don't abort purge. */
                continue;
            }
            memset(PHYS_TO_VIRT(phys), 0, PAGE_SIZE);
        }
        return 0;
    }
    default:
        return -22; /* -EINVAL */
    }
}

static int64_t sys_futex(uintptr_t uaddr, int futex_op, int val, uintptr_t timeout_or_val2, uintptr_t uaddr2,
                         int val3) {
    UNUSED(val3);
    int cmd = futex_op & FUTEX_CMD_MASK;

    switch (cmd) {
    case FUTEX_WAIT:
    case FUTEX_WAIT_BITSET:
        return futex_wait(uaddr, val, (const struct timespec *)timeout_or_val2);

    case FUTEX_WAKE:
    case FUTEX_WAKE_BITSET:
        return futex_wake(uaddr, val);

    case FUTEX_REQUEUE:
    case FUTEX_CMP_REQUEUE:
        return futex_requeue(uaddr, val, uaddr2, (int)timeout_or_val2);

    default:
        return -38; /* -ENOSYS */
    }
}

static int64_t do_fork_flags(uint64_t flags, uintptr_t child_stack, uintptr_t ptid, uintptr_t ctid, uintptr_t tls);

static int64_t sys_clone(uint64_t flags, uintptr_t child_stack, uintptr_t ptid, uintptr_t ctid, uintptr_t tls) {
    if ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM))
        return -22; /* -EINVAL */

    if (!(flags & CLONE_THREAD))
        return do_fork_flags(flags, child_stack, ptid, ctid, tls);

    if ((flags & (CLONE_VM | CLONE_SIGHAND)) != (CLONE_VM | CLONE_SIGHAND))
        return -22; /* -EINVAL: CLONE_THREAD requires CLONE_VM | CLONE_SIGHAND */

    process_t *proc = sched_get_current_process();
    thread_t *parent_t = sched_get_current_thread();
    if (!proc || !parent_t)
        return -1;

    thread_t *child_t = (thread_t *)kzalloc(sizeof(thread_t));
    if (!child_t)
        return -12; /* -ENOMEM */

    child_t->tid = process_alloc_tid();
    if (child_t->tid < 0) {
        kfree(child_t);
        return -11;
    }
    child_t->process = proc;
    child_t->state = THREAD_READY;
    child_t->running_cpu = -1;
    list_init(&child_t->sched_node);
    list_init(&child_t->proc_node);
    list_init(&child_t->futex_node);
    child_t->user_entry = parent_t->user_entry;
    child_t->user_stack = child_stack ? child_stack : parent_t->user_stack;
    child_t->fs_base = (flags & CLONE_SETTLS) ? tls : parent_t->fs_base;
    child_t->clear_child_tid = (flags & CLONE_CHILD_CLEARTID) ? ctid : 0;
    child_t->robust_head = 0;
    child_t->robust_len = 0;
    child_t->rseq_ptr = 0;
    child_t->rseq_len = 0;
    child_t->rseq_flags = 0;
    child_t->rseq_sig = 0;
    child_t->pdeathsig = 0;
    /* New threads inherit the creator's mask (POSIX); robust/rseq start clear. */
    child_t->blocked_signals = parent_t->blocked_signals;
    child_t->thread_pending = 0;
    memcpy(child_t->fpu_state, parent_t->fpu_state, 512);

    /* Allocate KERNEL_STACK_SIZE kernel stack */
    size_t stack_pages = KERNEL_STACK_SIZE / PAGE_SIZE;
    uintptr_t stack_phys = pmm_alloc_pages(stack_pages);
    if (!stack_phys) {
        kfree(child_t);
        return -12; /* -ENOMEM */
    }

    int32_t tid32 = child_t->tid;
    if ((flags & CLONE_CHILD_SETTID) && !copy_to_user(ctid, &tid32, sizeof(tid32))) {
        pmm_free_pages(stack_phys, stack_pages);
        kfree(child_t);
        return -14; /* -EFAULT */
    }
    if ((flags & CLONE_PARENT_SETTID) && !copy_to_user(ptid, &tid32, sizeof(tid32))) {
        pmm_free_pages(stack_phys, stack_pages);
        kfree(child_t);
        return -14; /* -EFAULT */
    }

    child_t->kernel_stack_bottom = (uintptr_t)PHYS_TO_VIRT(stack_phys);
    child_t->kernel_stack_top = child_t->kernel_stack_bottom + KERNEL_STACK_SIZE;

    /* Copy full 15-qword user context frame from parent's top of kernel stack */
    uint64_t *sp = (uint64_t *)child_t->kernel_stack_top;
    uint64_t *parent_frame = (uint64_t *)(parent_t->kernel_stack_top - (15 * sizeof(uint64_t)));

    sp -= 15;
    memcpy(sp, parent_frame, 15 * sizeof(uint64_t));

    if (child_stack) {
        sp[14] = child_stack; /* User RSP */
    }

    /* Return address for arch_switch_context `ret` */
    *(--sp) = (uint64_t)arch_syscall_return;

    /* 7 callee-saved registers for arch_switch_context: popped in order rflags, r15, r14, r13, r12, rbp, rbx */
    *(--sp) = 0;     /* RBX */
    *(--sp) = 0;     /* RBP */
    *(--sp) = 0;     /* R12 */
    *(--sp) = 0;     /* R13 */
    *(--sp) = 0;     /* R14 */
    *(--sp) = 0;      /* R15 */
    *(--sp) = 0x3202; /* RFLAGS (IOPL=3) */

    child_t->rsp = (uintptr_t)sp;

    if (!process_attach_thread(proc, child_t)) {
        pmm_free_pages(stack_phys, stack_pages);
        kfree(child_t);
        return -11;
    }
    return tid32;
}

/* Linux clone3(2) struct clone_args (x86_64, first 64 bytes are stable ABI). */
struct clone_args {
    uint64_t flags;
    uint64_t pidfd;
    uint64_t child_tid;
    uint64_t parent_tid;
    uint64_t exit_signal;
    uint64_t stack;
    uint64_t stack_size;
    uint64_t tls;
    uint64_t set_tid;
    uint64_t set_tid_size;
    uint64_t cgroup;
};

static int64_t sys_clone3(uintptr_t uargs, size_t size) {
    if (size < 64)
        return -22; /* -EINVAL: struct clone_args too small */
    if (size > 256)
        return -22; /* -EINVAL: unreasonably large */
    if (uargs == 0)
        return -14; /* -EFAULT */

    struct clone_args kargs;
    memset(&kargs, 0, sizeof(kargs));
    size_t copy_len = size < sizeof(kargs) ? size : sizeof(kargs);
    if (!copy_from_user(&kargs, uargs, copy_len))
        return -14; /* -EFAULT */
    if (size > sizeof(kargs)) {
        /* Future extension bytes must be zero per Linux ABI. */
        uint8_t extra[256 - 88];
        size_t extra_len = size - sizeof(kargs);
        if (!copy_from_user(extra, uargs + sizeof(kargs), extra_len))
            return -14; /* -EFAULT */
        for (size_t i = 0; i < extra_len; i++) {
            if (extra[i] != 0)
                return -22; /* -EINVAL */
        }
    }

    /* Linux clone3 moves exit_signal into a separate field; low 8 bits of flags must be zero. */
    if ((kargs.flags & 0xFFULL) != 0)
        return -22; /* -EINVAL */
    /* Unsupported extensions: pidfd, set_tid array, cgroup. */
    if (kargs.pidfd != 0 || kargs.set_tid != 0 || kargs.set_tid_size != 0 || kargs.cgroup != 0)
        return -22; /* -EINVAL */
    /* No namespace, pidfd, or cgroup support. */
    if (kargs.flags & (CLONE_PIDFD | CLONE_NEWNS | CLONE_NEWCGROUP | CLONE_NEWUTS | CLONE_NEWIPC |
                       CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | CLONE_INTO_CGROUP))
        return -22; /* -EINVAL */
    if (kargs.exit_signal > 64)
        return -22; /* -EINVAL */

    uintptr_t child_stack = 0;
    if (kargs.stack != 0) {
        if (kargs.stack_size == 0)
            return -22; /* -EINVAL */
        if (!vmm_user_range((uintptr_t)kargs.stack, (size_t)kargs.stack_size))
            return -22; /* -EINVAL */
        child_stack = (uintptr_t)(kargs.stack + kargs.stack_size);
    } else if (kargs.stack_size != 0) {
        return -22; /* -EINVAL */
    }

    if (kargs.flags & CLONE_THREAD) {
        if (!(kargs.flags & CLONE_SIGHAND) || !(kargs.flags & CLONE_VM))
            return -22; /* -EINVAL */
        if (kargs.exit_signal != 0 || (kargs.flags & CLONE_VFORK))
            return -22; /* -EINVAL: CLONE_THREAD requires exit_signal == 0 */
    } else if ((kargs.flags & CLONE_SIGHAND) && !(kargs.flags & CLONE_VM)) {
        return -22; /* -EINVAL */
    }

    return sys_clone(kargs.flags, child_stack, (uintptr_t)kargs.parent_tid, (uintptr_t)kargs.child_tid,
                     (uintptr_t)kargs.tls);
}

#define RSEQ_FLAG_UNREGISTER (1U << 0)
#define RSEQ_LEN 32

static int64_t sys_rseq(uintptr_t rseq_addr, uint32_t rseq_len, int flags, uint32_t sig) {
    thread_t *curr = sched_get_current_thread();
    process_t *proc = sched_get_current_process();
    if (!curr || !proc)
        return -3; /* -ESRCH */

    if (flags & ~RSEQ_FLAG_UNREGISTER)
        return -22; /* -EINVAL: unknown flags */

    if (flags == RSEQ_FLAG_UNREGISTER) {
        if (rseq_len != 0 && rseq_len != RSEQ_LEN)
            return -22; /* -EINVAL */
        if (curr->rseq_ptr != 0) {
            if (rseq_addr != 0 && curr->rseq_ptr != rseq_addr)
                return -22; /* -EINVAL: unregister must match registration */
            if (sig != curr->rseq_sig)
                return -22; /* -EINVAL: signature mismatch */
        }
        curr->rseq_ptr = 0;
        curr->rseq_len = 0;
        curr->rseq_flags = 0;
        curr->rseq_sig = 0;
        return 0;
    }

    if (rseq_len != RSEQ_LEN)
        return -22; /* -EINVAL */
    if (rseq_addr == 0 || (rseq_addr & 31))
        return -22; /* -EINVAL: must be 32-byte aligned */
    if (curr->rseq_ptr != 0)
        return -16; /* -EBUSY: thread already registered an rseq area */
    if (rseq_addr > USER_ADDR_MAX || !vmm_user_range(rseq_addr, rseq_len))
        return -14; /* -EFAULT */
    if (!vmm_user_access(proc->pagemap, rseq_addr, rseq_len, true))
        return -14; /* -EFAULT */

    curr->rseq_ptr = rseq_addr;
    curr->rseq_len = rseq_len;
    curr->rseq_flags = (uint32_t)flags;
    curr->rseq_sig = sig;

    /* Publish the current CPU so glibc doesn't observe a stale 0xFFFFFFFF. */
    cpu_t *cpu = smp_current_cpu();
    uint32_t cpu_id = cpu ? cpu->cpu_id : 0;
    uint32_t ids[2] = {cpu_id, cpu_id};
    if (!copy_to_user(rseq_addr, ids, sizeof(ids)))
        return -14; /* -EFAULT */
    return 0;
}

#define ROBUST_LIST_HEAD_SIZE 24

static int64_t sys_set_robust_list(uintptr_t head, size_t len) {
    thread_t *curr = sched_get_current_thread();
    if (!curr)
        return -3; /* -ESRCH */
    if (head == 0) {
        curr->robust_head = 0;
        curr->robust_len = 0;
        return 0;
    }
    if (len != ROBUST_LIST_HEAD_SIZE)
        return -22; /* -EINVAL */
    if (head > USER_ADDR_MAX)
        return -14; /* -EFAULT */
    curr->robust_head = head;
    curr->robust_len = len;
    return 0;
}

static int64_t sys_get_robust_list(pid_t pid, uintptr_t head_ptr, uintptr_t len_ptr) {
    process_t *proc = sched_get_current_process();
    thread_t *curr = sched_get_current_thread();
    if (!proc || !curr)
        return -3; /* -ESRCH */
    if (pid < 0)
        return -3; /* -ESRCH */
    thread_t *target = (pid == 0 || pid == curr->tid) ? curr : process_get_thread_by_tid(proc, pid);
    if (!target || target->state == THREAD_ZOMBIE)
        return -3; /* -ESRCH */
    if (head_ptr == 0 || len_ptr == 0)
        return -14; /* -EFAULT */
    uintptr_t head = target->robust_head;
    size_t len = target->robust_head ? target->robust_len : 0;
    if (!copy_to_user(head_ptr, &head, sizeof(head)))
        return -14; /* -EFAULT */
    if (!copy_to_user(len_ptr, &len, sizeof(len)))
        return -14; /* -EFAULT */
    return 0;
}

static int64_t sys_seccomp(unsigned int operation, unsigned int flags, uintptr_t args) {
    (void)operation;
    (void)flags;
    (void)args;
    /* No seccomp-bpf support. Return EINVAL (not ENOSYS) so Gecko's sandbox
     * broker detects "unsupported" instead of "unexpected errno 38". */
    return -22; /* -EINVAL */
}

/* Core fork implementation. Honors CLONE_VFORK (suspending parent until
 * child execs/exits) as well as clone/clone3 child_stack, ptid, ctid, tls. */
static int64_t do_fork_flags(uint64_t flags, uintptr_t child_stack, uintptr_t ptid, uintptr_t ctid, uintptr_t tls) {
    process_t *parent = sched_get_current_process();
    if (!parent)
        return -1;

    if (!parent->pagemap || process_exit_pending()) return -11;
    process_t *child = process_alloc_child(parent);
    if (!child)
        return -12; /* -ENOMEM */

    child->pgid = parent->pgid;
    child->sid = parent->sid;
    child->has_ctty = parent->has_ctty;
    child->ctty = parent->ctty;
    child->uid = parent->uid;
    child->gid = parent->gid;
    child->euid = parent->euid;
    child->egid = parent->egid;
    child->suid = parent->suid;
    child->sgid = parent->sgid;
    child->priority = parent->priority;
    child->umask = parent->umask;
    child->no_new_privs = parent->no_new_privs;
    child->dumpable = parent->dumpable;
    child->ngroups = parent->ngroups;
    memcpy(child->groups, parent->groups, sizeof(child->groups));
    if (flags & CLONE_CLEAR_SIGHAND) {
        for (int i = 0; i < 32; i++) {
            child->signal_handlers[i] = (parent->signal_handlers[i] == SIG_IGN) ? SIG_IGN : SIG_DFL;
            memset(&child->sigactions[i], 0, sizeof(child->sigactions[i]));
        }
    } else {
        memcpy(child->signal_handlers, parent->signal_handlers, sizeof(child->signal_handlers));
        memcpy(child->sigactions, parent->sigactions, sizeof(child->sigactions));
    }
    memcpy(child->rlimits, parent->rlimits, sizeof(child->rlimits));
    child->brk_start = parent->brk_start;
    child->brk_current = parent->brk_current;
    child->mmap_current = parent->mmap_current;
    strncpy(child->cwd, parent->cwd, sizeof(child->cwd) - 1);
    vfs_set_cwd_mount(child, parent->cwd_mount);

    /* Clone address space */
    child->pagemap = vmm_clone_address_space(parent->pagemap);
    if (!child->pagemap || !memfd_fork_clone(parent, child) || !vfs_clone_mappings(parent, child)) {
        process_destroy_unstarted(child);
        return -12;
    }

    /* Clone open file descriptors */
    for (int i = 0; i < MAX_FD; i++) {
        child->fds[i] = fd_get(parent, i);
        if (child->fds[i]) {
            child->fd_cloexec[i] = parent->fd_cloexec[i];
        }
    }

    /* Allocate and initialize child thread */
    thread_t *parent_t = sched_get_current_thread();
    if (!parent_t) {
        process_destroy_unstarted(child);
        return -1;
    }

    thread_t *child_t = (thread_t *)kzalloc(sizeof(thread_t));
    if (!child_t) {
        process_destroy_unstarted(child);
        return -12; /* -ENOMEM */
    }

    /* Main thread TID must equal process PID (tgid == tid on Linux). */
    child_t->tid = child->pid;
    child_t->process = child;
    child_t->state = THREAD_READY;
    child_t->running_cpu = -1;
    list_init(&child_t->sched_node);
    list_init(&child_t->proc_node);
    list_init(&child_t->futex_node);
    child_t->user_entry = parent_t->user_entry;
    child_t->user_stack = child_stack ? child_stack : parent_t->user_stack;
    child_t->fs_base = (flags & CLONE_SETTLS) ? tls : parent_t->fs_base;
    /* Forked address space is COW-cloned so robust list remains valid, while
     * rseq registration is cleared per Linux rseq_fork() semantics. */
    child_t->robust_head = parent_t->robust_head;
    child_t->robust_len = parent_t->robust_len;
    child_t->rseq_ptr = 0;
    child_t->rseq_len = 0;
    child_t->rseq_flags = 0;
    child_t->rseq_sig = 0;
    child_t->pdeathsig = 0;
    child_t->clear_child_tid = (flags & CLONE_CHILD_CLEARTID) ? ctid : 0;
    /* Forked child (single thread) inherits the calling thread's mask. */
    child_t->blocked_signals = parent_t->blocked_signals;
    child_t->thread_pending = 0;
    memcpy(child_t->fpu_state, parent_t->fpu_state, 512);

    /* Allocate KERNEL_STACK_SIZE kernel stack */
    size_t stack_pages = KERNEL_STACK_SIZE / PAGE_SIZE;
    uintptr_t stack_phys = pmm_alloc_pages(stack_pages);
    if (!stack_phys) {
        kfree(child_t);
        process_destroy_unstarted(child);
        return -12; /* -ENOMEM */
    }

    int32_t tid32 = child_t->tid;
    if ((flags & CLONE_CHILD_SETTID) && !copy_to_user_pagemap(child->pagemap, ctid, &tid32, sizeof(tid32))) {
        pmm_free_pages(stack_phys, stack_pages);
        kfree(child_t);
        process_destroy_unstarted(child);
        return -14; /* -EFAULT */
    }
    if ((flags & CLONE_PARENT_SETTID) && !copy_to_user(ptid, &tid32, sizeof(tid32))) {
        pmm_free_pages(stack_phys, stack_pages);
        kfree(child_t);
        process_destroy_unstarted(child);
        return -14; /* -EFAULT */
    }

    child_t->kernel_stack_bottom = (uintptr_t)PHYS_TO_VIRT(stack_phys);
    child_t->kernel_stack_top = child_t->kernel_stack_bottom + KERNEL_STACK_SIZE;

    /* Copy full 15-qword user context frame from parent's top of kernel stack */
    uint64_t *sp = (uint64_t *)child_t->kernel_stack_top;
    uint64_t *parent_frame = (uint64_t *)(parent_t->kernel_stack_top - (15 * sizeof(uint64_t)));

    sp -= 15;
    memcpy(sp, parent_frame, 15 * sizeof(uint64_t));
    if (child_stack) {
        sp[14] = child_stack; /* User RSP */
    }

    /* Return address for arch_switch_context `ret` */
    *(--sp) = (uint64_t)arch_syscall_return;

    /* 7 callee-saved registers for arch_switch_context: popped in order rflags, r15, r14, r13, r12, rbp, rbx */
    *(--sp) = 0;     /* RBX */
    *(--sp) = 0;     /* RBP */
    *(--sp) = 0;     /* R12 */
    *(--sp) = 0;     /* R13 */
    *(--sp) = 0;     /* R14 */
    *(--sp) = 0;      /* R15 */
    *(--sp) = 0x3202; /* RFLAGS (IOPL=3) */

    child_t->rsp = (uintptr_t)sp;

    if (!process_publish_child(parent, child, child_t)) {
        pmm_free_pages(stack_phys, stack_pages);
        kfree(child_t);
        process_destroy_unstarted(child);
        return -11;
    }
    /* Another thread may already have reaped the child. */
    if (flags & CLONE_VFORK) process_wait_vfork(parent, tid32);
    return tid32;
}

static int64_t sys_fork(void) {
    return do_fork_flags(0, 0, 0, 0, 0);
}

static int64_t sys_vfork(void) {
    return do_fork_flags(CLONE_VFORK, 0, 0, 0, 0);
}

static int64_t sys_iopl(int level) {
    if (level < 0 || level > 3)
        return -1;
    process_t *proc = sched_get_current_process();
    if (proc && proc->euid != 0)
        return -1; /* -EPERM */
    extern uint64_t g_current_kernel_stack;
    cpu_t *cpu = smp_current_cpu();
    uint64_t kstack = (cpu && cpu->kernel_stack) ? cpu->kernel_stack : g_current_kernel_stack;
    if (kstack) {
        uint64_t *rflags_ptr = (uint64_t *)(kstack - 16);
        *rflags_ptr = (*rflags_ptr & ~0x3000ULL) | ((uint64_t)(level & 3) << 12);
    }
    return 0;
}

static int64_t sys_ioperm(unsigned long from, unsigned long num, int turn_on) {
    if (from + num > 0x10000 || from + num < from)
        return -22; /* -EINVAL */

    process_t *proc = sched_get_current_process();
    if (proc && proc->euid != 0)
        return -1; /* -EPERM */

    extern uint64_t g_current_kernel_stack;
    cpu_t *cpu = smp_current_cpu();
    uint64_t kstack = (cpu && cpu->kernel_stack) ? cpu->kernel_stack : g_current_kernel_stack;
    if (kstack) {
        uint64_t *rflags_ptr = (uint64_t *)(kstack - 16);
        if (turn_on) {
            *rflags_ptr = (*rflags_ptr & ~0x3000ULL) | ((uint64_t)3 << 12); /* IOPL = 3 */
        } else {
            *rflags_ptr = (*rflags_ptr & ~0x3000ULL); /* IOPL = 0 */
        }
    }
    return 0;
}

static int64_t sys_getpriority(int which, id_t who) {
    int prio = 0;
    int ret = process_getpriority(which, who, &prio);
    if (ret < 0)
        return ret;
    /* POSIX/Linux convention: return 20 - nice on success so non-negative */
    return (int64_t)(20 - prio);
}

static int64_t sys_setpriority(int which, id_t who, int prio) {
    return process_setpriority(which, who, prio);
}

/* Snapshot one NULL-terminated vector while the caller's map is still active.
 * Read the terminator even at the limit: never silently truncate a request. */
static int exec_copy_vector(char *const user[], const char **strings, size_t limit,
                            size_t *count, char *scratch, size_t *budget) {
    if (!user) return 0;
    uintptr_t slot = (uintptr_t)user;
    for (;;) {
        uintptr_t ptr;
        if (!copy_from_user(&ptr, slot, sizeof(ptr))) return -14;
        if (!ptr) return 0;
        if (*count == limit) return -7;
        ssize_t len = copy_string_from_user(scratch, ptr, ELF_STRING_BYTES + 1);
        if (len < 0) return verify_user_read(ptr, ELF_STRING_BYTES) ? -7 : -14;
        size_t bytes = (size_t)len + 1;
        if (bytes > *budget) return -7;
        char *copy = kmalloc(bytes);
        if (!copy) return -12;
        memcpy(copy, scratch, bytes);
        strings[(*count)++] = copy;
        *budget -= bytes;
        slot += sizeof(ptr);
    }
}

static int64_t sys_execve(const char *pathname, char *const argv[], char *const envp[]) {
    if (!pathname)
        return -1;

    char resolved_path[256];
    char path_copy[256];
    if (copy_string_from_user(path_copy, (uintptr_t)pathname, sizeof(path_copy)) < 0) return -14;
    vfs_resolve_path(path_copy, resolved_path, sizeof(resolved_path));

    vfs_node_t *file = vfs_lookup(resolved_path);
    if (!file)
        return -1;

    /* Check execute permission */
    if (vfs_check_permission(file, VFS_EXEC) != 0) {
        return -1; /* EACCES: Execute permission denied */
    }

    process_t *proc = sched_get_current_process();
    thread_t *t = sched_get_current_thread();
    if (!proc || !t)
        return -1;

    const char **strings = kmalloc((ELF_MAX_ARGS + ELF_MAX_ENVS) * sizeof(*strings));
    char *scratch = kmalloc(ELF_STRING_BYTES + 1);
    if (!strings || !scratch) {
        kfree(strings);
        kfree(scratch);
        return -12;
    }
    bool setuid = file->permissions & 04000;
    bool setgid = file->permissions & 02000;
    elf_startup_t startup = {
        .path = path_copy, .argv = strings, .envp = strings + ELF_MAX_ARGS,
        .uid = proc->uid, .euid = setuid ? file->uid : proc->euid,
        .gid = proc->gid, .egid = setgid ? file->gid : proc->egid
    };
    size_t budget = ELF_INITIAL_STACK_BYTES;
    int rc = exec_copy_vector(argv, strings, ELF_MAX_ARGS, &startup.argc, scratch, &budget);
    if (!rc) rc = exec_copy_vector(envp, strings + ELF_MAX_ARGS, ELF_MAX_ENVS,
                                   &startup.envc, scratch, &budget);
    kfree(scratch);

    pagemap_t *new_map = NULL;
    elf_exec_info_t elf_info;
    if (!rc) {
        new_map = vmm_create_address_space();
        if (!new_map) rc = -12;
        else {
            rc = elf_load_binary_info(file, new_map, &elf_info);
            if (!rc) rc = elf_build_initial_stack(new_map, &elf_info, &startup);
        }
    }
    for (size_t i = 0; i < startup.argc; i++) kfree((void *)startup.argv[i]);
    for (size_t i = 0; i < startup.envc; i++) kfree((void *)startup.envp[i]);
    kfree(strings);
    if (rc) {
        if (new_map) vmm_destroy_address_space(new_map);
        return rc;
    }

    pagemap_t *old_map = proc->pagemap;
    proc->pagemap = new_map;
    proc->brk_start = elf_info.brk_start;
    proc->brk_current = proc->brk_start;
    proc->mmap_current = 0x0000600000000000ULL;
    strncpy(proc->name, resolved_path, sizeof(proc->name) - 1);
    thread_t *exec_thread = sched_get_current_thread();
    if (exec_thread) {
        exec_thread->name[0] = '\0';
        /* Old address space is gone: user pointers from rseq/robust would
         * dangle, so drop the registrations (the new image re-registers). */
        exec_thread->robust_head = 0;
        exec_thread->robust_len = 0;
        exec_thread->rseq_ptr = 0;
        exec_thread->rseq_len = 0;
        exec_thread->rseq_flags = 0;
        exec_thread->rseq_sig = 0;
        exec_thread->clear_child_tid = 0;
    }
    vmm_switch_address_space(new_map);
    vfs_release_mappings(proc);
    memfd_process_exit(proc);
    shm_process_exit(proc);
    vmm_destroy_address_space(old_map);

    /* A successful exec releases a vfork parent blocked in sys_vfork. */
    process_release_vfork(proc);

    /* Close all FD_CLOEXEC file descriptors */
    for (int i = 0; i < MAX_FD; i++) {
        if (proc->fds[i] && proc->fd_cloexec[i]) {
            sys_close(i);
        }
    }

    /* Handle SUID and SGID execution bits */
    if (setuid) {
        proc->euid = startup.euid;
        proc->suid = startup.euid;
    }
    if (setgid) {
        proc->egid = startup.egid;
        proc->sgid = startup.egid;
    }
    proc->dumpable = (proc->euid == proc->uid && proc->egid == proc->gid);

    t->user_entry = elf_info.entry;
    t->user_stack = elf_info.user_stack;

    /* Jump directly into new executable in Ring 3 */
    vfs_release_lookups(exec_thread);
    process_exec_signals();
    process_check_signals();
    arch_enter_user_mode(elf_info.entry, elf_info.user_stack);
    return 0;
}

static int64_t sys_sysinfo(struct sysinfo *info) {
    if (!info)
        return -22;
    struct sysinfo kinfo;
    memset(&kinfo, 0, sizeof(struct sysinfo));
    uint32_t freq = pit_get_frequency();
    kinfo.uptime = (long)(pit_get_ticks() / (freq ? freq : 1000));
    kinfo.totalram = pmm_get_total_memory();
    kinfo.freeram = pmm_get_free_memory();
    kinfo.bufferram = 64 * 4096;
    kinfo.mem_unit = 1;

    proc_info_t procs[64];
    kinfo.procs = (unsigned short)process_get_list(procs, 64);
    if (!put_user_buffer(info, &kinfo, sizeof(struct sysinfo)))
        return -14; /* -EFAULT */
    return 0;
}

static int64_t statfs_node(vfs_node_t *node, struct statfs *buf) {
    struct statfs kbuf;
    if (!node) return -2;
    int rc = vfs_statfs(node, &kbuf);
    if (rc) return rc;
    return copy_to_user((uintptr_t)buf, &kbuf, sizeof(kbuf)) ? 0 : -14;
}

static int64_t sys_statfs(const char *path, struct statfs *buf) {
    char kpath[256];
    if (copy_string_from_user(kpath, (uintptr_t)path, sizeof(kpath)) < 0) return -14;
    if (!kpath[0]) return -2;
    return statfs_node(vfs_lookup(kpath), buf);
}

static int64_t sys_fstatfs(int fd, struct statfs *buf) {
    process_t *proc = sched_get_current_process();
    if (!proc || fd < 0 || fd >= MAX_FD || !proc->fds[fd]) return -9;
    return statfs_node(proc->fds[fd]->node, buf);
}

static int64_t sys_getprocs(proc_info_t *buf, size_t max_count) {
    if (!buf || max_count == 0)
        return -22;
    size_t count = (max_count > 128) ? 128 : max_count;
    proc_info_t *kprocs = (proc_info_t *)kmalloc(count * sizeof(proc_info_t));
    if (!kprocs)
        return -12; /* -ENOMEM */
    int n = process_get_list(kprocs, count);
    if (n > 0) {
        if (!put_user_buffer(buf, kprocs, n * sizeof(proc_info_t))) {
            kfree(kprocs);
            return -14; /* -EFAULT */
        }
    }
    kfree(kprocs);
    return (int64_t)n;
}

static int64_t sys_unlink(const char *pathname) {
    if (!pathname)
        return -22;
    char kpath[256];
    if (!get_user_string(kpath, pathname, sizeof(kpath)))
        return -14; /* -EFAULT */
    return (int64_t)vfs_unlink(kpath);
}

static int64_t positioned_io(int fd, void *buf, size_t count, off_t offset, bool write) {
    if (count == 0)
        return 0;
    if (offset < 0)
        return -22;
    if (!user_buffer(buf, count, !write))
        return -14; /* EFAULT */
    file_descriptor_t *file = fd_get(sched_get_current_process(), fd);
    if (!file) return -9;
    vfs_node_t *node = file->node;
    ssize_t rc = -9;
    if (node && node->ops && (write ? !!node->ops->write : !!node->ops->read)) {
        if (node->flags == VFS_TYPE_BLOCKDEVICE || vfs_managed_node(node))
            rc = block_user_io(file, (uintptr_t)buf, count, offset, write, false);
        else if (write) rc = node->ops->write(node, offset, count, buf);
        else rc = node->ops->read(node, offset, count, buf);
        if (write && rc > 0 && node->flags == VFS_TYPE_FILE) vfs_notify_change(file->open_path, IN_MODIFY);
    }
    fd_release(file);
    return rc;
}

static int64_t sys_pread64(int fd, void *buf, size_t count, off_t offset) {
    return positioned_io(fd, buf, count, offset, false);
}

static int64_t sys_pwrite64(int fd, const void *buf, size_t count, off_t offset) {
    return positioned_io(fd, (void *)buf, count, offset, true);
}

struct iovec_k {
    void *iov_base;
    size_t iov_len;
};

static int64_t sys_readv(int fd, const struct iovec_k *iov, int iovcnt) {
    if (!iov || iovcnt <= 0)
        return 0;
    if (iovcnt > 128)
        return -22; /* -EINVAL */
    struct iovec_k kiov[128];
    if (!get_user_buffer(kiov, iov, iovcnt * sizeof(struct iovec_k)))
        return -14; /* -EFAULT */
    int64_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (!kiov[i].iov_base || kiov[i].iov_len == 0)
            continue;
        int64_t r = sys_read(fd, kiov[i].iov_base, kiov[i].iov_len);
        if (r < 0)
            return (total > 0) ? total : r;
        total += r;
        if ((size_t)r < kiov[i].iov_len)
            break;
    }
    return total;
}

/* Pin one open description and snapshot one offset for the entire vector.
 * Calling sys_write for each element would let a valid prefix reach the ESP
 * before discovering that a later element crosses its end. */
static ssize_t block_writev(file_descriptor_t *file, const struct iovec_k *iov, int count) {
    off_t start = file->offset;
    size_t length = 0;
    for (int i = 0; i < count; ++i) {
        if (iov[i].iov_len > INT64_MAX - length) return -22;
        length += iov[i].iov_len;
    }
    if (!length) return 0;
    int rc = block_file_write_begin(file, start, length);
    if (rc) return rc;
    ssize_t done = 0;
    for (int i = 0; i < count; ++i) {
        size_t n = iov[i].iov_len;
        if (!n) continue;
        ssize_t bytes = staged_user_io(file, (uintptr_t)iov[i].iov_base, n, start + done, true, false);
        if (bytes < 0) {
            if (!done) done = bytes;
            break;
        }
        done += bytes;
        if ((size_t)bytes < n) break;
    }
    if (done > 0) file->offset = start + done;
    block_file_write_end(file);
    return done;
}

static int64_t sys_writev(int fd, const struct iovec_k *iov, int iovcnt) {
    if (!iov || iovcnt <= 0)
        return 0;
    if (iovcnt > 128)
        return -22; /* -EINVAL */
    struct iovec_k kiov[128];
    if (!get_user_buffer(kiov, iov, iovcnt * sizeof(struct iovec_k)))
        return -14; /* -EFAULT */
    file_descriptor_t *file = fd_get(sched_get_current_process(), fd);
    if (file && file->node && file->node->flags == VFS_TYPE_BLOCKDEVICE) {
        ssize_t result = block_writev(file, kiov, iovcnt);
        fd_release(file);
        return result;
    }
    if (file) fd_release(file);
    int64_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (!kiov[i].iov_base || kiov[i].iov_len == 0)
            continue;
        int64_t r = sys_write(fd, kiov[i].iov_base, kiov[i].iov_len);
        if (r < 0)
            return (total > 0) ? total : r;
        total += r;
        if ((size_t)r < kiov[i].iov_len)
            break;
    }
    return total;
}


static int64_t sys_mprotect(void *addr, size_t len, int prot) {
    process_t *proc = sched_get_current_process();
    if (!proc || ((uintptr_t)addr & (PAGE_SIZE - 1)) ||
        (prot & ~7) || !vmm_user_range((uintptr_t)addr, len))
        return -22;
    if (len == 0)
        return 0;
    int mret = memfd_mprotect(proc, (uintptr_t)addr, ALIGN_UP(len, PAGE_SIZE), prot);
    if (mret < 0)
        return mret;
    return vmm_set_range_flags(proc->pagemap, (uintptr_t)addr, len, user_protection(prot)) ? 0 : -12;
}

struct tms_k {
    int64_t tms_utime;
    int64_t tms_stime;
    int64_t tms_cutime;
    int64_t tms_cstime;
};

static int64_t sys_times(struct tms_k *buf) {
    uint64_t ticks = pit_get_ticks();
    if (buf) {
        process_t *proc = sched_get_current_process();
        struct tms_k ktms = {0};
        if (proc) {
            /* 100 Hz timer tick = 10,000,000 ns per tick */
            uint64_t proc_ticks = proc->cpu_time_ns / 10000000ULL;
            ktms.tms_utime = (int64_t)(proc_ticks * 3 / 4);
            ktms.tms_stime = (int64_t)(proc_ticks / 4);
        }
        if (!put_user_buffer(buf, &ktms, sizeof(struct tms_k)))
            return -14; /* -EFAULT */
    }
    return (int64_t)ticks;
}

struct rusage_kernel {
    struct timeval_kernel ru_utime;
    struct timeval_kernel ru_stime;
    int64_t ru_maxrss;
    int64_t ru_ixrss;
    int64_t ru_idrss;
    int64_t ru_isrss;
    int64_t ru_minflt;
    int64_t ru_majflt;
    int64_t ru_nswap;
    int64_t ru_inblock;
    int64_t ru_oublock;
    int64_t ru_msgsnd;
    int64_t ru_msgrcv;
    int64_t ru_nsignals;
    int64_t ru_nvcsw;
    int64_t ru_nivcsw;
};

static int64_t sys_getrlimit(int resource, struct rlimit_k *rlim) {
    if (!rlim)
        return -14; /* -EFAULT */
    if (resource < 0 || resource >= RLIM_NLIMITS)
        return -22; /* -EINVAL */

    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;

    struct rlimit_k krlim = proc->rlimits[resource];
    if (!put_user_buffer(rlim, &krlim, sizeof(struct rlimit_k)))
        return -14; /* -EFAULT */
    return 0;
}

static int64_t sys_setrlimit(int resource, const struct rlimit_k *rlim) {
    if (!rlim)
        return -14; /* -EFAULT */
    if (resource < 0 || resource >= RLIM_NLIMITS)
        return -22; /* -EINVAL */

    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;

    struct rlimit_k krlim;
    if (!get_user_buffer(&krlim, rlim, sizeof(struct rlimit_k)))
        return -14; /* -EFAULT */

    if (krlim.rlim_cur > krlim.rlim_max)
        return -22; /* -EINVAL: soft limit cannot exceed hard limit */

    /* Only root can raise hard limit */
    if (krlim.rlim_max > proc->rlimits[resource].rlim_max && proc->euid != 0)
        return -1; /* -EPERM */

    proc->rlimits[resource] = krlim;
    return 0;
}

static int64_t sys_getrusage(int who, void *usage) {
    if (!usage)
        return -14; /* -EFAULT */
    if (who != 0 /* RUSAGE_SELF */ && who != -1 /* RUSAGE_CHILDREN */)
        return -22; /* -EINVAL */

    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;

    struct rusage_kernel kru;
    memset(&kru, 0, sizeof(kru));

    /* CPU time */
    uint64_t utime_us = (proc->cpu_time_ns * 3 / 4) / 1000;
    uint64_t stime_us = (proc->cpu_time_ns * 1 / 4) / 1000;
    kru.ru_utime.tv_sec = utime_us / 1000000;
    kru.ru_utime.tv_usec = utime_us % 1000000;
    kru.ru_stime.tv_sec = stime_us / 1000000;
    kru.ru_stime.tv_usec = stime_us % 1000000;

    /* Approximate Resident Set Size in KiB */
    uint64_t heap_kib = (proc->brk_current > proc->brk_start) ?
                        (proc->brk_current - proc->brk_start) / 1024 : 0;
    kru.ru_maxrss = (int64_t)(heap_kib + 8192); /* heap + stack (8 MiB) */
    kru.ru_minflt = (int64_t)proc->minflt;
    kru.ru_majflt = (int64_t)proc->majflt;
    kru.ru_nvcsw = (int64_t)proc->nvcsw;
    kru.ru_nivcsw = (int64_t)proc->nivcsw;

    if (!put_user_buffer(usage, &kru, sizeof(kru)))
        return -14; /* -EFAULT */
    return 0;
}

static int64_t sys_alarm(unsigned int seconds) {
    process_t *proc = sched_get_current_process();
    if (!proc)
        return 0;
    uint64_t cur = pit_get_ticks();
    uint32_t freq = pit_get_frequency();
    if (freq == 0)
        freq = 1000;
    uint64_t old = 0;
    if (proc->alarm_ticks > cur) {
        old = (proc->alarm_ticks - cur) / freq;
    }
    proc->alarm_ticks = seconds ? (cur + (uint64_t)seconds * freq) : 0;
    return (int64_t)old;
}

static int64_t sys_clock_getres(int clk_id, struct timespec_kernel *res) {
    if (!res)
        return -14; /* -EFAULT */

    struct timespec_kernel kres;
    kres.tv_sec = 0;

    extern uint64_t g_tsc_freq_hz;
    if (clk_id == 0) { /* CLOCK_REALTIME */
        uint32_t freq = pit_get_frequency();
        kres.tv_nsec = freq ? (1000000000ULL / freq) : 1000000;
    } else if (clk_id == 1 || clk_id == 4) { /* CLOCK_MONOTONIC / CLOCK_MONOTONIC_RAW */
        kres.tv_nsec = g_tsc_freq_hz ? (1000000000ULL / g_tsc_freq_hz) : 1;
        if (kres.tv_nsec == 0) kres.tv_nsec = 1;
    } else if (clk_id == 2 || clk_id == 3) { /* CLOCK_PROCESS_CPUTIME_ID / CLOCK_THREAD_CPUTIME_ID */
        kres.tv_nsec = 1;
    } else {
        return -22; /* -EINVAL */
    }

    if (!put_user_buffer(res, &kres, sizeof(kres)))
        return -14; /* -EFAULT */
    return 0;
}

static int64_t sys_clock_settime(int clk_id, const struct timespec_kernel *tp) {
    if (!tp)
        return -14; /* -EFAULT */

    process_t *proc = sched_get_current_process();
    if (!proc || proc->euid != 0)
        return -1; /* -EPERM */

    if (clk_id != 0) { /* Only CLOCK_REALTIME is settable */
        return -22; /* -EINVAL */
    }

    struct timespec_kernel ktp;
    if (!get_user_buffer(&ktp, tp, sizeof(ktp)))
        return -14; /* -EFAULT */

    return 0;
}

#define AT_FDCWD -100

static void build_at_path(int dirfd, const char *pathname, char *out, size_t out_len) {
    if (!pathname || !out || out_len == 0) {
        if (out && out_len > 0) out[0] = '\0';
        return;
    }
    char kname[256];
    if (!get_user_string(kname, pathname, sizeof(kname))) {
        out[0] = '\0';
        return;
    }
    if (kname[0] == '/') {
        strncpy(out, kname, out_len - 1);
        out[out_len - 1] = '\0';
        return;
    }
    process_t *proc = sched_get_current_process();
    if (dirfd == AT_FDCWD || !proc || dirfd < 0 || dirfd >= MAX_FD || !proc->fds[dirfd]) {
        vfs_resolve_path(kname, out, out_len);
        return;
    }
    vfs_node_t *dir_node = proc->fds[dirfd]->node;
    if (dir_node && dir_node->flags == VFS_TYPE_DIRECTORY) {
        const char *base = proc->fds[dirfd]->open_path;
        ksnprintf(out, out_len, "/%s/%s", base ? base : dir_node->name, kname);
        char norm[256];
        vfs_normalize_path(out, norm, sizeof(norm));
        strncpy(out, norm, out_len - 1);
        out[out_len - 1] = '\0';
    } else {
        vfs_resolve_path(kname, out, out_len);
    }
}

static int64_t sys_openat(int dirfd, const char *pathname, int flags, mode_t mode) {
    char full[256];
    /* Exclusive sibling creation must not follow a recycled open_path. Keep
     * the directory alive until create_pinned has returned the new inode. */
    if (dirfd != AT_FDCWD && (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
        char leaf[256];
        if (copy_string_from_user(leaf, (uintptr_t)pathname, sizeof(leaf)) < 0) return -14;
        if (*leaf && !strchr(leaf, '/') && strcmp(leaf, ".") && strcmp(leaf, "..")) {
            file_descriptor_t *dir = fd_get(sched_get_current_process(), dirfd);
            if (!dir) return -9;
            int64_t rc = -20;
            if (dir->node && dir->node->flags == VFS_TYPE_DIRECTORY && dir->open_path) {
                rc = -36;
                if (strlen(dir->open_path) + strlen(leaf) + 2 <= sizeof(full)) {
                    ksnprintf(full, sizeof(full), "%s/%s", dir->open_path, leaf);
                    rc = open_path(full, flags, mode, dir->node);
                }
            }
            fd_release(dir);
            return rc;
        }
    }
    build_at_path(dirfd, pathname, full, sizeof(full));
    if (full[0] == '\0')
        return -14; /* -EFAULT */
    return open_path(full, flags, mode, NULL);
}

static int64_t sys_mkdirat(int dirfd, const char *pathname, mode_t mode) {
    char full[256];
    if (dirfd != AT_FDCWD) {
        char leaf[256];
        ssize_t len = copy_string_from_user(leaf, (uintptr_t)pathname, sizeof(leaf));
        if (len < 0) return -14;
        if (!len) return -2;
        if (!strchr(leaf, '/') && strcmp(leaf, ".") && strcmp(leaf, "..")) {
            /* As for exclusive openat, never redirect creation to a recycled
             * open_path. Keep the original node pinned through the mutation. */
            process_t *proc = sched_get_current_process();
            file_descriptor_t *dir = fd_get(proc, dirfd);
            if (!dir) return -9;
            vfs_node_t *parent = dir->node;
            int rc;
            if (!parent || parent->flags != VFS_TYPE_DIRECTORY) rc = -20;
            else if (!dir->open_path || vfs_lookup(dir->open_path) != parent) rc = -11;
            else if ((size_t)len >= sizeof(parent->name) ||
                     strlen(dir->open_path) + len + (strcmp(dir->open_path, "/") != 0) >= sizeof(full)) rc = -36;
            else if (vfs_check_permission(parent, VFS_WRITE | VFS_EXEC)) rc = -13;
            else if (vfs_readonly(parent)) rc = -30;
            else if (!parent->ops || !parent->ops->mkdir) rc = -1;
            else if (parent->ops->finddir && parent->ops->finddir(parent, leaf)) rc = -17;
            else {
                rc = parent->ops->mkdir(parent, leaf, mode & ~proc->umask);
                if (!rc) inotify_emit(dir->open_path, leaf, IN_CREATE | IN_ISDIR, 0);
            }
            fd_release(dir);
            return rc;
        }
    }
    build_at_path(dirfd, pathname, full, sizeof(full));
    if (full[0] == '\0')
        return -14; /* -EFAULT */
    return sys_mkdir(full, mode);
}

static int64_t sys_mknodat(int dirfd, const char *pathname, mode_t mode, dev_t dev) {
    char full[256];
    build_at_path(dirfd, pathname, full, sizeof(full));
    if (full[0] == '\0')
        return -14; /* -EFAULT */
    return vfs_mknod(full, mode, dev);
}

static int64_t sys_mknod(const char *pathname, mode_t mode, dev_t dev) {
    return sys_mknodat(-100 /* AT_FDCWD */, pathname, mode, dev);
}

static int64_t sys_fsync(int fd) {
    file_descriptor_t *f = fd_get(sched_get_current_process(), fd);
    if (!f) return -9;
    /* In-memory files have no backing device to flush. */
    int rc = f->node ? 0 : -9;
    if (f->node && f->node->ops && f->node->ops->fsync)
        rc = f->node->ops->fsync(f->node);
    fd_release(f);
    return rc;
}

static int64_t sys_fdatasync(int fd) {
    return sys_fsync(fd);
}

static int64_t sys_flock(int fd, int operation) {
    process_t *proc = sched_get_current_process();
    thread_t *self = sched_get_current_thread();
    file_descriptor_t *file = fd_get(proc, fd);
    if (!file) return -9;
    int op = operation & ~4;
    int rc = -22;
    if (file->node && (op == 1 || op == 2 || op == 8)) {
        rc = fd_try_flock(file, op) ? 0 : -11;
        while (rc == -11 && !(operation & 4)) {
            uint32_t pending = proc->pending_signals | (self ? self->thread_pending : 0);
            if (pending & ~(self ? self->blocked_signals : 0)) {
                rc = -4;
                break;
            }
            thread_sleep(2);
            if (fd_try_flock(file, op)) rc = 0;
        }
    }
    fd_release(file);
    return rc;
}

static int64_t sys_unlinkat(int dirfd, const char *pathname, int flags) {
    char full[256];
    build_at_path(dirfd, pathname, full, sizeof(full));
    if (full[0] == '\0')
        return -14; /* -EFAULT */
    if (flags & 0x200) { /* AT_REMOVEDIR */
        return sys_rmdir(full);
    }
    return sys_unlink(full);
}

static int64_t sys_newfstatat(int dirfd, const char *pathname, struct stat *buf, int flags) {
    char full[256];
    build_at_path(dirfd, pathname, full, sizeof(full));
    if (full[0] == '\0')
        return -14; /* -EFAULT */
    if (flags & 0x100) { /* AT_SYMLINK_NOFOLLOW */
        return sys_lstat(full, buf);
    }
    return sys_stat(full, buf);
}

static int64_t sys_faccessat(int dirfd, const char *pathname, int mode, int flags) {
    (void)flags;
    char full[256];
    build_at_path(dirfd, pathname, full, sizeof(full));
    if (full[0] == '\0')
        return -14; /* -EFAULT */
    return sys_access(full, mode);
}

static int64_t sys_readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz) {
    char full[256];
    build_at_path(dirfd, pathname, full, sizeof(full));
    if (full[0] == '\0')
        return -14; /* -EFAULT */
    return sys_readlink(full, buf, bufsiz);
}

static int64_t sys_fchmodat(int dirfd, const char *pathname, mode_t mode, int flags) {
    (void)flags;
    char full[256];
    build_at_path(dirfd, pathname, full, sizeof(full));
    if (full[0] == '\0')
        return -14; /* -EFAULT */
    return sys_chmod(full, mode);
}

static int64_t sys_fchownat(int dirfd, const char *pathname, uid_t uid, gid_t gid, int flags) {
    (void)flags;
    char full[256];
    build_at_path(dirfd, pathname, full, sizeof(full));
    if (full[0] == '\0')
        return -14; /* -EFAULT */
    return sys_chown(full, uid, gid);
}

static int64_t sys_lseek(int fd, off_t offset, int whence) {
    process_t *proc = sched_get_current_process();
    if (!proc || fd < 0 || fd >= MAX_FD)
        return -1;
    if (!proc->fds[fd] || !proc->fds[fd]->node)
        return -1;

    vfs_node_t *node = proc->fds[fd]->node;
    off_t new_offset = 0;

    switch (whence) {
    case 0: /* SEEK_SET */
        new_offset = offset;
        break;
    case 1: /* SEEK_CUR */
        new_offset = (off_t)proc->fds[fd]->offset + offset;
        break;
    case 2: /* SEEK_END */
        new_offset = (off_t)node->length + offset;
        break;
    default:
        return -1;
    }

    if (new_offset < 0)
        return -1;
    proc->fds[fd]->offset = (size_t)new_offset;
    return new_offset;
}

static int64_t sys_ioctl(int fd, unsigned long request, void *argp) {
    if (fd < 0 || fd >= MAX_FD)
        return -9; /* -EBADF */

    process_t *proc = sched_get_current_process();
    file_descriptor_t *file = fd_get(proc, fd);
    if (file) {
        vfs_node_t *node = file->node;
        int64_t rc = node ? -25 : -9;
        if (request == SZPONT_BLK_RESERVE)
            rc = proc->euid ? -1 : block_reserve(file);
        else if (request == SZPONT_BLK_RESERVE_REPLACE)
            rc = proc->euid ? -1 : block_reserve_replace(file);
        else if (request == SZPONT_BLK_RESERVE_LAYOUT) {
            struct szpont_blk_layout layout;
            if (proc->euid) rc = -1;
            else if (!copy_from_user(&layout, (uintptr_t)argp, sizeof(layout))) rc = -14;
            else rc = block_reserve_layout(file, &layout);
        } else if (request == SZPONT_BLK_RESERVE_ESP_REPAIR) {
            struct szpont_blk_esp_repair pin;
            if (proc->euid) rc = -1;
            else if (!copy_from_user(&pin, (uintptr_t)argp, sizeof(pin))) rc = -14;
            else rc = block_reserve_esp_repair(file, &pin);
        } else if (request == SZPONT_BLK_RESERVE_REINSTALL) {
            struct szpont_blk_reinstall pin;
            if (proc->euid) rc = -1;
            else if (!copy_from_user(&pin, (uintptr_t)argp, sizeof(pin))) rc = -14;
            else rc = block_reserve_reinstall(file, &pin);
        } else if (request == SZPONT_BLK_FRESH_DEPLOY || request == SZPONT_BLK_FRESH_START ||
                   request == SZPONT_BLK_FRESH_RECLAIM || request == SZPONT_BLK_RESERVE_RUNTIME ||
                   request == SZPONT_BLK_RESERVE_RUNTIME_ESP || request == SZPONT_BLK_FRESH_PREPARE) {
            struct szpont_blk_fresh pin;
            if (proc->euid) rc = -1;
            else if (!copy_from_user(&pin, (uintptr_t)argp, sizeof(pin))) rc = -14;
            else rc = block_fresh_transition(file, request, &pin);
        } else if (request == SZPONT_BLK_FRESH_COMMIT || request == SZPONT_BLK_FRESH_FINAL ||
                   request == SZPONT_BLK_FRESH_ESP || request == SZPONT_BLK_FRESH_PUBLISH ||
                   (request >= SZPONT_BLK_FRESH_RESUME && request <= SZPONT_BLK_FRESH_CLEANUP))
            rc = proc->euid ? -1 : block_fresh_transition(file, request, NULL);
        else if (request == SZPONT_BLK_REINSTALL_FORMAT || request == SZPONT_BLK_REINSTALL_DEPLOY ||
                   request == SZPONT_BLK_REINSTALL_FINAL || request == SZPONT_BLK_REINSTALL_CLEANUP ||
                   request == SZPONT_BLK_REINSTALL_ESP)
            rc = proc->euid ? -1 : block_reinstall_transition(file, request);
        else if (request == SZPONT_BLK_RESCAN_RESERVED)
            rc = block_rescan_reserved(file);
        else if (request == SZPONT_BLK_GET_RESERVED_INFO) {
            struct szpont_blk_reserved_info info;
            rc = block_get_reserved_info(file, &info);
            if (!rc && !copy_to_user((uintptr_t)argp, &info, sizeof(info))) rc = -14;
        } else if (node && node->ops && node->ops->file_ioctl)
            rc = node->ops->file_ioctl(file, request, argp);
        else if (node && node->ops && node->ops->ioctl)
            rc = node->ops->ioctl(node, request, (uintptr_t)argp);
        fd_release(file);
        return rc;
    }

    if (request == SZPONT_BLK_GET_RESERVED_INFO || request == SZPONT_BLK_RESCAN_RESERVED ||
        request == SZPONT_BLK_RESERVE_REPLACE || request == SZPONT_BLK_RESERVE_LAYOUT ||
        request == SZPONT_BLK_RESERVE_ESP_REPAIR ||
        (request >= SZPONT_BLK_RESERVE_REINSTALL && request <= SZPONT_BLK_FRESH_PREPARE)) return -9;
    if (fd == 0 || fd == 1 || fd == 2) {
        return tty_ioctl(request, argp, false);
    }

    return -9; /* -EBADF */
}

/* Both munmap and MAP_FIXED must revoke cached translations before dropping
 * the last backing-object reference to any BORROWED frame. */
static int unmap_user_range(process_t *proc, uintptr_t start, size_t span) {
    if (memfd_prepare_munmap(proc, start, span) || vfs_unmap_range(proc, start, span))
        return -12;
    for (size_t off = 0; off < span; off += PAGE_SIZE)
        if (!vmm_release_user_page(proc->pagemap, start + off))
            return -22;
    memfd_finish_munmap(proc, start, span);
    return 0;
}

static void *sys_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    process_t *proc = sched_get_current_process();
    bool fixed = flags & 0x10; /* MAP_FIXED */
    bool anonymous = flags & 0x20;
    if (!proc || length == 0 || length > VMM_USER_END - PAGE_SIZE ||
        (prot & ~7) || ((flags & 3) != 1 && (flags & 3) != 2) ||
        offset < 0 || ((uintptr_t)offset & (PAGE_SIZE - 1)))
        return (void *)-22;
    size_t span = ALIGN_UP(length, PAGE_SIZE);
    uintptr_t vaddr = (uintptr_t)addr;
    if ((fixed && (vaddr & (PAGE_SIZE - 1))) ||
        (vaddr && !vmm_user_range(vaddr, span)) || (fixed && !vaddr))
        return (void *)-22;
    vaddr = ALIGN_DOWN(vaddr, PAGE_SIZE);

    vfs_node_t *node = NULL;
    if (!anonymous) {
        if (fd < 0 || fd >= MAX_FD || !proc->fds[fd] || !proc->fds[fd]->node)
            return (void *)-9;
        node = proc->fds[fd]->node;
        if (!node->ops || (!node->ops->read && !node->ops->mmap))
            return (void *)-19;
        /* The generic mapper copies pages and has no writeback. Never claim
         * that stores to such a copy modify a versioned regular file. */
        if (node->ops->version && !node->ops->mmap && (flags & 1) && (prot & 2))
            return (void *)-95;
    }
    if (!proc->mmap_current)
        proc->mmap_current = 0x0000600000000000ULL;
    if (!vaddr)
        vaddr = proc->mmap_current;
    /* A non-fixed address is a hint: never overwrite an existing mapping. */
    if (!fixed) {
        for (;;) {
            if (!vmm_user_range(vaddr, span))
                return (void *)-12;
            bool available = true;
            for (size_t off = 0; off < span; off += PAGE_SIZE) {
                if (vmm_virt_to_phys(proc->pagemap, vaddr + off)) {
                    vaddr += off + PAGE_SIZE;
                    available = false;
                    break;
                }
            }
            if (available)
                break;
        }
    }
    if (!vmm_user_range(vaddr, span))
        return (void *)-12;

    if (fixed) {
        int result = unmap_user_range(proc, vaddr, span);
        if (result < 0)
            return (void *)(intptr_t)result;
    }

    if (node && node->ops->mmap) {
        void *out = NULL;
        int result = node->ops->mmap(node, (void *)vaddr, length, prot, flags, offset, &out);
        if (result < 0)
            return (void *)(intptr_t)result;
        if (!vmm_set_range_flags(proc->pagemap, (uintptr_t)out, span, user_protection(prot)))
            return (void *)-12;
        if (vaddr + span > proc->mmap_current)
            proc->mmap_current = vaddr + span;
        return out;
    }

    size_t mapped = 0;
    for (; mapped < span; mapped += PAGE_SIZE) {
        uintptr_t phys = pmm_alloc_page();
        if (!phys)
            goto fail;
        memset(PHYS_TO_VIRT(phys), 0, PAGE_SIZE);
        if (node && (size_t)offset < node->length && mapped < node->length - (size_t)offset) {
            size_t count = MIN(PAGE_SIZE, length - mapped);
            count = MIN(count, node->length - (size_t)offset - mapped);
            ssize_t n = node->ops->read(node, offset + mapped, count, PHYS_TO_VIRT(phys));
            if (n < 0) {
                pmm_free_page(phys);
                goto fail;
            }
        }
        if (!vmm_map_page(proc->pagemap, vaddr + mapped, phys, user_protection(prot))) {
            pmm_free_page(phys);
            goto fail;
        }
    }
    if (vfs_track_mapping(proc, node, vaddr, span)) goto fail;
    if (vaddr + span > proc->mmap_current)
        proc->mmap_current = vaddr + span;
    return (void *)vaddr;
fail:
    for (size_t off = 0; off < mapped; off += PAGE_SIZE)
        vmm_release_user_page(proc->pagemap, vaddr + off);
    return (void *)-12;
}

static int sys_munmap(void *addr, size_t length) {
    process_t *proc = sched_get_current_process();
    if (!proc || !length || ((uintptr_t)addr & (PAGE_SIZE - 1)) ||
        !vmm_user_range((uintptr_t)addr, length))
        return -22;
    return unmap_user_range(proc, (uintptr_t)addr, ALIGN_UP(length, PAGE_SIZE));
}

short vfs_poll_node(file_descriptor_t *fdesc, short events) {
    if (!fdesc || !fdesc->node)
        return 0;

    vfs_node_t *node = fdesc->node;
    if (node->ops && node->ops->poll)
        return node->ops->poll(fdesc, events);
    short revents = 0;

    if (node->flags == VFS_TYPE_SOCKET) {
        socket_t *sock = (socket_t *)node->device_data;
        if (sock) {
            if (sock->domain == AF_UNIX) {
                if (sock->state == SS_LISTENING) {
                    if ((events & (0x0001 /* POLLIN */ | 0x0040 /* POLLRDNORM */ | 0x0080 /* POLLRDBAND */)) &&
                        sock->accept_count > 0) {
                        revents |= (events & (0x0001 | 0x0040 | 0x0080));
                    }
                    if (sock->state == SS_CLOSED) {
                        revents |= (POLLERR | 0x0010 /* POLLHUP */);
                    }
                } else {
                    if ((events & (0x0001 /* POLLIN */ | 0x0040 /* POLLRDNORM */ | 0x0080 /* POLLRDBAND */)) &&
                        (sock->rx_len > 0 || sock->state == SS_CLOSED ||
                         (sock->state == SS_CONNECTED && (!sock->peer || sock->peer->state == SS_CLOSED)))) {
                        revents |= (events & (0x0001 | 0x0040 | 0x0080));
                    }
                    if (sock->state == SS_CLOSED ||
                        (sock->state == SS_CONNECTED && (!sock->peer || sock->peer->state == SS_CLOSED))) {
                        revents |= 0x0010 /* POLLHUP */;
                    }
                    if ((events & (0x0004 /* POLLOUT */ | 0x0100 /* POLLWRNORM */ | 0x0200 /* POLLWRBAND */)) &&
                        sock->state == SS_CONNECTED && sock->peer && sock->peer->state != SS_CLOSED &&
                        sock->peer->rx_len < SOCK_RX_BUF_SIZE) {
                        revents |= (events & (0x0004 | 0x0100 | 0x0200));
                    }
                }
            } else if (sock->type == SOCK_DGRAM || sock->type == SOCK_RAW) {
                if ((events & (0x0001 /* POLLIN */ | 0x0040 /* POLLRDNORM */ | 0x0080 /* POLLRDBAND */)) &&
                    (sock->dgram_count > 0 || sock->rx_len > 0)) {
                    revents |= (events & (0x0001 | 0x0040 | 0x0080));
                }
                if (events & (0x0004 /* POLLOUT */ | 0x0100 /* POLLWRNORM */ | 0x0200 /* POLLWRBAND */)) {
                    revents |= (events & (0x0004 | 0x0100 | 0x0200));
                }
            } else if (sock->type == SOCK_STREAM) {
                if ((events & (0x0001 /* POLLIN */ | 0x0040 /* POLLRDNORM */ | 0x0080 /* POLLRDBAND */)) &&
                    (sock->rx_len > 0 || sock->accept_count > 0 || sock->state == SS_CLOSED ||
                     sock->tcp_state == TCP_STATE_CLOSE_WAIT || sock->tcp_state == TCP_STATE_CLOSED)) {
                    revents |= (events & (0x0001 | 0x0040 | 0x0080));
                }
                if ((events & (0x0004 /* POLLOUT */ | 0x0100 /* POLLWRNORM */ | 0x0200 /* POLLWRBAND */)) &&
                    (sock->state == SS_CONNECTED || sock->tcp_state == TCP_STATE_ESTABLISHED)) {
                    revents |= (events & (0x0004 | 0x0100 | 0x0200));
                }
                if (sock->tcp_state == TCP_STATE_CLOSED && sock->state == SS_CONNECTING) {
                    revents |= (POLLERR | POLLHUP);
                }
            }
        }
    } else if (strncmp(node->name, "event", 5) == 0 && node->name[5] >= '0' && node->name[5] <= '9') {
        keyboard_poll_hardware();
        if ((events & POLLIN) && evdev_node_has_events(node))
            revents |= POLLIN;
    } else if (strcmp(node->name, "mice") == 0) {
        keyboard_poll_hardware();
        if ((events & POLLIN) && evdev_mice_has_data())
            revents |= POLLIN;
    } else if (strcmp(node->name, "psaux") == 0) {
        keyboard_poll_hardware();
        if ((events & POLLIN) && (ps2_mouse_has_packet() || evdev_mice_has_data()))
            revents |= POLLIN;
    } else if (strcmp(node->name, "mouse") == 0) {
        keyboard_poll_hardware();
        if ((events & POLLIN) && (mouse_has_event() || evdev_mouse_has_events()))
            revents |= POLLIN;
    } else if (strncmp(node->name, "ptmx", 4) == 0 || strncmp(node->name, "pts", 3) == 0 || pty_is_slave_node(node)) {
        if (strncmp(node->name, "ptmx", 4) == 0 && pty_node_is_hungup(node)) {
            revents |= (0x0010 /* POLLHUP */ | POLLIN);
        }
        if ((events & POLLIN) && pty_node_has_pollin(node))
            revents |= POLLIN;
        if ((events & POLLOUT) && pty_node_has_pollout(node))
            revents |= POLLOUT;
    } else if (node->flags == VFS_TYPE_PIPE && node->device_data) {
        pipe_chan_t *p = (pipe_chan_t *)node->device_data;
        if (fdesc->flags & O_WRONLY) {
            if ((events & (0x0004 /* POLLOUT */ | 0x0100 /* POLLWRNORM */)) &&
                p->count < PIPE_BUF_SIZE && p->readers > 0) {
                revents |= (events & (0x0004 | 0x0100));
            }
            if (p->readers <= 0) {
                revents |= (POLLERR | 0x0010 /* POLLHUP */);
            }
        } else {
            if ((events & (0x0001 /* POLLIN */ | 0x0040 /* POLLRDNORM */)) &&
                (p->count > 0 || p->writers == 0)) {
                revents |= (events & (0x0001 | 0x0040));
            }
            if (p->writers == 0) {
                revents |= 0x0010 /* POLLHUP */;
            }
        }
    } else if (node->flags == VFS_TYPE_FILE) {
        if ((events & POLLIN) && (fdesc->offset < (off_t)node->length))
            revents |= POLLIN;
        if (events & POLLOUT)
            revents |= POLLOUT;
    } else {
        if (events & POLLOUT)
            revents |= POLLOUT;
    }

    return revents;
}

static int kernel_sys_poll(struct pollfd *fds, unsigned int nfds, int timeout) {
    if (!fds || nfds == 0)
        return 0;
    process_t *proc = sched_get_current_process();
    if (!proc)
        return 0;
    int ready = 0;
    netif_poll_all();

    uint64_t start_tick = pit_get_ticks();
    uint32_t freq = pit_get_frequency();
    uint64_t timeout_ticks = (timeout > 0) ? ((uint64_t)timeout * freq + 999) / 1000 : 0;

    while (1) {
        if (process_exit_pending()) return -4;
        const void *wait_nodes[MAX_FD];
        size_t wait_count = 0;
        bool has_external = false;

        if (timeout != 0) {
            for (unsigned int i = 0; i < nfds; i++) {
                int fd = fds[i].fd;
                file_descriptor_t *file = fd_get(proc, fd);
                if (!file) continue;
                if (file->node) {
                    vfs_node_t *node = file->node;
                    if (wait_count < MAX_FD) {
                        wait_nodes[wait_count++] = node;
                    } else {
                        has_external = true;
                    }
                    /* COM1 has no RX interrupt, including when multiplexed onto the console. */
                    if (node->flags == VFS_TYPE_CHARDEVICE && (!node->ops || !node->ops->poll ||
                        !strcmp(node->name, "serial") || !strcmp(node->name, "console") || !strncmp(node->name, "tty", 3))) {
                        has_external = true;
                    } else if (node->flags == VFS_TYPE_SOCKET && node->device_data) {
                        socket_t *sk = (socket_t *)node->device_data;
                        if (sk->domain != AF_UNIX)
                            has_external = true;
                    }
                }
                /* Wait buckets only hash the address. Never pin across sleep. */
                fd_release(file);
            }
        }

        poll_wait_set_t wait_set;
        if (timeout != 0) {
            vfs_poll_prepare_nodes(wait_nodes, wait_count, &wait_set);
        }

        ready = 0;
        for (unsigned int i = 0; i < nfds; i++) {
            fds[i].revents = 0;
            int fd = fds[i].fd;
            if (fd < 0) continue;
            file_descriptor_t *file = fd_get(proc, fd);
            if (!file) {
                fds[i].revents = POLLNVAL;
                ready++;
                continue;
            }

            fds[i].revents = vfs_poll_node(file, fds[i].events);
            fd_release(file);
            if (fds[i].revents)
                ready++;
        }

        if (ready > 0 || timeout == 0) {
            if (timeout != 0)
                vfs_poll_finish(&wait_set, 0, false, false);
            break;
        }

        /* Return to the handler rather than immediately retrying a wait
         * rejected by the scheduler because a signal is pending. */
        thread_t *self = sched_get_current_thread();
        if ((proc->pending_signals | self->thread_pending) & ~self->blocked_signals) {
            vfs_poll_finish(&wait_set, 0, false, false);
            return -4; /* EINTR */
        }

        uint64_t now_tick = pit_get_ticks();
        if (timeout > 0 && (now_tick - start_tick) >= timeout_ticks) {
            vfs_poll_finish(&wait_set, 0, false, false);
            break;
        }

        if (has_external) {
            netif_poll_all();
            usb_poll();
            keyboard_poll_hardware();
        }

        uint64_t wait_ms = 0;
        bool has_wait_timeout = (timeout > 0) || has_external;
        if (timeout > 0) {
            uint64_t rem_ticks = timeout_ticks - (now_tick - start_tick);
            wait_ms = (rem_ticks * 1000 + freq - 1) / freq;
            if (wait_ms == 0)
                wait_ms = 1;
            if (has_external && wait_ms > 2)
                wait_ms = 2;
        } else if (has_external) {
            wait_ms = 2;
        }

        vfs_poll_finish(&wait_set, wait_ms, has_wait_timeout, true);
    }
    return ready;
}

typedef struct {
    uint64_t fds_bits[16]; /* 1024 descriptors */
} kernel_fd_set_t;

static int sys_poll(uintptr_t user_fds, unsigned int nfds, int timeout) {
    if (!nfds) return 0;
    if (nfds > MAX_FD) return -22;
    struct pollfd fds[MAX_FD];
    size_t bytes = nfds * sizeof(*fds);
    if (!copy_from_user(fds, user_fds, bytes)) return -14;
    int result = kernel_sys_poll(fds, nfds, timeout);
    if (result >= 0 && !copy_to_user(user_fds, fds, bytes)) return -14;
    return result;
}

static int64_t sys_select(int nfds, void *readfds, void *writefds, void *exceptfds, void *timeout) {
    if (nfds < 0 || nfds > 1024)
        return -22; /* -EINVAL */

    kernel_fd_set_t rfds, wfds, efds;
    memset(&rfds, 0, sizeof(rfds));
    memset(&wfds, 0, sizeof(wfds));
    memset(&efds, 0, sizeof(efds));

    size_t fds_bytes = ((nfds + 63) / 64) * sizeof(uint64_t);

    if (readfds && !get_user_buffer(&rfds, readfds, fds_bytes))
        return -14; /* -EFAULT */
    if (writefds && !get_user_buffer(&wfds, writefds, fds_bytes))
        return -14; /* -EFAULT */
    if (exceptfds && !get_user_buffer(&efds, exceptfds, fds_bytes))
        return -14; /* -EFAULT */

    int timeout_ms = -1;
    if (timeout) {
        struct timeval_kernel ktv;
        if (!get_user_buffer(&ktv, timeout, sizeof(ktv)))
            return -14; /* -EFAULT */
        timeout_ms = (int)(ktv.tv_sec * 1000 + ktv.tv_usec / 1000);
        if (timeout_ms < 0) timeout_ms = 0;
    }

    struct pollfd pfds[MAX_FD];
    int fd_map[MAX_FD];
    int poll_count = 0;

    for (int fd = 0; fd < nfds && poll_count < MAX_FD; fd++) {
        short events = 0;
        int word = fd / 64;
        uint64_t bit = 1ULL << (fd % 64);

        if (readfds && (rfds.fds_bits[word] & bit))
            events |= 0x0001; /* POLLIN */
        if (writefds && (wfds.fds_bits[word] & bit))
            events |= 0x0004; /* POLLOUT */
        if (exceptfds && (efds.fds_bits[word] & bit))
            events |= 0x0002; /* POLLPRI */

        if (events != 0) {
            pfds[poll_count].fd = fd;
            pfds[poll_count].events = events;
            pfds[poll_count].revents = 0;
            fd_map[poll_count] = fd;
            poll_count++;
        }
    }

    kernel_fd_set_t out_r, out_w, out_e;
    memset(&out_r, 0, sizeof(out_r));
    memset(&out_w, 0, sizeof(out_w));
    memset(&out_e, 0, sizeof(out_e));

    int ready_count = 0;
    if (poll_count > 0) {
        int pret = kernel_sys_poll(pfds, (unsigned int)poll_count, timeout_ms);
        if (pret < 0)
            return pret;

        for (int i = 0; i < poll_count; i++) {
            int fd = fd_map[i];
            int word = fd / 64;
            uint64_t bit = 1ULL << (fd % 64);

            if ((pfds[i].revents & (0x0001 | 0x0010 | 0x0008)) && readfds && (rfds.fds_bits[word] & bit)) {
                out_r.fds_bits[word] |= bit;
                ready_count++;
            }
            if ((pfds[i].revents & 0x0004) && writefds && (wfds.fds_bits[word] & bit)) {
                out_w.fds_bits[word] |= bit;
                ready_count++;
            }
            if ((pfds[i].revents & 0x0002) && exceptfds && (efds.fds_bits[word] & bit)) {
                out_e.fds_bits[word] |= bit;
                ready_count++;
            }
        }
    } else if (timeout_ms > 0) {
        thread_sleep((uint32_t)timeout_ms);
    }

    if (readfds && !put_user_buffer(readfds, &out_r, fds_bytes))
        return -14; /* -EFAULT */
    if (writefds && !put_user_buffer(writefds, &out_w, fds_bytes))
        return -14; /* -EFAULT */
    if (exceptfds && !put_user_buffer(exceptfds, &out_e, fds_bytes))
        return -14; /* -EFAULT */

    return ready_count;
}

static int64_t sys_gettimeofday(struct timeval_kernel *tv, void *tz) {
    (void)tz;
    if (tv) {
        struct timeval_kernel ktv;
        rtc_get_timeval(&ktv);
        if (!put_user_buffer(tv, &ktv, sizeof(struct timeval_kernel)))
            return -14; /* -EFAULT */
    }
    return 0;
}

static int64_t sys_clock_gettime(int clk_id, struct timespec_kernel *tp) {
    if (!tp)
        return -22; /* -EINVAL */

    struct timespec_kernel ktp;
    if (clk_id == 1 || clk_id == 4) { /* CLOCK_MONOTONIC / CLOCK_MONOTONIC_RAW */
        rtc_get_monotonic(&ktp);
    } else {
        /* CLOCK_REALTIME */
        rtc_get_timespec(&ktp);
    }

    if (!put_user_buffer(tp, &ktp, sizeof(struct timespec_kernel)))
        return -14; /* -EFAULT */
    return 0;
}

static int64_t sys_time(int64_t *tloc) {
    int64_t now = (int64_t)rtc_get_current_epoch();
    if (tloc) {
        if (!put_user_buffer(tloc, &now, sizeof(int64_t)))
            return -14; /* -EFAULT */
    }
    return now;
}

static int64_t sys_nanosleep(const struct timespec_kernel *req, struct timespec_kernel *rem) {
    if (!req)
        return -22; /* -EINVAL */

    struct timespec_kernel kreq;
    if (!get_user_buffer(&kreq, req, sizeof(struct timespec_kernel)))
        return -14; /* -EFAULT */

    uint64_t total_ms = (uint64_t)kreq.tv_sec * 1000 + (uint64_t)(kreq.tv_nsec / 1000000);
    if (total_ms == 0 && kreq.tv_nsec > 0) {
        total_ms = 1;
    }
    thread_sleep((uint32_t)total_ms);
    if (rem) {
        struct timespec_kernel krem = {0, 0};
        put_user_buffer(rem, &krem, sizeof(struct timespec_kernel));
    }
    return 0;
}

static int64_t sys_clock_nanosleep(int clock_id, int flags, const struct timespec_kernel *request, struct timespec_kernel *remain) {
    if (!request)
        return -14; /* -EFAULT */

    struct timespec_kernel kreq;
    if (!get_user_buffer(&kreq, request, sizeof(struct timespec_kernel)))
        return -14; /* -EFAULT */

    if (kreq.tv_nsec < 0 || kreq.tv_nsec >= 1000000000LL || kreq.tv_sec < 0)
        return -22; /* -EINVAL */

    if (clock_id != 0 && clock_id != 1 && clock_id != 7)
        return -22; /* -EINVAL */

    uint64_t sleep_ms = 0;
    if (flags & 1 /* TIMER_ABSTIME */) {
        uint64_t target_ns = (uint64_t)kreq.tv_sec * 1000000000ULL + (uint64_t)kreq.tv_nsec;
        uint64_t now_ns = 0;
        if (clock_id == 0) {
            struct timespec_kernel ts_real;
            rtc_get_timespec(&ts_real);
            now_ns = (uint64_t)ts_real.tv_sec * 1000000000ULL + (uint64_t)ts_real.tv_nsec;
        } else {
            now_ns = rtc_get_monotonic_ns();
        }

        if (target_ns <= now_ns) {
            return 0;
        }
        sleep_ms = (target_ns - now_ns) / 1000000ULL;
        if (sleep_ms == 0) sleep_ms = 1;
    } else {
        sleep_ms = (uint64_t)kreq.tv_sec * 1000ULL + (uint64_t)(kreq.tv_nsec / 1000000ULL);
        if (sleep_ms == 0 && kreq.tv_nsec > 0)
            sleep_ms = 1;
    }

    thread_sleep((uint32_t)sleep_ms);

    if (remain && !(flags & 1)) {
        struct timespec_kernel krem = {0, 0};
        put_user_buffer(remain, &krem, sizeof(struct timespec_kernel));
    }
    return 0;
}

static int64_t sys_shmget(key_t key, size_t size, int shmflg) {
    int shmid = 0;
    int ret = shm_get(key, size, shmflg, &shmid);
    if (ret < 0) return ret;
    return shmid;
}

static uint64_t sys_shmat_handler(int shmid, const void *shmaddr, int shmflg) {
    process_t *proc = sched_get_current_process();
    return (uint64_t)shm_at(shmid, shmaddr, shmflg, proc);
}

static int64_t sys_shmdt_handler(const void *shmaddr) {
    process_t *proc = sched_get_current_process();
    return shm_dt(shmaddr, proc);
}

static int64_t sys_shmctl_handler(int shmid, int cmd, struct shmid_ds *buf) {
    process_t *proc = sched_get_current_process();
    return shm_ctl(shmid, cmd, buf, proc);
}

static int64_t sys_memfd_create_handler(uintptr_t uname, unsigned int flags) {
    if (uname == 0)
        return -14; /* -EFAULT */
    char kname[250];
    if (copy_string_from_user(kname, uname, sizeof(kname)) < 0)
        return verify_user_read(uname, sizeof(kname)) ? -22 : -14; /* -EINVAL if >249B, else -EFAULT */

    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;

    vfs_node_t *node = NULL;
    int rc = memfd_create_node(kname, flags, &node);
    if (rc < 0)
        return rc;

    file_descriptor_t *fdesc = (file_descriptor_t *)kzalloc(sizeof(file_descriptor_t));
    if (!fdesc) {
        if (node->ops && node->ops->close)
            node->ops->close(node);
        return -12; /* -ENOMEM */
    }
    fdesc->node = node;
    fdesc->offset = 0;
    fdesc->flags = O_RDWR;
    fdesc->refcount = 1;

    for (int fd = 0; fd < MAX_FD; fd++) {
        if (!proc->fds[fd]) {
            proc->fds[fd] = fdesc;
            proc->fd_cloexec[fd] = (flags & MFD_CLOEXEC) != 0;
            return fd;
        }
    }

    fd_release(fdesc);
    return -24; /* -EMFILE */
}

static inline void check_fatal_signals(uint64_t sys_no) {
    if (sys_no == SYS_exit || sys_no == SYS_exit_group)
        return;
    process_check_signals();
    process_t *curr_proc = sched_get_current_process();
    if (!curr_proc)
        return;
    if (curr_proc->status == PROCESS_ZOMBIE) {
        process_exit(curr_proc->exit_code ? curr_proc->exit_code : 128);
    }
    uint32_t fatal_mask = (1U << SIGHUP) | (1U << SIGINT) | (1U << SIGQUIT) |
                          (1U << SIGKILL) | (1U << SIGTERM) | (1U << SIGSEGV) |
                          (1U << SIGILL);
    thread_t *curr_thread = sched_get_current_thread();
    uint32_t thread_mask = curr_thread ? curr_thread->blocked_signals : 0;
    uint32_t pending_fatal = curr_proc->pending_signals & fatal_mask & ~thread_mask;
    if (curr_thread)
        pending_fatal |= curr_thread->thread_pending & fatal_mask & ~thread_mask;
    if (pending_fatal) {
        for (int s = 1; s < 32; s++) {
            if (pending_fatal & (1U << s)) {
                if (curr_proc->signal_handlers[s] == SIG_DFL || s == SIGKILL) {
                    process_exit(128 + s);
                }
            }
        }
    }
}

static uint64_t syscall_dispatch_inner(uint64_t sys_no, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                       uint64_t a6) {
    (void)a6;

    switch (sys_no) {
    case SYS_read:
        return sys_read((int)a1, (void *)a2, (size_t)a3);
    case SYS_write:
        return sys_write((int)a1, (const void *)a2, (size_t)a3);
    case SYS_open:
        return sys_open((const char *)a1, (int)a2, (mode_t)a3);
    case SYS_close:
        return sys_close((int)a1);
    case SYS_stat:
        return sys_stat((const char *)a1, (struct stat *)a2);
    case SYS_fstat:
        return sys_fstat((int)a1, (struct stat *)a2);
    case SYS_lstat:
        return sys_lstat((const char *)a1, (struct stat *)a2);
    case SYS_poll:
        return sys_poll(a1, (unsigned int)a2, (int)a3);
    case SYS_lseek:
        return sys_lseek((int)a1, (off_t)a2, (int)a3);
    case SYS_mmap:
        return (uint64_t)sys_mmap((void *)a1, (size_t)a2, (int)a3, (int)a4, (int)a5, (off_t)a6);
    case SYS_mprotect:
        return sys_mprotect((void *)a1, (size_t)a2, (int)a3);
    case SYS_munmap:
        return sys_munmap((void *)a1, (size_t)a2);
    case SYS_brk:
        return sys_brk((uintptr_t)a1);
    case SYS_ioctl:
        return sys_ioctl((int)a1, (unsigned long)a2, (void *)a3);
    case SYS_pread64:
        return sys_pread64((int)a1, (void *)a2, (size_t)a3, (off_t)a4);
    case SYS_pwrite64:
        return sys_pwrite64((int)a1, (const void *)a2, (size_t)a3, (off_t)a4);
    case SYS_readv:
        return sys_readv((int)a1, (const struct iovec_k *)a2, (int)a3);
    case SYS_writev:
        return sys_writev((int)a1, (const struct iovec_k *)a2, (int)a3);
    case SYS_access:
        return sys_access((const char *)a1, (int)a2);
    case SYS_pipe:
        return sys_pipe((int *)a1);
    case SYS_select:
        return sys_select((int)a1, (void *)a2, (void *)a3, (void *)a4, (void *)a5);
    case SYS_shmget:
        return sys_shmget((key_t)a1, (size_t)a2, (int)a3);
    case SYS_shmat:
        return sys_shmat_handler((int)a1, (const void *)a2, (int)a3);
    case SYS_shmctl:
        return sys_shmctl_handler((int)a1, (int)a2, (struct shmid_ds *)a3);
    case SYS_shmdt:
        return sys_shmdt_handler((const void *)a1);
    case SYS_memfd_create:
        return sys_memfd_create_handler((uintptr_t)a1, (unsigned int)a2);
    case SYS_dup:
        return sys_dup((int)a1);
    case SYS_dup2:
        return sys_dup2((int)a1, (int)a2);
    case SYS_alarm:
        return sys_alarm((unsigned int)a1);
    case SYS_fcntl:
        return sys_fcntl((int)a1, (int)a2, (uint64_t)a3);
    case SYS_flock:
        return sys_flock((int)a1, (int)a2);
    case SYS_fsync:
        return sys_fsync((int)a1);
    case SYS_fdatasync:
        return sys_fdatasync((int)a1);
    case SYS_truncate:
        return sys_truncate((const char *)a1, (off_t)a2);
    case SYS_ftruncate:
        return sys_ftruncate((int)a1, (off_t)a2);
    case SYS_rename:
        return sys_rename((const char *)a1, (const char *)a2);
    case SYS_tree_op:
        return sys_tree_op(a1, a2, a3, a4, a5);
    case SYS_fversion:
        return sys_fversion((int)a1, a2);
    case SYS_publish_file:
        return sys_publish_file(a1, a2, (unsigned)a3, a4, a5);
    case SYS_renameat2:
        return sys_renameat2((const char *)a1, (const char *)a2, (unsigned)a3);
    case SYS_mkdir:
        return sys_mkdir((const char *)a1, (mode_t)a2);
    case SYS_rmdir:
        return sys_rmdir((const char *)a1);
    case SYS_creat:
        return sys_open((const char *)a1, O_CREAT | O_WRONLY | O_TRUNC, (mode_t)a2);
    case SYS_link:
        return sys_link((const char *)a1, (const char *)a2);
    case SYS_unlink:
        return sys_unlink((const char *)a1);
    case SYS_symlink:
        return sys_symlink((const char *)a1, (const char *)a2);
    case SYS_readlink:
        return sys_readlink((const char *)a1, (char *)a2, (size_t)a3);
    case SYS_chmod:
        return sys_chmod((const char *)a1, (mode_t)a2);
    case SYS_utimensat:
        if (a2) return -95; /* Only descriptor-based timestamp updates. */
        return a4 ? -22 : sys_futimens((int)a1, a3);
    case SYS_fchmod:
        return sys_fchmod((int)a1, (mode_t)a2);
    case SYS_chown:
        return sys_chown((const char *)a1, (uid_t)a2, (gid_t)a3);
    case SYS_fchown:
        return sys_fchown((int)a1, (uid_t)a2, (gid_t)a3);
    case SYS_umask:
        return sys_umask((mode_t)a1);
    case SYS_getrlimit:
        return sys_getrlimit((int)a1, (struct rlimit_k *)a2);
    case SYS_getrusage:
        return sys_getrusage((int)a1, (void *)a2);
    case SYS_times:
        return sys_times((struct tms_k *)a1);
    case SYS_setrlimit:
        return sys_setrlimit((int)a1, (const struct rlimit_k *)a2);
    case SYS_getpid:
        return sched_get_current_process() ? sched_get_current_process()->pid : 0;
    case SYS_getppid:
        return sched_get_current_process() ? sched_get_current_process()->ppid : 0;
    case SYS_getuid:
        return sched_get_current_process() ? sched_get_current_process()->uid : 0;
    case SYS_getgid:
        return sched_get_current_process() ? sched_get_current_process()->gid : 0;
    case SYS_geteuid:
        return sched_get_current_process() ? sched_get_current_process()->euid : 0;
    case SYS_getegid:
        return sched_get_current_process() ? sched_get_current_process()->egid : 0;
    case SYS_setuid:
        return sys_setuid((uid_t)a1);
    case SYS_setgid:
        return sys_setgid((gid_t)a1);
    case SYS_seteuid:
        return sys_seteuid((uid_t)a1);
    case SYS_setegid:
        return sys_setegid((gid_t)a1);
    case SYS_setreuid:
        return sys_setreuid((uid_t)a1, (uid_t)a2);
    case SYS_setregid:
        return sys_setregid((gid_t)a1, (gid_t)a2);
    case SYS_setresuid:
        return sys_setresuid((uid_t)a1, (uid_t)a2, (uid_t)a3);
    case SYS_getresuid:
        return sys_getresuid((uid_t *)a1, (uid_t *)a2, (uid_t *)a3);
    case SYS_setresgid:
        return sys_setresgid((gid_t)a1, (gid_t)a2, (gid_t)a3);
    case SYS_getresgid:
        return sys_getresgid((gid_t *)a1, (gid_t *)a2, (gid_t *)a3);
    case SYS_getgroups:
        return process_getgroups((size_t)a1, (gid_t *)a2);
    case SYS_setgroups:
        return process_setgroups((size_t)a1, (const gid_t *)a2);
    case SYS_setpgid:
        return process_setpgid((pid_t)a1, (pid_t)a2);
    case SYS_getpgid:
        return process_getpgid((pid_t)a1);
    case SYS_getpgrp:
        return process_getpgid(0);
    case SYS_setsid:
        return process_setsid();
    case SYS_getsid:
        return process_getsid((pid_t)a1);
    case SYS_pause:
        thread_sleep(100000000);
        return (uint64_t)-1;
    case SYS_rt_sigaction:
        return process_sigaction((int)a1, (const struct sigaction *)a2, (struct sigaction *)a3);
    case SYS_rt_sigprocmask:
        return process_sigprocmask((int)a1, (const sigset_t *)a2, (sigset_t *)a3);
    case SYS_rt_sigpending:
        return process_sigpending((sigset_t *)a1);
    case SYS_mknod:
        return sys_mknod((const char *)a1, (mode_t)a2, (dev_t)a3);
    case SYS_syslog:
        return sys_syslog_syscall((int)a1, (char *)a2, (int)a3);
    case SYS_sysctl:
        return sys_sysctl_syscall((const char *)a1, (void *)a2, (size_t *)a3, (const void *)a4, (size_t)a5);
    case SYS_socket:
        return sys_socket((int)a1, (int)a2, (int)a3);
    case SYS_connect:
        return sys_connect((int)a1, (const struct sockaddr *)a2, (uint32_t)a3);
    case SYS_accept:
        return sys_accept((int)a1, (struct sockaddr *)a2, (uint32_t *)a3);
    case SYS_sendto:
        return sys_sendto((int)a1, (const void *)a2, (size_t)a3, (int)a4, (const struct sockaddr *)a5, (uint32_t)a6);
    case SYS_recvfrom:
        return sys_recvfrom((int)a1, (void *)a2, (size_t)a3, (int)a4, (struct sockaddr *)a5, (uint32_t *)a6);
    case SYS_sendmsg:
        return sys_sendmsg((int)a1, (const struct msghdr *)a2, (int)a3);
    case SYS_recvmsg:
        return sys_recvmsg((int)a1, (struct msghdr *)a2, (int)a3);
    case SYS_shutdown:
        return sys_shutdown((int)a1, (int)a2);
    case SYS_bind:
        return sys_bind((int)a1, (const struct sockaddr *)a2, (uint32_t)a3);
    case SYS_listen:
        return sys_listen((int)a1, (int)a2);
    case SYS_getsockname:
        return sys_getsockname((int)a1, (struct sockaddr *)a2, (uint32_t *)a3);
    case SYS_getpeername:
        return sys_getpeername((int)a1, (struct sockaddr *)a2, (uint32_t *)a3);
    case SYS_socketpair:
        return sys_socketpair((int)a1, (int)a2, (int)a3, (int *)a4);
    case SYS_setsockopt:
        return sys_setsockopt((int)a1, (int)a2, (int)a3, (const void *)a4, (uint32_t)a5);
    case SYS_getsockopt:
        return sys_getsockopt((int)a1, (int)a2, (int)a3, (void *)a4, (uint32_t *)a5);
    case SYS_nanosleep:
        return sys_nanosleep((const struct timespec_kernel *)a1, (struct timespec_kernel *)a2);
    case SYS_gettimeofday:
        return sys_gettimeofday((struct timeval_kernel *)a1, (void *)a2);
    case SYS_clock_gettime:
        return sys_clock_gettime((int)a1, (struct timespec_kernel *)a2);
    case SYS_clock_settime:
        return sys_clock_settime((int)a1, (const struct timespec_kernel *)a2);
    case SYS_clock_getres:
        return sys_clock_getres((int)a1, (struct timespec_kernel *)a2);
    case SYS_time:
        return sys_time((int64_t *)a1);
    case SYS_sysinfo:
        return sys_sysinfo((struct sysinfo *)a1);
    case SYS_statfs:
        return sys_statfs((const char *)a1, (struct statfs *)a2);
    case SYS_fstatfs:
        return sys_fstatfs((int)a1, (struct statfs *)a2);
    case SYS_getpriority:
        return sys_getpriority((int)a1, (id_t)a2);
    case SYS_setpriority:
        return sys_setpriority((int)a1, (id_t)a2, (int)a3);
    case SYS_getprocs:
        return sys_getprocs((proc_info_t *)a1, (size_t)a2);
    case SYS_sleep:
        thread_sleep((uint32_t)a1 * 1000);
        return 0;
    case SYS_iopl:
        return sys_iopl((int)a1);
    case SYS_ioperm:
        return sys_ioperm((unsigned long)a1, (unsigned long)a2, (int)a3);
    case SYS_fork:
        return sys_fork();
    case SYS_vfork:
        return sys_vfork();
    case SYS_clone:
        return sys_clone(a1, (uintptr_t)a2, (uintptr_t)a3, (uintptr_t)a4, (uintptr_t)a5);
    case SYS_clone3:
        return sys_clone3((uintptr_t)a1, (size_t)a2);
    case SYS_rseq:
        return sys_rseq((uintptr_t)a1, (uint32_t)a2, (int)a3, (uint32_t)a4);
    case SYS_set_robust_list:
        return sys_set_robust_list((uintptr_t)a1, (size_t)a2);
    case SYS_get_robust_list:
        return sys_get_robust_list((pid_t)a1, (uintptr_t)a2, (uintptr_t)a3);
    case SYS_seccomp:
        return sys_seccomp((unsigned int)a1, (unsigned int)a2, (uintptr_t)a3);
    case SYS_execve:
        return sys_execve((const char *)a1, (char *const *)a2, (char *const *)a3);
    case SYS_exit:
        thread_exit((int)a1);
        return 0;
    case SYS_exit_group:
        process_exit((int)a1);
        return 0;
    case SYS_wait4: {
        int status = 0;
        if (a2 && !verify_user_write(a2, sizeof(status))) return -14;
        pid_t child = process_waitpid((pid_t)a1, a2 ? &status : NULL, (int)a3);
        if (child > 0 && a2 && !copy_to_user(a2, &status, sizeof(status))) return -14;
        return child;
    }
    case SYS_uname:
        return sys_uname((struct utsname *)a1);
    case SYS_getdents:
        return sys_getdents((int)a1, (void *)a2, (size_t)a3);
    case SYS_getcwd:
        return sys_getcwd((char *)a1, (size_t)a2);
    case SYS_chdir:
        return sys_chdir((const char *)a1);
    case SYS_kill:
        return process_kill((pid_t)a1, (int)a2);
    case SYS_tkill:
        return process_tkill((tid_t)a1, (int)a2);
    case SYS_tgkill:
        return process_tgkill((pid_t)a1, (tid_t)a2, (int)a3);
    case SYS_gettid:
        return sys_gettid();
    case SYS_set_tid_address:
        return sys_set_tid_address((uintptr_t)a1);
    case SYS_arch_prctl:
        return sys_arch_prctl((int)a1, (uintptr_t)a2);
    case SYS_prctl:
        return sys_prctl((int)a1, a2, a3, a4, a5);
    case SYS_sched_getaffinity:
        return sys_sched_getaffinity((pid_t)a1, (size_t)a2, (uintptr_t)a3);
    case SYS_madvise:
        return sys_madvise((void *)a1, (size_t)a2, (int)a3);
    case SYS_init_module: {
        process_t *proc = sched_get_current_process();
        if (!proc || proc->euid != 0)
            return (uint64_t)-1;
        return (uint64_t)module_load((const void *)a1, (size_t)a2, (const char *)a3, NULL);
    }
    case SYS_delete_module: {
        process_t *proc = sched_get_current_process();
        if (!proc || proc->euid != 0)
            return (uint64_t)-1;
        return (uint64_t)module_unload((const char *)a1, (unsigned int)a2);
    }
    case SYS_futex:
        return sys_futex((uintptr_t)a1, (int)a2, (int)a3, (uintptr_t)a4, (uintptr_t)a5, 0);
    case SYS_getrandom: {
        uint8_t bytes[256];
        size_t done = 0;
        while (done < a2) {
            size_t len = a2 - done < sizeof(bytes) ? a2 - done : sizeof(bytes);
            if (random_get_bytes(bytes, len) != len) return -5;
            if (!copy_to_user(a1 + done, bytes, len)) return -14;
            done += len;
            if (process_exit_pending()) break;
        }
        return done;
    }
    case SYS_openat:
        return sys_openat((int)a1, (const char *)a2, (int)a3, (mode_t)a4);
    case SYS_mkdirat:
        return sys_mkdirat((int)a1, (const char *)a2, (mode_t)a3);
    case SYS_mknodat:
        return sys_mknodat((int)a1, (const char *)a2, (mode_t)a3, (dev_t)a4);
    case SYS_unlinkat:
        return sys_unlinkat((int)a1, (const char *)a2, (int)a3);
    case SYS_linkat:
        return sys_linkat((int)a1, (const char *)a2, (int)a3, (const char *)a4, (int)a5);
    case SYS_newfstatat:
        return sys_newfstatat((int)a1, (const char *)a2, (struct stat *)a3, (int)a4);
    case SYS_faccessat:
        return sys_faccessat((int)a1, (const char *)a2, (int)a3, (int)a4);
    case SYS_readlinkat:
        return sys_readlinkat((int)a1, (const char *)a2, (char *)a3, (size_t)a4);
    case SYS_fchmodat:
        return sys_fchmodat((int)a1, (const char *)a2, (mode_t)a3, (int)a4);
    case SYS_fchownat:
        return sys_fchownat((int)a1, (const char *)a2, (uid_t)a3, (gid_t)a4, (int)a5);
    case SYS_kqueue:
        return sys_kqueue();
    case SYS_kevent:
        return sys_kevent((int)a1, (const struct kevent *)a2, (int)a3, (struct kevent *)a4, (int)a5,
                          (const struct timespec_kernel *)a6);
    case SYS_pivot_root: {
        process_t *proc = sched_get_current_process();
        if (!proc || proc->euid || proc->pid != 1) return -1;
        char root[256], old[256];
        if (copy_string_from_user(root, a1, sizeof(root)) < 0 ||
            copy_string_from_user(old, a2, sizeof(old)) < 0) return -14;
        return vfs_pivot_root(root, old);
    }
    case SYS_mount:
    case SYS_umount2: {
        process_t *proc = sched_get_current_process();
        if (!proc || proc->euid) return -1;
        char target[256], source[256], type[16];
        if (copy_string_from_user(target, sys_no == SYS_mount ? a2 : a1, sizeof(target)) < 0) return -14;
        if (sys_no == SYS_umount2) return a2 ? -22 : vfs_unmount(target);
        if (a4 == VFS_MOUNT_MOVE && !a5) {
            if (copy_string_from_user(source, a1, sizeof(source)) < 0) return -14;
            return vfs_move_mount(source, target);
        }
        if ((a4 & ~((uint64_t)VFS_MOUNT_RO)) == VFS_MOUNT_REMOUNT && !a5)
            return vfs_remount(target, a4 & VFS_MOUNT_RO);
        if (a4 & ~(uint64_t)(VFS_MOUNT_RO | SZPONT_MS_OWNER_ONLY | SZPONT_MS_BOOT_STAGE)) return -22;
        if (copy_string_from_user(source, a1, sizeof(source)) < 0 ||
            copy_string_from_user(type, a3, sizeof(type)) < 0) return -14;
        file_descriptor_t *reservation = NULL;
        if (a5) {
            int fd;
            if (!(a4 & SZPONT_MS_OWNER_ONLY)) return -22;
            if (!copy_from_user(&fd, a5, sizeof(fd))) return -14;
            reservation = fd_get(proc, fd);
            if (!reservation) return -9;
        }
        int rc = vfs_mount_device(source, target, type, a4, reservation);
        if (rc && reservation) fd_release(reservation);
        return rc;
    }
    case SYS_sync:
        return bflush(NULL);
    case SYS_reboot:
        return sys_reboot((int)a1, (int)a2, (int)a3, (void *)a4);
    case SYS_yield:
        sched_yield();
        return 0;
    case SYS_pipe2:
        return sys_pipe2((int *)a1, (int)a2);
    case SYS_dup3:
        return sys_dup3((int)a1, (int)a2, (int)a3);
    case SYS_epoll_create1:
        return sys_epoll_create1((int)a1);
    case SYS_epoll_ctl:
        return sys_epoll_ctl((int)a1, (int)a2, (int)a3, (struct epoll_event *)a4);
    case SYS_epoll_wait:
        return sys_epoll_wait((int)a1, (struct epoll_event *)a2, (int)a3, (int)a4);
    case SYS_epoll_pwait:
        return sys_epoll_pwait((int)a1, (struct epoll_event *)a2, (int)a3, (int)a4, (const void *)a5, (size_t)a6);
    case SYS_eventfd:
        return sys_eventfd2((unsigned int)a1, 0);
    case SYS_eventfd2:
        return sys_eventfd2((unsigned int)a1, (int)a2);
    case SYS_inotify_init:
        return sys_inotify_init();
    case SYS_inotify_init1:
        return sys_inotify_init1((int)a1);
    case SYS_inotify_add_watch:
        return sys_inotify_add_watch((int)a1, (const char *)a2, (uint32_t)a3);
    case SYS_inotify_rm_watch:
        return sys_inotify_rm_watch((int)a1, (int)a2);
    case SYS_fchdir:
        return sys_fchdir((int)a1);
    case SYS_clock_nanosleep:
        return sys_clock_nanosleep((int)a1, (int)a2, (const struct timespec_kernel *)a3, (struct timespec_kernel *)a4);
    case SYS_signalfd:
        return sys_signalfd((int)a1, (const sigset_t *)a2, (size_t)a3);
    case SYS_signalfd4:
        return sys_signalfd4((int)a1, (const sigset_t *)a2, (size_t)a3, (int)a4);
    case SYS_timerfd_create:
        return sys_timerfd_create((int)a1, (int)a2);
    case SYS_timerfd_settime:
        return sys_timerfd_settime((int)a1, (int)a2, (const struct itimerspec_kernel *)a3, (struct itimerspec_kernel *)a4);
    case SYS_timerfd_gettime:
        return sys_timerfd_gettime((int)a1, (struct itimerspec_kernel *)a2);
    default:
        klog_warn("Syscall: Unknown syscall #%lu called!", sys_no);
        return (uint64_t)-38; /* -ENOSYS, so libc fallbacks can detect it */
    }
}

uint64_t syscall_dispatcher(uint64_t sys_no, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                            uint64_t a6) {
    check_fatal_signals(sys_no);
    uint64_t ret = syscall_dispatch_inner(sys_no, a1, a2, a3, a4, a5, a6);
    vfs_release_lookups(sched_get_current_thread());
    check_fatal_signals(sys_no);
    process_deliver_terminal_signal(ret);
    return ret;
}

void syscall_init(void) {
    syscall_arch_init();
    klog_info("POSIX Syscall Dispatcher registered");
}
