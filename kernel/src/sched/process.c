#include <sched/process.h>
#include <drivers/rtc.h>
#include <sched/sched.h>
#include <sched/futex.h>
#include <kernel/signal.h>
#include <mm/heap.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/shm.h>
#include <fs/vfs.h>
#include <fs/pipe.h>
#include <fs/signalfd.h>
#include <fs/memfd.h>
#include <kernel/string.h>
#include <kernel/kprint.h>
#include <kernel/panic.h>
#include <kernel/spinlock.h>
#include <arch/x86_64/gdt.h>
#include <arch/x86_64/pit.h>
#include <mm/usercopy.h>

static pid_t g_next_id = 0;
static list_node_t g_process_list = LIST_HEAD_INIT(g_process_list);
static spinlock_t g_process_lock = SPINLOCK_INIT;
static process_t *g_foreground_proc = NULL;

/* Stack-owned completion records. Only g_process_lock holders may visit
 * these; no pointer to a member or its leader survives a lock release. */
typedef struct scope_wait {
    list_node_t node;
    pid_t leader;
    size_t remaining;
    wait_queue_t done;
} scope_wait_t;
static LIST_HEAD(g_scope_waits);

static bool in_scope(process_t *p, pid_t leader) {
    return p->terminal_scope == leader || p->login_scope == leader || p->supervisor == leader;
}

static process_t *find_locked(pid_t pid) {
    list_node_t *pos;
    list_for_each(pos, &g_process_list) {
        process_t *p = list_entry(pos, process_t, proc_list_node);
        if (p->pid == pid) return p;
    }
    return NULL;
}

extern void arch_thread_trampoline(void);
static int signal_pid(pid_t pid, int sig);
static int send_signal_locked(process_t *proc, int sig);

static bool live(const process_t *p) {
    return p && (p->status == PROCESS_ACTIVE || p->status == PROCESS_STOPPED);
}

void process_init(void) {
    spinlock_init(&g_process_lock);
    list_init(&g_process_list);
    g_foreground_proc = NULL;
    g_next_id = 0;
}

process_t *process_get_foreground(void) {
    spinlock_acquire(&g_process_lock);
    process_t *p = g_foreground_proc;
    if (p && p->status != PROCESS_ACTIVE) {
        p = NULL;
        g_foreground_proc = NULL;
    }
    spinlock_release(&g_process_lock);
    return p;
}

void process_set_foreground(process_t *proc) {
    spinlock_acquire(&g_process_lock);
    g_foreground_proc = proc;
    spinlock_release(&g_process_lock);
}

static void signal_group_locked(pid_t sid, pid_t group, int sig) {
    if (group <= 1) return;
    list_node_t *pos;
    list_for_each(pos, &g_process_list) {
        process_t *p = list_entry(pos, process_t, proc_list_node);
        if (p->sid == sid && p->pgid == group) send_signal_locked(p, sig);
    }
}

void process_signal_ctty(pty_session_t *tty, int sig) {
    spinlock_acquire(&g_process_lock);
    signal_group_locked(tty->sid, tty->foreground, sig);
    spinlock_release(&g_process_lock);
}

static void clear_ctty_locked(process_t *p) {
    p->has_ctty = false;
    p->ctty = NULL;
    p->pty_session = NULL;
}

static void wake_terminal_locked(pty_session_t *tty) {
    wait_queue_wake_all(tty->input);
    wait_queue_wake_all(tty->output);
}

static void release_session_locked(pty_session_t *tty, bool hup, bool resume) {
    if (!tty->sid) return;
    pid_t sid = tty->sid, group = tty->foreground;
    tty->sid = tty->foreground = 0;
    list_node_t *pos;
    list_for_each(pos, &g_process_list) {
        process_t *p = list_entry(pos, process_t, proc_list_node);
        if (p->pty_session == tty) clear_ctty_locked(p);
    }
    if (hup) signal_group_locked(sid, group, SIGHUP);
    if (resume) signal_group_locked(sid, group, SIGCONT);
    wake_terminal_locked(tty);
}

void process_signal_pgrp(pid_t pgid, int sig) {
    if (pgid <= 1 || sig <= 0 || sig >= 32)
        return;

    spinlock_acquire(&g_process_lock);
    list_node_t *pos;
    list_for_each(pos, &g_process_list) {
        process_t *p = container_of(pos, process_t, proc_list_node);
        if (p->pgid == pgid) send_signal_locked(p, sig);
    }
    spinlock_release(&g_process_lock);

}

/* Root namespace changes are boot operations: PID 1 must be the only user
 * process, with one thread. Kernel workers do not use namespace pathnames. */
bool process_boot_isolated(process_t *proc) {
    if (!proc || proc->pid != 1) return false;
    bool isolated = true;
    spinlock_acquire(&g_process_lock);
    list_node_t *pos;
    list_for_each(pos, &g_process_list) {
        process_t *other = list_entry(pos, process_t, proc_list_node);
        if (!live(other)) continue;
        size_t threads = 0;
        list_node_t *entry;
        list_for_each(entry, &other->threads) {
            thread_t *thread = list_entry(entry, thread_t, proc_node);
            if (thread->user_entry && other != proc) isolated = false;
            threads++;
        }
        if (other == proc && threads != 1) isolated = false;
    }
    spinlock_release(&g_process_lock);
    return isolated;
}

static process_t *process_alloc(const char *name) {
    process_t *proc = (process_t *)kzalloc(sizeof(process_t));
    if (!proc) return NULL;
    proc->pid = process_alloc_tid();
    if (proc->pid < 0) {
        kfree(proc);
        return NULL;
    }
    proc->ppid = 0;
    proc->pgid = proc->pid;
    proc->sid = proc->pid;
    proc->uid = 0;
    proc->gid = 0;
    proc->euid = 0;
    proc->egid = 0;
    proc->suid = 0;
    proc->sgid = 0;
    proc->ngroups = 0;
    proc->priority = 0;
    strncpy(proc->name, name ? name : "process", sizeof(proc->name) - 1);
    proc->status = PROCESS_ACTIVE;
    proc->brk_start = 0x0000000000800000;
    proc->brk_current = proc->brk_start;
    proc->mmap_current = 0x0000600000000000ULL;
    strcpy(proc->cwd, "/");
    proc->umask = 0022;
    proc->dumpable = true;
    proc->alarm_ticks = 0;
    proc->start_time_ns = rtc_get_monotonic_ns();
    proc->cpu_time_ns = 0;
    wait_queue_init(&proc->wait_child);

    proc->pending_signals = 0;
    /* Per-thread masks start empty; threads inherit from their creator. */
    for (int i = 0; i < 32; i++) {
        proc->signal_handlers[i] = SIG_DFL;
        memset(&proc->sigactions[i], 0, sizeof(struct sigaction));
    }

    /* Initialize standard default resource limits */
    for (int i = 0; i < RLIM_NLIMITS; i++) {
        proc->rlimits[i].rlim_cur = RLIM_INFINITY;
        proc->rlimits[i].rlim_max = RLIM_INFINITY;
    }
    proc->rlimits[RLIMIT_STACK].rlim_cur = 8 * 1024 * 1024;
    proc->rlimits[RLIMIT_STACK].rlim_max = 8 * 1024 * 1024;
    proc->rlimits[RLIMIT_NOFILE].rlim_cur = MAX_FD;
    proc->rlimits[RLIMIT_NOFILE].rlim_max = MAX_FD;
    proc->rlimits[RLIMIT_CORE].rlim_cur = 0;
    proc->rlimits[RLIMIT_CORE].rlim_max = 0;
    proc->rlimits[RLIMIT_NPROC].rlim_cur = 1024;
    proc->rlimits[RLIMIT_NPROC].rlim_max = 1024;
    proc->rlimits[RLIMIT_MEMLOCK].rlim_cur = 64 * 1024;
    proc->rlimits[RLIMIT_MEMLOCK].rlim_max = 64 * 1024;

    list_init(&proc->threads);
    list_init(&proc->proc_list_node);
    return proc;
}

process_t *process_create(const char *name) {
    process_t *proc = process_alloc(name);
    if (!proc) return NULL;
    proc->pagemap = vmm_create_address_space();
    if (!proc->pagemap) {
        kfree(proc);
        return NULL;
    }

    /* Open default standard streams if VFS is initialized */
    vfs_node_t *tty = vfs_lookup("/dev/tty");
    proc->has_ctty = tty != NULL;
    proc->ctty = tty;
    if (tty) {
        for (int i = 0; i < 3; i++) {
            proc->fds[i] = (file_descriptor_t *)kzalloc(sizeof(file_descriptor_t));
            if (!proc->fds[i]) {
                process_destroy_unstarted(proc);
                return NULL;
            }
            proc->fds[i]->node = tty;
            proc->fds[i]->flags = (i == 0) ? O_RDONLY : O_WRONLY;
            proc->fds[i]->refcount = 1;
        }
    }

    spinlock_acquire(&g_process_lock);
    list_add_tail(&g_process_list, &proc->proc_list_node);
    spinlock_release(&g_process_lock);
    return proc;
}

process_t *process_alloc_child(process_t *parent) {
    return process_alloc(parent->name);
}

bool process_publish_child(process_t *parent, process_t *child, thread_t *first) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_process_lock, &flags);
    bool allowed = parent->status == PROCESS_ACTIVE && !parent->closing;
    if (allowed) {
        child->ppid = parent->pid;
        child->pgid = parent->pgid;
        child->sid = parent->sid;
        child->has_ctty = parent->has_ctty;
        child->ctty = parent->ctty;
        child->pty_session = parent->pty_session;
        child->terminal_scope = parent->terminal_scope;
        child->login_scope = parent->login_scope;
        child->supervisor = parent->supervises_children ? parent->pid : parent->supervisor;
        first->start_time_ns = child->start_time_ns;
        list_add_tail(&child->threads, &first->proc_node);
        list_add_tail(&g_process_list, &child->proc_list_node);
        sched_add_thread(first);
    }
    spinlock_release_irqrestore(&g_process_lock, flags);
    return allowed;
}

/* Also handles a private fork candidate: its list node is self-linked and
 * its descriptors hold references to the parent's open files. */
void process_destroy_unstarted(process_t *proc) {
    if (!proc)
        return;

    spinlock_acquire(&g_process_lock);
    list_remove(&proc->proc_list_node);
    spinlock_release(&g_process_lock);

    process_close_all_fds(proc);

    vfs_set_cwd_mount(proc, NULL);
    vfs_release_mappings(proc);
    memfd_process_exit(proc);
    if (proc->pagemap) {
        vmm_destroy_address_space(proc->pagemap);
    }

    kfree(proc);
}

tid_t process_alloc_tid(void) {
    /* A scope ID remains meaningful after waitpid reaps its leader. Never
     * wrap into an ID still held by descendants or a session supervisor. */
    pid_t id = __atomic_load_n(&g_next_id, __ATOMIC_RELAXED);
    while (id < 0x7fffffff) {
        if (__atomic_compare_exchange_n(&g_next_id, &id, id + 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return id;
    }
    return -1;
}

bool process_attach_thread(process_t *proc, thread_t *t) {
    if (!proc || !t)
        return false;
    spinlock_acquire(&g_process_lock);
    if (proc->status != PROCESS_ACTIVE || proc->closing) {
        spinlock_release(&g_process_lock);
        return false;
    }
    t->start_time_ns = rtc_get_monotonic_ns();
    list_add_tail(&proc->threads, &t->proc_node);
    sched_add_thread(t);
    spinlock_release(&g_process_lock);
    return true;
}

bool process_is_main_thread(process_t *proc, thread_t *t) {
    if (!proc || !t)
        return false;
    spinlock_acquire(&g_process_lock);
    bool main_t = (proc->threads.next == &t->proc_node);
    spinlock_release(&g_process_lock);
    return main_t;
}

thread_t *thread_create(process_t *proc, void (*entry_point)(void), bool is_user) {
    UNUSED(is_user);
    return thread_create_with_context(proc, entry_point, 0, 0);
}

thread_t *thread_create_with_context(process_t *proc, void (*entry_point)(void),
                                     uintptr_t user_entry, uintptr_t user_stack) {
    if (!proc)
        return NULL;

    thread_t *t = (thread_t *)kzalloc(sizeof(thread_t));
    if (!t)
        return NULL;
    t->process = proc;
    t->user_entry = user_entry;
    t->user_stack = user_stack;
    t->state = THREAD_READY;
    t->running_cpu = -1;
    list_init(&t->sched_node);
    list_init(&t->proc_node);
    list_init(&t->futex_node);
    memcpy(t->fpu_state, g_default_fpu_state, 512);

    /* Allocate KERNEL_STACK_SIZE kernel stack */
    size_t stack_pages = KERNEL_STACK_SIZE / PAGE_SIZE;
    uintptr_t stack_phys = pmm_alloc_pages(stack_pages);
    if (!stack_phys) {
        klog_error("thread_create: Out of physical memory allocating kernel stack!");
        kfree(t);
        return NULL;
    }
    t->kernel_stack_bottom = (uintptr_t)PHYS_TO_VIRT(stack_phys);
    t->kernel_stack_top = t->kernel_stack_bottom + KERNEL_STACK_SIZE;

    /* Initialize stack frame for arch_switch_context */
    uint64_t *sp = (uint64_t *)t->kernel_stack_top;

    /* arch_thread_trampoline expects entry_point pushed on stack */
    *(--sp) = (uint64_t)entry_point;
    *(--sp) = (uint64_t)arch_thread_trampoline; /* Return address for ret in switch_context */

    /* Callee-saved registers popped by arch_switch_context (pop order: rflags, r15, r14, r13, r12, rbp, rbx) */
    *(--sp) = 0;     /* RBX */
    *(--sp) = 0;     /* RBP */
    *(--sp) = 0;     /* R12 */
    *(--sp) = 0;     /* R13 */
    *(--sp) = 0;     /* R14 */
    *(--sp) = 0;      /* R15 */
    *(--sp) = 0x3202; /* RFLAGS (IOPL=3) */

    t->rsp = (uintptr_t)sp;

    spinlock_acquire(&g_process_lock);
    t->tid = list_is_empty(&proc->threads) ? proc->pid : process_alloc_tid();
    if (t->tid < 0 || proc->closing || proc->status != PROCESS_ACTIVE) {
        spinlock_release(&g_process_lock);
        pmm_free_pages(stack_phys, stack_pages);
        kfree(t);
        return NULL;
    }
    t->start_time_ns = t->tid == proc->pid ? proc->start_time_ns : rtc_get_monotonic_ns();
    list_add_tail(&proc->threads, &t->proc_node);
    spinlock_release(&g_process_lock);

    sched_add_thread(t);
    return t;
}

/* Best-effort robust futex cleanup for an exiting thread (set_robust_list).
 * For every robust mutex owned by tid, set FUTEX_OWNER_DIED and wake one
 * waiter so pthread_mutex_lock in another thread returns EOWNERDEAD instead
 * of hanging. Corrupted lists terminate the walk silently; exit must never
 * fail because of user memory. */
static void robust_cleanup_pagemap(thread_t *curr, pagemap_t *map) {
    if (!curr || curr->robust_head == 0 || !map)
        return;
    struct {
        uint64_t list;
        int64_t futex_offset;
        uint64_t list_op_pending;
    } head;
    if (!copy_from_user_pagemap(map, &head, curr->robust_head, sizeof(head)))
        return;
    /* The head itself lives in user memory that may vanish under us; snapshot. */
    uint64_t pending = head.list_op_pending;
    uint64_t node_addr = head.list;
    int64_t futex_offset = head.futex_offset;
    /* glibc pthread_mutex_t places __lock before __list so futex_offset is
     * negative (-24/-32); accept bounded signed offsets to stay safe. */
    if (futex_offset < -2048 || futex_offset > 2048)
        return;

    for (int iter = 0; iter < 1025; iter++) {
        uint64_t cur = 0;
        if (iter == 0 && pending != 0) {
            cur = pending & ~1ULL;
        } else {
            /* Advance first, process second: a single-node list whose next
             * points back at the head must still be processed. Bit 0 is the
             * Linux ROBUST_PI_FLAG marker and is stripped from pointers. */
            uint64_t clean = node_addr & ~1ULL;
            if (clean == 0 || clean == curr->robust_head)
                break;
            cur = clean;
            uint64_t next = 0;
            node_addr = copy_from_user_pagemap(map, &next, cur, sizeof(next)) ? next : 0;
        }
        if (cur < PAGE_SIZE || cur > USER_ADDR_MAX)
            continue;
        int64_t raw_futex = (int64_t)cur + futex_offset;
        if (raw_futex < (int64_t)PAGE_SIZE || (uint64_t)raw_futex > USER_ADDR_MAX - sizeof(int32_t))
            continue;
        uintptr_t futex_addr = (uintptr_t)raw_futex;
        int32_t val = 0;
        if (!copy_from_user_pagemap(map, &val, futex_addr, sizeof(val)))
            continue;
        uint32_t owner = (uint32_t)val & 0x3FFFFFFFU;
        if (owner != (uint32_t)curr->tid)
            continue;
        if (val & 0x40000000)
            continue; /* Already marked OWNER_DIED */
        int32_t marked = val | 0x40000000;
        if (!copy_to_user_pagemap(map, futex_addr, &marked, sizeof(marked)))
            continue;
        if (curr->process)
            futex_wake_proc(curr->process, futex_addr, 1);
    }
}

/* Release each thread's robust futexes and TID word before it retires. */
static void teardown_thread_user(thread_t *t, pagemap_t *map) {
    if (!t || !map)
        return;
    process_t *owner = t->process;
    robust_cleanup_pagemap(t, map);
    if (t->clear_child_tid) {
        int32_t zero = 0;
        if (copy_to_user_pagemap(map, t->clear_child_tid, &zero, sizeof(zero)) && owner)
            futex_wake_proc(owner, t->clear_child_tid, 1);
        t->clear_child_tid = 0;
    }
    t->rseq_ptr = 0;
    t->rseq_len = 0;
}

bool process_exit_pending(void) {
    process_t *p = sched_get_current_process();
    return p && __atomic_load_n(&p->closing, __ATOMIC_ACQUIRE) && p->status == PROCESS_ACTIVE;
}

/* The caller holds g_process_lock. Never tear down a remote kernel stack:
 * its wait nodes may still be linked, or it may be constructing a child.
 * Each sibling unwinds its syscall and retires at a user-return boundary. */
static void request_exit_locked(process_t *proc, int code, int sig) {
    if (proc->closing || !live(proc)) return;
    proc->status = PROCESS_ACTIVE;
    proc->stop_event = proc->continue_event = false;
    proc->exit_code = code;
    proc->term_sig = sig;
    __atomic_store_n(&proc->closing, true, __ATOMIC_RELEASE);
    list_node_t *pos;
    list_for_each(pos, &proc->threads) {
        thread_t *t = list_entry(pos, thread_t, proc_node);
        if (t->state == THREAD_ZOMBIE) continue;
        __atomic_fetch_or(&t->thread_pending, 1U << SIGKILL, __ATOMIC_RELEASE);
        sched_resume_thread(t);
        sched_unblock_thread(t);
    }
}

static void finish_exit(process_t *proc, thread_t *curr);

void thread_exit(int exit_code) {
    thread_t *curr = sched_get_current_thread();
    if (!curr)
        return;

    pagemap_t *map = curr->process ? curr->process->pagemap : NULL;
    teardown_thread_user(curr, map);
    futex_remove_thread(curr);
    vfs_release_lookups(curr);

    /* Retire this thread and check whether any live sibling remains under
     * g_process_lock so concurrent sys_clone / thread_exit / procfs scans
     * observe consistent state. */
    process_t *proc = curr->process;
    bool all_dead = true;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_process_lock, &flags);
    if (proc) {
        list_node_t *pos;
        list_for_each(pos, &proc->threads) {
            thread_t *t = container_of(pos, thread_t, proc_node);
            if (t != curr && t->state != THREAD_ZOMBIE) {
                all_dead = false;
                break;
            }
        }
    }
    if (all_dead && proc) {
        /* The last thread owns process teardown and may block while closing
         * files. Keep it schedulable until process_exit finishes cleanup. */
        if (!proc->closing) proc->exit_code = exit_code;
        proc->status = PROCESS_EXITING;
        if (proc->pty_session && proc->pid == proc->sid)
            release_session_locked(proc->pty_session, true, false);
        else
            clear_ctty_locked(proc);
        curr->thread_pending = 0;
        proc->pending_signals = 0;
    } else {
        sched_remove_thread(curr);
    }
    spinlock_release(&g_process_lock);
    if (all_dead && proc) {
        spinlock_irqrestore(flags);
        finish_exit(proc, curr);
    }

    sched_yield();
    panic("Retired thread resumed");
}

void process_close_all_fds(process_t *proc) {
    if (!proc)
        return;
    for (int i = 0; i < MAX_FD; i++) {
        file_descriptor_t *f = fd_take(proc, i);
        if (f) {
            if ((uintptr_t)f >= 0xffff800000000000ULL) {
                fd_release(f);
            }
        }
    }
}

typedef struct pdeath_entry {
    pid_t pid;
    int sig;
} pdeath_entry_t;

/* Caller holds g_process_lock. Reparents children to PID 1 and snapshots
 * PR_SET_PDEATHSIG targets so signals can be sent after lock release. */
static void reparent_children_locked(process_t *proc, bool *notify_init,
                                     pdeath_entry_t *pdeath, int *pdeath_count, int max_pdeath) {
    list_node_t *cpos;
    list_for_each(cpos, &g_process_list) {
        process_t *child = container_of(cpos, process_t, proc_list_node);
        if (child->ppid == proc->pid) {
            int sig = 0;
            list_node_t *tpos;
            list_for_each(tpos, &child->threads) {
                thread_t *t = container_of(tpos, thread_t, proc_node);
                if (t->state != THREAD_ZOMBIE && t->pdeathsig > 0 && t->pdeathsig < 32) {
                    sig = t->pdeathsig;
                    break;
                }
            }
            if (sig != 0 && *pdeath_count < max_pdeath) {
                pdeath[*pdeath_count].pid = child->pid;
                pdeath[*pdeath_count].sig = sig;
                (*pdeath_count)++;
            }
            child->ppid = 1;
            if (child->status == PROCESS_ZOMBIE) {
                *notify_init = true;
            }
        }
    }
}

static void notify_pdeath_children(const pdeath_entry_t *pdeath, int count) {
    for (int i = 0; i < count; i++)
        signal_pid(pdeath[i].pid, pdeath[i].sig);
}

/* Caller holds g_process_lock, keeping the parent alive through notification.
 * SIGCHLD's default/ignored disposition clears the pending bit, but waitpid
 * must wake regardless. signalfd still receives the signal in either case. */
static void process_notify_child_locked(process_t *parent) {
    if (!live(parent)) return;
    parent->pending_signals |= 1U << SIGCHLD;
    signalfd_notify(parent, SIGCHLD);
    uintptr_t handler = parent->signal_handlers[SIGCHLD];
    if (handler == SIG_DFL || handler == SIG_IGN)
        parent->pending_signals &= ~(1U << SIGCHLD);
    wait_queue_wake_all(&parent->wait_child);
}

/* Publish a waitable zombie only after teardown no longer touches the thread
 * list, descriptors or mappings. A parent on another CPU can reap immediately
 * after the lock is dropped, so do not access proc after that point. */
static void process_publish_exit(process_t *proc, bool notify_init) {
    spinlock_acquire(&g_process_lock);
    process_t *parent = NULL, *init_proc = NULL;
    list_node_t *pos;
    list_for_each(pos, &g_process_list) {
        process_t *p = container_of(pos, process_t, proc_list_node);
        if (p->pid == proc->ppid) parent = p;
        if (p->pid == 1) init_proc = p;
    }
    if (parent && (parent->signal_handlers[SIGCHLD] == SIG_IGN ||
                   (parent->sigactions[SIGCHLD].sa_flags & SA_NOCLDWAIT))) {
        wait_queue_wake_all(&parent->wait_child);
        proc->ppid = 1;
        parent = init_proc;
    }
    proc->vfork_done = true;
    proc->status = PROCESS_ZOMBIE;
    list_for_each(pos, &g_scope_waits) {
        scope_wait_t *wait = list_entry(pos, scope_wait_t, node);
        if (in_scope(proc, wait->leader) && --wait->remaining == 0)
            wait_queue_wake_all(&wait->done);
    }
    process_notify_child_locked(parent);
    if (notify_init && init_proc != parent) process_notify_child_locked(init_proc);
    spinlock_release(&g_process_lock);
}

void process_exit(int exit_code) {
    process_t *proc = sched_get_current_process();
    if (!proc) return;
    spinlock_acquire(&g_process_lock);
    request_exit_locked(proc, exit_code, proc->term_sig);
    spinlock_release(&g_process_lock);
    thread_exit(exit_code);
}

static void finish_exit(process_t *proc, thread_t *curr) {
    spinlock_acquire(&g_process_lock);
    if (proc->supervises_children) {
        list_node_t *pos;
        list_for_each(pos, &g_process_list) {
            process_t *child = list_entry(pos, process_t, proc_list_node);
            if (child->supervisor == proc->pid) request_exit_locked(child, 128 + SIGKILL, SIGKILL);
        }
    }
    if (g_foreground_proc == proc) {
        g_foreground_proc = NULL;
    }

    /* Reparent all children of exiting process to PID 1 (init) */
    bool notify_init = false;
    pdeath_entry_t pdeath[128];
    int pdeath_count = 0;
    reparent_children_locked(proc, &notify_init, pdeath, &pdeath_count, 128);
    spinlock_release(&g_process_lock);
    notify_pdeath_children(pdeath, pdeath_count);

    /* Retired siblings cannot acquire new resources; the teardown owner
     * remains schedulable while closing files. Pipe/socket peers see EOF/HUP
     * before this process becomes waitable. */
    vfs_set_cwd_mount(proc, NULL);
    vfs_release_mappings(proc);
    memfd_process_exit(proc);
    shm_process_exit(proc);
    process_close_all_fds(proc);
    vfs_release_mount_owner(proc);

    spinlock_irqsave();
    sched_remove_thread(curr);
    process_publish_exit(proc, notify_init);
}

#define STOP_SIGNALS ((1U << SIGSTOP) | (1U << SIGTSTP) | (1U << SIGTTIN) | (1U << SIGTTOU))

/* Serialize publication, cancellation and waitpid consumption with exit. */
static void job_control_locked(process_t *proc, int sig) {
    bool resume = sig == SIGCONT;
    if (proc->closing || resume != (proc->status == PROCESS_STOPPED)) return;
    if (resume) {
        proc->status = PROCESS_ACTIVE;
        proc->continue_event = true;
    } else {
        proc->status = PROCESS_STOPPED;
        proc->stop_signal = sig;
        proc->stop_event = true;
    }
    list_node_t *pos;
    list_for_each(pos, &proc->threads) {
        thread_t *t = list_entry(pos, thread_t, proc_node);
        if (resume) sched_resume_thread(t);
        else sched_stop_thread(t);
    }
    process_t *parent = find_locked(proc->ppid);
    if (!live(parent)) return;
    if (parent->sigactions[SIGCHLD].sa_flags & SA_NOCLDSTOP)
        wait_queue_wake_all(&parent->wait_child);
    else
        process_notify_child_locked(parent);
}

static void cancel_opposite_locked(process_t *proc, int sig) {
    uint32_t discard = sig == SIGCONT ? STOP_SIGNALS : (1U << SIGCONT);
    proc->pending_signals &= ~discard;
    list_node_t *pos;
    list_for_each(pos, &proc->threads) {
        thread_t *t = list_entry(pos, thread_t, proc_node);
        t->thread_pending &= ~discard;
    }
    /* Continuing is independent of the signal mask and disposition. */
    if (sig == SIGCONT && proc->status == PROCESS_STOPPED) {
        job_control_locked(proc, sig);
        /* Default fatal signals queued during the stop must also reach
         * threads still sleeping in a syscall. */
        const uint32_t fatal = (1U << SIGHUP) | (1U << SIGINT) | (1U << SIGQUIT) |
            (1U << SIGTERM) | (1U << SIGSEGV) | (1U << SIGILL);
        list_for_each(pos, &proc->threads) {
            thread_t *t = list_entry(pos, thread_t, proc_node);
            if (t->state == THREAD_ZOMBIE) continue;
            uint32_t pending = proc->pending_signals & fatal & ~t->blocked_signals;
            while (pending) {
                int s = __builtin_ctz(pending);
                if (proc->signal_handlers[s] == SIG_DFL) {
                    request_exit_locked(proc, 128 + s, s);
                    return;
                }
                pending &= pending - 1;
            }
        }
    }
}

void process_check_signals(void) {
    thread_t *self = sched_get_current_thread();
    process_t *p = self ? self->process : NULL;
    if (!p) return;
    if ((p->pending_signals | self->thread_pending) & STOP_SIGNALS & ~self->blocked_signals) {
        spinlock_acquire(&g_process_lock);
        uint32_t pending = (p->pending_signals | self->thread_pending) & STOP_SIGNALS & ~self->blocked_signals;
        while (pending) {
            int sig = __builtin_ctz(pending);
            pending &= pending - 1;
            if (p->signal_handlers[sig] != SIG_DFL) continue;
            self->thread_pending &= ~(1U << sig);
            p->pending_signals &= ~(1U << sig);
            job_control_locked(p, sig);
        }
        spinlock_release(&g_process_lock);
    }
    if (__atomic_load_n(&p->status, __ATOMIC_ACQUIRE) == PROCESS_STOPPED) sched_yield();
    if (process_exit_pending() && (self->thread_pending & (1U << SIGKILL)))
        process_exit(p->exit_code);
}

void process_exec_signals(void) {
    process_t *p = sched_get_current_process();
    spinlock_acquire(&g_process_lock);
    for (int sig = 1; sig < NSIG; sig++) {
        if (p->signal_handlers[sig] == SIG_IGN) continue;
        p->signal_handlers[sig] = SIG_DFL;
        memset(&p->sigactions[sig], 0, sizeof(p->sigactions[sig]));
    }
    spinlock_release(&g_process_lock);
}

/* Claim one signal under the process lock. On success drop the lock before
 * writing the frame. A suspended thread restores its pre-suspend mask. */
static bool deliver_locked(thread_t *t, uint64_t result, uint32_t saved) {
    process_t *p = t->process;
    uint32_t pending = (t->thread_pending | p->pending_signals) & ~t->blocked_signals;
    while (pending) {
        int sig = __builtin_ctz(pending);
        uint32_t bit = 1U << sig;
        pending &= ~bit;
        struct sigaction act = p->sigactions[sig];
        if (!(act.sa_flags & SA_RESTORER) || act.sa_handler <= SIG_IGN ||
            act.sa_handler > USER_ADDR_MAX || !act.sa_restorer || act.sa_restorer > USER_ADDR_MAX) continue;
        if (t->thread_pending & bit) t->thread_pending &= ~bit;
        else p->pending_signals &= ~bit;
        t->blocked_signals |= (uint32_t)act.sa_mask;
        if (!(act.sa_flags & SA_NODEFER)) t->blocked_signals |= bit;
        t->blocked_signals &= ~((1U << SIGSTOP) | (1U << SIGKILL));
        if (act.sa_flags & SA_RESETHAND) {
            p->signal_handlers[sig] = SIG_DFL;
            memset(&p->sigactions[sig], 0, sizeof(act));
        }
        spinlock_release(&g_process_lock);

        /* syscall_entry.asm saves 15 words. Leave the AMD64 red zone intact
         * and align the handler stack as for a normal call. */
        uint64_t *regs = (uint64_t *)t->kernel_stack_top - 15;
        uint64_t frame[] = {act.sa_restorer, saved, result, regs[0], regs[1], regs[2],
                            regs[3], regs[4], regs[5], regs[12], regs[14]};
        uintptr_t sp = (regs[14] & ~(uintptr_t)15) - 128 - sizeof(frame);
        if (!copy_to_user(sp, frame, sizeof(frame))) {
            process_exit(128 + SIGSEGV);
            return true;
        }
        regs[0] = sig;
        regs[1] = regs[2] = 0;
        regs[12] = act.sa_handler;
        regs[14] = sp;
        return true;
    }
    return false;
}

void process_deliver_terminal_signal(uint64_t result) {
    thread_t *t = sched_get_current_thread();
    process_t *p = t ? t->process : NULL;
    if (!p || p->pid <= 1 || !((t->thread_pending | p->pending_signals) & ~t->blocked_signals)) return;
    spinlock_acquire(&g_process_lock);
    if (!deliver_locked(t, result, t->blocked_signals)) spinlock_release(&g_process_lock);
}

unsigned int process_alarm(unsigned int seconds) {
    process_t *p = sched_get_current_process();
    uint32_t hz = pit_get_frequency();
    if (!hz) hz = 1000;
    spinlock_acquire(&g_process_lock);
    uint64_t now = pit_get_ticks();
    uint64_t left = p->alarm_ticks > now ? p->alarm_ticks - now : 0;
    p->alarm_ticks = seconds ? now + (uint64_t)seconds * hz : 0;
    /* A different thread may be suspended against the previous deadline. */
    wait_queue_wake_all(&p->wait_child);
    spinlock_release(&g_process_lock);
    return (left + hz - 1) / hz;
}

int process_sigsuspend(const sigset_t *mask) {
    thread_t *t = sched_get_current_thread();
    process_t *p = t->process;
    spinlock_acquire(&g_process_lock);
    uint32_t saved = t->blocked_signals;
    if (mask) t->blocked_signals = (uint32_t)*mask & ~((1U << SIGKILL) | (1U << SIGSTOP));
    for (;;) {
        uint64_t now = pit_get_ticks(), deadline = p->alarm_ticks;
        if (deadline && deadline <= now) {
            p->alarm_ticks = deadline = 0;
            send_signal_locked(p, SIGALRM);
        }
        if (deliver_locked(t, (uint64_t)-4, saved)) return -4; /* EINTR */

        /* An unmasked default stop resumes the wait after SIGCONT. Ignored
         * signals and unrelated child transitions must never return EINTR. */
        uint32_t pending = (t->thread_pending | p->pending_signals) & ~t->blocked_signals;
        while (pending) {
            int sig = __builtin_ctz(pending);
            uint32_t bit = 1U << sig;
            pending &= ~bit;
            t->thread_pending &= ~bit;
            p->pending_signals &= ~bit;
            if (p->signal_handlers[sig] == SIG_IGN) continue;
            if (p->signal_handlers[sig] != SIG_DFL) sig = SIGSEGV;
            if (STOP_SIGNALS & (1U << sig)) job_control_locked(p, sig);
            else if (sig != SIGCHLD && sig != SIGCONT && sig != SIGURG && sig != SIGWINCH) {
                request_exit_locked(p, 128 + sig, sig);
                spinlock_release(&g_process_lock);
                process_exit(p->exit_code);
                return -4;
            }
        }
        /* All signal senders and child transitions notify wait_child. Queue
         * before unlocking; commit also checks for a wake before parking. */
        wait_node_t wait;
        wait_queue_prepare(&p->wait_child, &wait, NULL);
        spinlock_release(&g_process_lock);
        uint32_t hz = pit_get_frequency();
        if (!hz) hz = 1000;
        uint64_t ms = deadline ? ((deadline - now) * 1000 + hz - 1) / hz : 0;
        wait_queue_commit_timeout(&p->wait_child, &wait, ms, deadline != 0);
        process_check_signals();
        spinlock_acquire(&g_process_lock);
    }
}

static int send_signal_locked(process_t *proc, int sig) {
    if (!live(proc) || sig < 0 || sig >= 32)
        return -1;
    if (sig == 0)
        return 0; /* Null signal: check process existence */

    if (sig == SIGCONT || (STOP_SIGNALS & (1U << sig))) cancel_opposite_locked(proc, sig);
    proc->pending_signals |= (1U << sig);
    signalfd_notify(proc, sig);
    uintptr_t handler = (sig == SIGKILL || sig == SIGSTOP) ? SIG_DFL : proc->signal_handlers[sig];

    if (handler == SIG_IGN ||
        ((sig == SIGCHLD || sig == SIGWINCH || sig == SIGURG || sig == SIGCONT) && handler == SIG_DFL)) {
        proc->pending_signals &= ~(1U << sig);
        return 0;
    }

    if ((sig != SIGKILL && sig != SIGSTOP)) {
        /* Masks are per-thread: deliver unless every live thread blocks it.
         * A fully-blocked signal stays pending for sigwait/signalfd. */
        bool all_blocked = true;
        list_node_t *tpos;
        list_for_each(tpos, &proc->threads) {
            thread_t *t = container_of(tpos, thread_t, proc_node);
            if (t->state != THREAD_ZOMBIE && !(t->blocked_signals & (1U << sig))) {
                all_blocked = false;
                break;
            }
        }
        if (all_blocked) {
            return 0;
        }
    }

    if (handler == SIG_DFL) {
        if (STOP_SIGNALS & (1U << sig)) {
            proc->pending_signals &= ~(1U << sig);
            job_control_locked(proc, sig);
            return 0;
        }
        /* Terminating signals */
        if (sig == SIGHUP || sig == SIGINT || sig == SIGQUIT || sig == SIGKILL || sig == SIGTERM || sig == SIGSEGV ||
            sig == SIGILL) {
            if (sig == SIGKILL || proc->status != PROCESS_STOPPED)
                request_exit_locked(proc, 128 + sig, sig);
            return 0;
        }
    }

    list_node_t *pos;
    list_for_each(pos, &proc->threads) {
        thread_t *t = list_entry(pos, thread_t, proc_node);
        if (t->state != THREAD_ZOMBIE && !(t->blocked_signals & (1U << sig))) {
            sched_unblock_thread(t);
            break;
        }
    }
    wait_queue_wake_all(&proc->wait_child);
    return 0;
}

int process_send_signal(process_t *proc, int sig) {
    spinlock_acquire(&g_process_lock);
    int result = send_signal_locked(proc, sig);
    spinlock_release(&g_process_lock);
    return result;
}

/* Group identifiers remain valid after their original leader exits. */
static bool session_group_locked(pid_t sid, pid_t pgid) {
    list_node_t *pos;
    list_for_each(pos, &g_process_list) {
        process_t *p = list_entry(pos, process_t, proc_list_node);
        if (p->sid == sid && p->pgid == pgid && p->status != PROCESS_DEAD) return true;
    }
    return false;
}

/* The devfs reference is dropped only after hangup has revoked every
 * association. Pin it here before allowing the pair to be reused. */
vfs_node_t *process_ctty_lookup(void) {
    process_t *p = sched_get_current_process();
    spinlock_acquire(&g_process_lock);
    vfs_node_t *node = p && p->has_ctty ? p->ctty : NULL;
    if (node && p->pty_session && vfs_pin_lookup(node)) node = NULL;
    spinlock_release(&g_process_lock);
    return node;
}

int process_console_acquire(vfs_node_t *node) {
    process_t *p = sched_get_current_process();
    if (!node || !p) return -25;
    spinlock_acquire(&g_process_lock);
    bool allowed = p->pid == p->sid && !p->pty_session &&
                   (!p->ctty || p->ctty->ops == node->ops);
    if (allowed) {
        p->ctty = node;
        p->has_ctty = true;
    }
    spinlock_release(&g_process_lock);
    return allowed ? 0 : -1;
}

static bool console_matches_locked(process_t *p, bool serial) {
    return p && p->ctty && !p->pty_session && (!strcmp(p->ctty->name, "serial") == serial);
}

int process_console_session(bool serial, pid_t *sid, pid_t group) {
    process_t *p = sched_get_current_process();
    spinlock_acquire(&g_process_lock);
    int rc = -25;
    if (console_matches_locked(p, serial)) {
        *sid = p->sid;
        rc = !group || session_group_locked(p->sid, group) ? 0 : -1;
    }
    spinlock_release(&g_process_lock);
    return rc;
}

int process_console_detach(bool serial) {
    process_t *p = sched_get_current_process();
    spinlock_acquire(&g_process_lock);
    bool match = console_matches_locked(p, serial);
    if (match && p->pid == p->sid) {
        list_node_t *pos;
        list_for_each(pos, &g_process_list) {
            process_t *member = list_entry(pos, process_t, proc_list_node);
            if (member->sid == p->sid && console_matches_locked(member, serial)) clear_ctty_locked(member);
        }
    } else if (match) clear_ctty_locked(p);
    spinlock_release(&g_process_lock);
    return match ? 0 : -25;
}

int process_ctty_acquire(pty_session_t *tty, bool steal) {
    process_t *p = sched_get_current_process();
    spinlock_acquire(&g_process_lock);
    int rc = -1;
    if (live(p) && !p->closing && p->pid == p->sid && p->sid > 1) {
        if (p->pty_session == tty) {
            rc = 0; /* Explicit TIOCSCTTY after open preserves the current job. */
        } else if (!p->has_ctty && (!tty->sid || (steal && !p->euid))) {
            release_session_locked(tty, false, false);
            tty->sid = p->sid;
            tty->foreground = p->pgid;
            p->pty_session = tty;
            p->ctty = tty->node;
            p->has_ctty = true;
            wake_terminal_locked(tty);
            rc = 0;
        }
    }
    spinlock_release(&g_process_lock);
    return rc;
}

int process_ctty_detach(pty_session_t *tty, bool hangup) {
    process_t *p = sched_get_current_process();
    spinlock_acquire(&g_process_lock);
    int rc = 0;
    if (hangup) {
        release_session_locked(tty, true, true);
    } else if (!p || p->pty_session != tty) {
        rc = -25;
    } else if (p->pid == tty->sid) {
        release_session_locked(tty, true, true);
    } else {
        clear_ctty_locked(p);
        wake_terminal_locked(tty);
    }
    spinlock_release(&g_process_lock);
    return rc;
}

int process_ctty_query(pty_session_t *tty, bool master, bool sid, pid_t *value) {
    process_t *p = sched_get_current_process();
    spinlock_acquire(&g_process_lock);
    bool allowed = (master || (p && p->pty_session == tty)) && (!sid || tty->sid);
    if (allowed) *value = sid ? tty->sid : tty->foreground;
    spinlock_release(&g_process_lock);
    return allowed ? 0 : -25;
}

int process_ctty_set_pgrp(pty_session_t *tty, pid_t pgid) {
    process_t *p = sched_get_current_process();
    spinlock_acquire(&g_process_lock);
    int rc = -25;
    if (p && p->pty_session == tty && p->sid == tty->sid) {
        rc = pgid <= 1 ? -22 : -1;
        list_node_t *pos;
        list_for_each(pos, &g_process_list) {
            process_t *member = list_entry(pos, process_t, proc_list_node);
            if (pgid > 1 && live(member) && member->sid == tty->sid && member->pgid == pgid) {
                tty->foreground = pgid;
                wake_terminal_locked(tty);
                rc = 0;
                break;
            }
        }
    }
    spinlock_release(&g_process_lock);
    return rc;
}

int process_ctty_background(pty_session_t *tty, int sig) {
    process_t *p = sched_get_current_process();
    spinlock_acquire(&g_process_lock);
    int rc = 0;
    if (p && p->pty_session == tty && p->pgid != tty->foreground) {
        uintptr_t handler = p->signal_handlers[sig];
        if (handler == SIG_IGN || (sched_get_current_thread()->blocked_signals & (1U << sig))) {
            rc = sig == SIGTTIN ? -5 : 0;
        } else {
            signal_group_locked(tty->sid, p->pgid, sig);
            rc = handler == SIG_DFL && !p->closing ? 1 : -4;
        }
    }
    spinlock_release(&g_process_lock);
    return rc;
}

int process_setpgid(pid_t pid, pid_t pgid) {
    process_t *curr = sched_get_current_process();
    if (!curr)
        return -1;

    if (pgid < 0)
        return -1; /* EINVAL */
    spinlock_acquire(&g_process_lock);
    process_t *target = pid ? find_locked(pid) : curr;
    int result = -3;
    if (target && (target == curr || target->ppid == curr->pid)) {
        if (!pgid) pgid = target->pid;
        result = -1;
        if (target->sid == curr->sid && target->sid != target->pid &&
            (pgid == target->pid || session_group_locked(target->sid, pgid))) {
            target->pgid = pgid;
            result = 0;
        }
    }
    spinlock_release(&g_process_lock);
    return result;
}

pid_t process_getpgid(pid_t pid) {
    process_t *curr = sched_get_current_process();
    if (!curr)
        return -1;

    spinlock_acquire(&g_process_lock);
    process_t *target = pid ? find_locked(pid) : curr;
    pid_t pgid = target ? target->pgid : -1;
    spinlock_release(&g_process_lock);
    return pgid;
}

pid_t process_setsid(void) {
    process_t *curr = sched_get_current_process();
    if (!curr)
        return -1;

    spinlock_acquire(&g_process_lock);
    /* Cannot become session leader if already process group leader */
    if (curr->pgid == curr->pid) {
        spinlock_release(&g_process_lock);
        return -1; /* EPERM */
    }

    curr->sid = curr->pid;
    curr->pgid = curr->pid;
    clear_ctty_locked(curr);
    spinlock_release(&g_process_lock);
    return curr->sid;
}

pid_t process_getsid(pid_t pid) {
    process_t *curr = sched_get_current_process();
    if (!curr)
        return -1;

    spinlock_acquire(&g_process_lock);
    process_t *target = pid ? find_locked(pid) : curr;
    pid_t sid = target ? target->sid : -1;
    spinlock_release(&g_process_lock);
    return sid;
}

int process_setgroups(size_t size, const gid_t *list) {
    process_t *curr = sched_get_current_process();
    if (!curr)
        return -1;
    if (curr->euid != 0)
        return -1; /* EPERM */
    if (size > NGROUPS_MAX)
        return -1; /* EINVAL */

    gid_t kgroups[NGROUPS_MAX];
    if (size > 0 && list) {
        if ((uintptr_t)list <= USER_ADDR_MAX) {
            if (!copy_from_user(kgroups, (uintptr_t)list, size * sizeof(gid_t)))
                return -14; /* -EFAULT */
        } else {
            memcpy(kgroups, list, size * sizeof(gid_t));
        }
    }

    spinlock_acquire(&g_process_lock);
    curr->ngroups = (int)size;
    if (size > 0 && list) {
        memcpy(curr->groups, kgroups, size * sizeof(gid_t));
    }
    spinlock_release(&g_process_lock);
    return 0;
}

int process_getgroups(size_t size, gid_t *list) {
    process_t *curr = sched_get_current_process();
    if (!curr)
        return -1;

    spinlock_acquire(&g_process_lock);
    int count = curr->ngroups;
    if (size == 0) {
        spinlock_release(&g_process_lock);
        return count;
    }
    if ((int)size < count) {
        spinlock_release(&g_process_lock);
        return -1; /* EINVAL */
    }
    gid_t kgroups[NGROUPS_MAX];
    memcpy(kgroups, curr->groups, count * sizeof(gid_t));
    spinlock_release(&g_process_lock);

    if (list) {
        if ((uintptr_t)list <= USER_ADDR_MAX) {
            if (!copy_to_user((uintptr_t)list, kgroups, count * sizeof(gid_t)))
                return -14; /* -EFAULT */
        } else {
            memcpy(list, kgroups, count * sizeof(gid_t));
        }
    }
    return count;
}

int process_getpriority(int which, id_t who, int *out_prio) {
    if (!out_prio)
        return -22; /* -EINVAL */

    process_t *curr = sched_get_current_process();
    if (!curr)
        return -3; /* -ESRCH */

    spinlock_acquire(&g_process_lock);

    int best_prio = 20;
    bool found = false;

    if (which == PRIO_PROCESS) {
        pid_t target_pid = (who == 0) ? curr->pid : (pid_t)who;
        list_node_t *pos;
        list_for_each(pos, &g_process_list) {
            process_t *p = container_of(pos, process_t, proc_list_node);
            if (p->pid == target_pid && p->status != PROCESS_DEAD) {
                best_prio = p->priority;
                found = true;
                break;
            }
        }
    } else if (which == PRIO_PGRP) {
        pid_t target_pgid = (who == 0) ? curr->pgid : (pid_t)who;
        list_node_t *pos;
        list_for_each(pos, &g_process_list) {
            process_t *p = container_of(pos, process_t, proc_list_node);
            if (p->pgid == target_pgid && p->status != PROCESS_DEAD) {
                if (p->priority < best_prio)
                    best_prio = p->priority;
                found = true;
            }
        }
    } else if (which == PRIO_USER) {
        uid_t target_uid = (who == 0) ? curr->uid : (uid_t)who;
        list_node_t *pos;
        list_for_each(pos, &g_process_list) {
            process_t *p = container_of(pos, process_t, proc_list_node);
            if (p->uid == target_uid && p->status != PROCESS_DEAD) {
                if (p->priority < best_prio)
                    best_prio = p->priority;
                found = true;
            }
        }
    } else {
        spinlock_release(&g_process_lock);
        return -22; /* -EINVAL */
    }

    spinlock_release(&g_process_lock);

    if (!found)
        return -3; /* -ESRCH */

    *out_prio = best_prio;
    return 0;
}

int process_setpriority(int which, id_t who, int prio) {
    if (prio < -20) prio = -20;
    if (prio > 19) prio = 19;

    process_t *curr = sched_get_current_process();
    if (!curr)
        return -3; /* -ESRCH */

    /* Lowering nice value (raising priority) requires superuser */
    if (prio < 0 && curr->euid != 0)
        return -13; /* -EACCES */

    spinlock_acquire(&g_process_lock);

    bool found = false;
    bool perm_denied = false;

    if (which == PRIO_PROCESS) {
        pid_t target_pid = (who == 0) ? curr->pid : (pid_t)who;
        list_node_t *pos;
        list_for_each(pos, &g_process_list) {
            process_t *p = container_of(pos, process_t, proc_list_node);
            if (p->pid == target_pid && p->status != PROCESS_DEAD) {
                found = true;
                if (curr->euid == 0 || curr->euid == p->uid || curr->uid == p->uid) {
                    p->priority = prio;
                } else {
                    perm_denied = true;
                }
                break;
            }
        }
    } else if (which == PRIO_PGRP) {
        pid_t target_pgid = (who == 0) ? curr->pgid : (pid_t)who;
        list_node_t *pos;
        list_for_each(pos, &g_process_list) {
            process_t *p = container_of(pos, process_t, proc_list_node);
            if (p->pgid == target_pgid && p->status != PROCESS_DEAD) {
                found = true;
                if (curr->euid == 0 || curr->euid == p->uid || curr->uid == p->uid) {
                    p->priority = prio;
                } else {
                    perm_denied = true;
                }
            }
        }
    } else if (which == PRIO_USER) {
        uid_t target_uid = (who == 0) ? curr->uid : (uid_t)who;
        list_node_t *pos;
        list_for_each(pos, &g_process_list) {
            process_t *p = container_of(pos, process_t, proc_list_node);
            if (p->uid == target_uid && p->status != PROCESS_DEAD) {
                found = true;
                if (curr->euid == 0 || curr->euid == p->uid || curr->uid == p->uid) {
                    p->priority = prio;
                } else {
                    perm_denied = true;
                }
            }
        }
    } else {
        spinlock_release(&g_process_lock);
        return -22; /* -EINVAL */
    }

    spinlock_release(&g_process_lock);

    if (!found)
        return -3; /* -ESRCH */
    if (perm_denied)
        return -1; /* -EPERM */

    return 0;
}

int process_sigaction(int sig, const struct sigaction *act, struct sigaction *oldact) {
    if (sig <= 0 || sig >= 32 || sig == SIGKILL || sig == SIGSTOP)
        return -22;
    process_t *curr = sched_get_current_process();
    if (!curr)
        return -1;

    struct sigaction kact;
    if (act && !copy_from_user(&kact, (uintptr_t)act, sizeof(kact))) return -14;

    struct sigaction koldact;

    spinlock_acquire(&g_process_lock);
    if (oldact) {
        memcpy(&koldact, &curr->sigactions[sig], sizeof(struct sigaction));
        koldact.sa_handler = curr->signal_handlers[sig];
    }
    if (act) {
        if (kact.sa_handler == SIG_IGN || (kact.sa_handler == SIG_DFL &&
            (sig == SIGCHLD || sig == SIGCONT || sig == SIGURG || sig == SIGWINCH))) {
            curr->pending_signals &= ~(1U << sig);
            list_node_t *pos;
            list_for_each(pos, &curr->threads) {
                thread_t *t = list_entry(pos, thread_t, proc_node);
                t->thread_pending &= ~(1U << sig);
            }
        }
        curr->sigactions[sig] = kact;
        curr->signal_handlers[sig] = kact.sa_handler;
    }
    spinlock_release(&g_process_lock);

    if (oldact && !copy_to_user((uintptr_t)oldact, &koldact, sizeof(koldact))) return -14;
    return 0;
}

int process_sigprocmask(int how, const sigset_t *set, sigset_t *oldset) {
    process_t *curr = sched_get_current_process();
    thread_t *self = sched_get_current_thread();
    if (!curr || !self)
        return -1;

    sigset_t kset = 0;
    if (set && !copy_from_user(&kset, (uintptr_t)set, sizeof(kset))) return -14;

    /* POSIX masks are per-thread; fork/exec inherit the calling thread's. */
    sigset_t koldset = 0;
    spinlock_acquire(&g_process_lock);
    koldset = self->blocked_signals;
    if (set && how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK) {
        spinlock_release(&g_process_lock);
        return -22; /* -EINVAL: bad 'how' */
    }
    if (set) {
        sigset_t mask = kset & ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
        if (how == SIG_BLOCK) {
            self->blocked_signals |= (uint32_t)mask;
        } else if (how == SIG_UNBLOCK) {
            self->blocked_signals &= ~(uint32_t)mask;
        } else if (how == SIG_SETMASK) {
            self->blocked_signals = (uint32_t)mask;
        }
    }
    spinlock_release(&g_process_lock);

    if (oldset && !copy_to_user((uintptr_t)oldset, &koldset, sizeof(koldset))) return -14;
    return 0;
}

int process_sigpending(sigset_t *set) {
    if (!set)
        return -1;
    process_t *curr = sched_get_current_process();
    thread_t *t = sched_get_current_thread();
    if (!curr)
        return -1;

    /* sigpending reports but never consumes: the union of process-directed
     * and calling-thread-private pending signals. */
    sigset_t kpending = 0;
    spinlock_acquire(&g_process_lock);
    kpending = curr->pending_signals;
    if (t)
        kpending |= t->thread_pending;
    spinlock_release(&g_process_lock);

    if (!copy_to_user((uintptr_t)set, &kpending, sizeof(kpending))) return -14;
    return 0;
}

int process_tkill(tid_t tid, int sig) {
    if (sig < 0 || sig >= 32)
        return -1;
    process_t *curr = sched_get_current_process();
    thread_t *self = sched_get_current_thread();
    if (!curr || !self)
        return -1;
    if (sig == 0) {
        /* Null signal: existence check for the thread. */
        bool found = false;
        list_node_t *pos;
        spinlock_acquire(&g_process_lock);
        list_for_each(pos, &curr->threads) {
            thread_t *t = container_of(pos, thread_t, proc_node);
            if (t->tid == tid) {
                found = true;
                break;
            }
        }
        spinlock_release(&g_process_lock);
        return found ? 0 : -3; /* -ESRCH */
    }

    thread_t *target = NULL;
    spinlock_acquire(&g_process_lock);
    list_node_t *pos;
    list_for_each(pos, &curr->threads) {
        thread_t *t = container_of(pos, thread_t, proc_node);
        if (t->tid == tid) {
            target = t;
            break;
        }
    }
    if (!target || target->state == THREAD_ZOMBIE) {
        spinlock_release(&g_process_lock);
        return -3; /* -ESRCH */
    }
    if (sig == SIGCONT || (STOP_SIGNALS & (1U << sig))) {
        int result = send_signal_locked(curr, sig);
        spinlock_release(&g_process_lock);
        return result;
    }
    target->thread_pending |= (1U << sig);
    uintptr_t handler = curr->signal_handlers[sig];
    bool fatal = (handler == SIG_DFL || sig == SIGKILL) &&
                 (sig == SIGHUP || sig == SIGINT || sig == SIGQUIT || sig == SIGKILL || sig == SIGTERM ||
                  sig == SIGSEGV || sig == SIGILL);
    spinlock_release(&g_process_lock);

    if (fatal) {
        /* A fatal thread-directed signal terminates the whole thread group. */
        return process_send_signal(curr, sig);
    }
    if (handler == SIG_IGN || ((sig == SIGCHLD || sig == SIGWINCH || sig == SIGURG) && handler == SIG_DFL)) {
        spinlock_acquire(&g_process_lock);
        if (target->state != THREAD_ZOMBIE)
            target->thread_pending &= ~(1U << sig);
        spinlock_release(&g_process_lock);
        return 0;
    }
    wait_queue_wake_all(&curr->wait_child);
    return 0;
}

int process_tgkill(pid_t tgid, tid_t tid, int sig) {
    if (sig < 0 || sig >= 32)
        return -1;
    /* Route to the thread; fatal signals terminate its whole group. */
    thread_t *target = NULL;
    spinlock_acquire(&g_process_lock);
    process_t *target_proc = tgid == 0 ? sched_get_current_process() : find_locked(tgid);
    if (live(target_proc)) {
        list_node_t *pos;
        list_for_each(pos, &target_proc->threads) {
            thread_t *t = container_of(pos, thread_t, proc_node);
            if (t->tid == tid) {
                target = t;
                break;
            }
        }
    }
    if (!target || target->state == THREAD_ZOMBIE) {
        spinlock_release(&g_process_lock);
        return -3; /* -ESRCH */
    }
    if (!sig) {
        spinlock_release(&g_process_lock);
        return 0;
    }
    if (sig == SIGCONT || (STOP_SIGNALS & (1U << sig))) {
        int result = send_signal_locked(target_proc, sig);
        spinlock_release(&g_process_lock);
        return result;
    }
    target->thread_pending |= (1U << sig);
    uintptr_t handler = target_proc->signal_handlers[sig];
    bool fatal = (handler == SIG_DFL || sig == SIGKILL) &&
                 (sig == SIGHUP || sig == SIGINT || sig == SIGQUIT || sig == SIGKILL || sig == SIGTERM ||
                  sig == SIGSEGV || sig == SIGILL);
    if (fatal) send_signal_locked(target_proc, sig);
    else wait_queue_wake_all(&target_proc->wait_child);
    spinlock_release(&g_process_lock);
    return 0;
}

int process_supervise_children(void) {
    process_t *p = sched_get_current_process();
    uint64_t flags;
    spinlock_acquire_irqsave(&g_process_lock, &flags);
    bool allowed = p->pid > 1 && !p->closing && !p->supervisor && !in_scope(p, p->pid);
    if (allowed) p->supervises_children = true;
    spinlock_release_irqrestore(&g_process_lock, flags);
    return allowed ? 0 : -1;
}

int process_register_scope(bool terminal) {
    process_t *p = sched_get_current_process();
    if (!p) return -1;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_process_lock, &flags);
    int result = 0;
    if (p->closing || p->status != PROCESS_ACTIVE) result = -3;
    else if (p->pid <= 1 || p->login_scope) result = -22;
    else if (terminal && (p->ppid != 1 || p->terminal_scope)) result = -1;
    else if (terminal) p->terminal_scope = p->pid;
    else p->login_scope = p->pid;
    spinlock_release_irqrestore(&g_process_lock, flags);
    return result;
}

/* Membership is immutable, and only inherited at publication. Closing every
 * member in one critical section therefore closes the entire scope, including
 * nested logins, even if the leader has already been reaped. */
int process_revoke_scope(pid_t leader) {
    thread_t *self = sched_get_current_thread();
    if (!self || leader <= 1) return -22;
    scope_wait_t wait = {.leader = leader};
    wait_queue_init(&wait.done);
    wait_node_t node;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_process_lock, &flags);
    list_node_t *pos;
    list_for_each(pos, &g_process_list) {
        process_t *p = list_entry(pos, process_t, proc_list_node);
        if (!in_scope(p, leader) || (!live(p) && p->status != PROCESS_EXITING))
            continue;
        request_exit_locked(p, 128 + SIGKILL, SIGKILL);
        wait.remaining++;
    }
    if (!wait.remaining || self->process->closing) {
        /* A member revoking itself must unwind, never wait for itself. */
        spinlock_release_irqrestore(&g_process_lock, flags);
        return 0;
    }
    list_add_tail(&g_scope_waits, &wait.node);
    wait_queue_prepare(&wait.done, &node, NULL);
    uint32_t saved = self->blocked_signals;
    self->blocked_signals |= 1U << SIGCHLD;
    spinlock_release_irqrestore(&g_process_lock, flags);

    /* One bounded wait, including concurrent exit owners. A stalled driver
     * must not report success or trap init in an endless kill/retry loop. */
    wait_queue_commit_timeout(&wait.done, &node, 30000, true);
    spinlock_acquire_irqsave(&g_process_lock, &flags);
    list_remove(&wait.node);
    uint32_t pending = (self->thread_pending | self->process->pending_signals) & ~self->blocked_signals;
    self->blocked_signals = saved;
    int result = !wait.remaining ? 0 : pending ? -4 : -110;
    spinlock_release_irqrestore(&g_process_lock, flags);
    return result;
}

void process_release_vfork(process_t *child) {
    spinlock_acquire(&g_process_lock);
    child->vfork_done = true;
    process_t *parent = find_locked(child->ppid);
    if (parent) wait_queue_wake_all(&parent->wait_child);
    spinlock_release(&g_process_lock);
}

void process_wait_vfork(process_t *parent, pid_t pid) {
    thread_t *self = sched_get_current_thread();
    spinlock_acquire(&g_process_lock);
    uint32_t saved = self->blocked_signals;
    self->blocked_signals = ~(1U << SIGKILL);
    while (!parent->closing) {
        process_t *child = find_locked(pid);
        if (!child || child->vfork_done) break;
        wait_node_t node;
        wait_queue_prepare(&parent->wait_child, &node, NULL);
        spinlock_release(&g_process_lock);
        wait_queue_commit_timeout(&parent->wait_child, &node, 0, false);
        spinlock_acquire(&g_process_lock);
    }
    self->blocked_signals = saved;
    spinlock_release(&g_process_lock);
}

/* Snapshot entries are individual PIDs, never kill(2) group selectors. */
static int signal_pid(pid_t pid, int sig) {
    if (pid <= 0) return -1;
    spinlock_acquire(&g_process_lock);
    int result = send_signal_locked(find_locked(pid), sig);
    spinlock_release(&g_process_lock);
    return result;
}

int process_kill(pid_t pid, int sig) {
    if (sig < 0 || sig >= 32)
        return -1;
    process_t *curr = sched_get_current_process();
    if (!curr)
        return -1;

    if (pid > 0) return signal_pid(pid, sig);

    /* Process Group or Broadcast Killing */
    int sent_count = 0;

    spinlock_acquire(&g_process_lock);
    list_node_t *pos;
    list_for_each(pos, &g_process_list) {
        process_t *p = container_of(pos, process_t, proc_list_node);
        if (!live(p))
            continue;

        bool target = false;
        if (pid == 0 && p->pgid == curr->pgid) {
            target = true;
        } else if (pid == -1 && p->pid > 1 && p != curr) {
            target = true;
        } else if (pid < -1 && p->pgid == -(int64_t)pid) {
            target = true;
        }

        if (target && !send_signal_locked(p, sig)) sent_count++;
    }
    spinlock_release(&g_process_lock);

    if (sent_count == 0 && pid == 0) {
        /* Fall back to current process if no other group members */
        return process_send_signal(curr, sig);
    }

    if (pid == -1) {
        return 0; /* POSIX broadcast kill succeeds even if no other active processes remain */
    }

    return (sent_count > 0) ? 0 : -1;
}

/* A remote CPU may still be completing its time slice. Don't acknowledge
 * the stop to the shell until every CPU has left the child's stacks. */
static bool stop_in_progress_locked(process_t *p) {
    list_node_t *pos;
    list_for_each(pos, &p->threads) {
        thread_t *t = list_entry(pos, thread_t, proc_node);
        if (__atomic_load_n(&t->running_cpu, __ATOMIC_ACQUIRE) != -1) return true;
    }
    return false;
}

static void snapshot_child_usage(process_t *p, struct child_usage *usage) {
    if (!usage) return;
    *usage = (struct child_usage){
        .cpu_ns = __atomic_load_n(&p->cpu_time_ns, __ATOMIC_RELAXED),
        .minflt = p->minflt, .majflt = p->majflt,
        .nvcsw = p->nvcsw, .nivcsw = p->nivcsw,
        .heap_kib = p->brk_current > p->brk_start ? (p->brk_current - p->brk_start) / 1024 : 0,
    };
}

pid_t process_waitpid(pid_t pid, int *status, int options, struct child_usage *usage) {
    process_t *curr = sched_get_current_process();
    if (!curr)
        return -1;

    while (1) {
        bool has_children = false;
        bool parking = false;
        spinlock_acquire(&g_process_lock);

        list_node_t *pos, *n;
        list_for_each_safe(pos, n, &g_process_list) {
            process_t *p = container_of(pos, process_t, proc_list_node);
            if (p->ppid == curr->pid) {
                bool pid_match = false;
                if (pid > 0) {
                    pid_match = (p->pid == pid);
                } else if (pid == -1) {
                    pid_match = true;
                } else if (pid == 0) {
                    pid_match = (p->pgid == curr->pgid);
                } else { /* pid < -1 */
                    pid_match = (p->pgid == -(int64_t)pid);
                }

                if (pid_match) {
                    has_children = true;
                    /* A pair of outstanding reports is ordered by the most
                     * recent transition. Neither report reaps the child. */
                    bool stopped = p->stop_event && (options & 2); /* WUNTRACED */
                    bool continued = p->continue_event && (options & 8); /* WCONTINUED */
                    if (live(p) && (stopped || continued)) {
                        /* WNOHANG handlers may have consumed the only SIGCHLD.
                         * The stop is already committed under g_process_lock. */
                        if (!(options & 1) && stopped && !continued && p->status == PROCESS_STOPPED && stop_in_progress_locked(p)) {
                            parking = true;
                            continue;
                        }
                        pid_t found_pid = p->pid;
                        if (stopped && (!continued || p->status == PROCESS_ACTIVE)) {
                            p->stop_event = false;
                            if (status) *status = (p->stop_signal << 8) | 0x7f;
                        } else {
                            p->continue_event = false;
                            if (status) *status = 0xffff;
                        }
                        snapshot_child_usage(p, usage);
                        spinlock_release(&g_process_lock);
                        return found_pid;
                    }
                    if (p->status == PROCESS_ACTIVE) {
                        if (pid > 0) {
                            g_foreground_proc = p;
                        }
                    } else if (p->status == PROCESS_ZOMBIE) {
                        pid_t found_pid = p->pid;
                        if (status) {
                            if (p->term_sig > 0) {
                                *status = (p->term_sig & 0x7F);
                            } else {
                                *status = ((p->exit_code & 0xFF) << 8);
                            }
                        }

                        if (g_foreground_proc == p) {
                            g_foreground_proc = NULL;
                        }

                        /* Remove child from process list */
                        list_remove(&p->proc_list_node);

                        /* Check if any other zombie children remain; if not, clear SIGCHLD */
                        bool other_zombies = false;
                        list_node_t *chk;
                        list_for_each(chk, &g_process_list) {
                            process_t *other = container_of(chk, process_t, proc_list_node);
                            if (other->ppid == curr->pid && other->status == PROCESS_ZOMBIE) {
                                other_zombies = true;
                                break;
                            }
                        }
                        if (!other_zombies && (curr->pid == 1 || curr->signal_handlers[SIGCHLD] <= SIG_IGN)) {
                            curr->pending_signals &= ~(1U << SIGCHLD);
                        }

                        spinlock_release(&g_process_lock);

                        /* Free child resources outside g_process_lock to prevent lock recursion */
                        process_close_all_fds(p);

                        /* Free child threads and their kernel stacks */
                        list_node_t *tpos, *tnext;
                        list_for_each_safe(tpos, tnext, &p->threads) {
                            thread_t *t = container_of(tpos, thread_t, proc_node);
                            list_remove(&t->proc_node);
                            sched_wait_retired(t);
                            if (t->kernel_stack_bottom) {
                                pmm_free_pages(VIRT_TO_PHYS(t->kernel_stack_bottom), KERNEL_STACK_SIZE / PAGE_SIZE);
                            }
                            kfree(t);
                        }

                        snapshot_child_usage(p, usage);
                        if (p->pagemap) {
                            vmm_destroy_address_space(p->pagemap);
                            p->pagemap = NULL;
                        }
                        kfree(p);

                        return found_pid;
                    }
                }
            }
        }

        if (!has_children) {
            if (curr->pid == 1 || curr->signal_handlers[SIGCHLD] <= SIG_IGN)
                curr->pending_signals &= ~(1U << SIGCHLD);
            spinlock_release(&g_process_lock);
            return -10; /* -ECHILD */
        }

        /* Check for pending unblocked interrupting signals (excluding SIGCHLD).
         * Includes the waiting thread's private signals (tkill/tgkill) and
         * filters by its own mask. */
        thread_t *waiter = sched_get_current_thread();
        uint32_t all_pending = curr->pending_signals;
        uint32_t waiter_mask = 0;
        if (waiter) {
            all_pending |= waiter->thread_pending;
            waiter_mask = waiter->blocked_signals;
        }
        uint32_t interrupting = all_pending & ~(waiter_mask | (1U << SIGCHLD));
        if (interrupting != 0) {
            spinlock_release(&g_process_lock);
            return -4; /* -EINTR */
        }

        if (options & 1) { /* WNOHANG */
            spinlock_release(&g_process_lock);
            return 0;
        }

        /* Register before dropping the lock so neither an exiting child nor
         * a shutdown signal to init can wake us between the check and wait. */
        wait_node_t wait;
        wait_queue_prepare(&curr->wait_child, &wait, NULL);
        /* Non-selected child events wake the scan, but must not keep an
         * ordinary wait runnable just because SIGCHLD remains pending. */
        uint32_t saved = waiter->blocked_signals;
        waiter->blocked_signals |= 1U << SIGCHLD;
        spinlock_release(&g_process_lock);
        wait_queue_commit_timeout(&curr->wait_child, &wait, 1, parking);
        spinlock_acquire(&g_process_lock);
        waiter->blocked_signals = saved;
        spinlock_release(&g_process_lock);
    }
}

bool process_inspect(pid_t pid, void (*visit)(process_t *, void *), void *ctx) {
    spinlock_acquire(&g_process_lock);
    process_t *p = find_locked(pid);
    bool found = p != NULL;
    if (found && visit) visit(p, ctx);
    spinlock_release(&g_process_lock);
    return found;
}

/* Drain readers of the old page tables before exec frees them. */
pagemap_t *process_exec_image(process_t *proc, pagemap_t *map, uintptr_t brk, const char *name) {
    spinlock_acquire(&g_process_lock);
    pagemap_t *old = proc->pagemap;
    proc->pagemap = map;
    proc->brk_start = proc->brk_current = brk;
    proc->mmap_current = 0x0000600000000000ULL;
    strncpy(proc->name, name, sizeof(proc->name) - 1);
    spinlock_release(&g_process_lock);
    return old;
}

process_t *process_get_by_pid(pid_t pid) {
    spinlock_acquire(&g_process_lock);
    process_t *p = find_locked(pid);
    spinlock_release(&g_process_lock);
    return p;
}

thread_t *process_get_thread_by_tid(process_t *proc, tid_t tid) {
    if (!proc)
        return NULL;
    spinlock_acquire(&g_process_lock);
    list_node_t *pos;
    list_for_each(pos, &proc->threads) {
        thread_t *t = container_of(pos, thread_t, proc_node);
        if (t->tid == tid) {
            spinlock_release(&g_process_lock);
            return t;
        }
    }
    spinlock_release(&g_process_lock);
    return NULL;
}

size_t process_get_tid_list(process_t *proc, tid_t *buf, size_t max_count) {
    if (!proc || !buf || max_count == 0)
        return 0;
    spinlock_acquire(&g_process_lock);
    size_t count = 0;
    list_node_t *pos;
    list_for_each(pos, &proc->threads) {
        if (count >= max_count)
            break;
        thread_t *t = container_of(pos, thread_t, proc_node);
        if (t->state != THREAD_ZOMBIE) {
            buf[count++] = t->tid;
        }
    }
    spinlock_release(&g_process_lock);
    return count;
}

size_t process_get_list(proc_info_t *buf, size_t max_count) {
    if (!buf || max_count == 0)
        return 0;
    spinlock_acquire(&g_process_lock);
    size_t count = 0;
    list_node_t *pos;
    list_for_each(pos, &g_process_list) {
        if (count >= max_count)
            break;
        process_t *p = container_of(pos, process_t, proc_list_node);
        buf[count].pid = p->pid;
        buf[count].ppid = p->ppid;
        buf[count].uid = p->uid;
        buf[count].gid = p->gid;
        buf[count].state = (int)p->status;
        strncpy(buf[count].name, p->name, sizeof(buf[count].name) - 1);
        buf[count].name[sizeof(buf[count].name) - 1] = '\0';
        count++;
    }
    spinlock_release(&g_process_lock);
    return count;
}
