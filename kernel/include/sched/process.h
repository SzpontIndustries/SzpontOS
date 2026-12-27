#ifndef SZPONTOS_SCHED_PROCESS_H
#define SZPONTOS_SCHED_PROCESS_H

#include <kernel/types.h>
#include <kernel/list.h>
#include <kernel/signal.h>
#include <mm/vmm.h>
#include <fs/vfs.h>
#include <sched/thread.h>
#include <sched/waitqueue.h>

#define MAX_FD 256
#define NGROUPS_MAX 32
#define RLIM_NLIMITS 16
#define RLIM_INFINITY ((uint64_t)-1)

#define RLIMIT_CPU 0
#define RLIMIT_FSIZE 1
#define RLIMIT_DATA 2
#define RLIMIT_STACK 3
#define RLIMIT_CORE 4
#define RLIMIT_RSS 5
#define RLIMIT_NPROC 6
#define RLIMIT_NOFILE 7
#define RLIMIT_MEMLOCK 8
#define RLIMIT_AS 9

#define PRIO_PROCESS 0
#define PRIO_PGRP    1
#define PRIO_USER    2

struct rlimit_k {
    uint64_t rlim_cur;
    uint64_t rlim_max;
};
typedef struct rlimit_k rlimit_k_t;

/* EXITING is not waitable: its owner still uses the thread list and resources. */
typedef enum { PROCESS_ACTIVE = 0, PROCESS_ZOMBIE = 1, PROCESS_DEAD = 2, PROCESS_EXITING = 3, PROCESS_STOPPED = 4 } process_status_t;

/* Embedded in a PTY pair. Ownership and membership are serialized by
 * g_process_lock; the driver always takes the pair lock first. */
typedef struct pty_session {
    vfs_node_t *node;
    pid_t sid, foreground;
    wait_queue_t *input, *output;
} pty_session_t;

typedef struct process {
    pid_t pid;
    pid_t ppid;
    pid_t pgid;
    pid_t sid;
    pid_t terminal_scope, login_scope;
    pid_t supervisor;
    bool supervises_children;
    /* Sticky publication barrier for scope revocation and group exit. */
    bool closing;
    bool has_ctty;
    vfs_node_t *ctty;
    pty_session_t *pty_session;

    uid_t uid;
    gid_t gid;
    uid_t euid;
    gid_t egid;
    uid_t suid;
    gid_t sgid;

    gid_t groups[NGROUPS_MAX];
    int ngroups;

    char name[64];
    process_status_t status;

    pagemap_t *pagemap;

    file_descriptor_t *fds[MAX_FD];
    bool fd_cloexec[MAX_FD];
    char cwd[256];
    struct vfs_mount *cwd_mount;
    struct vfs_mapping *file_mappings;
    mode_t umask;
    bool no_new_privs; /* PR_SET_NO_NEW_PRIVS: sticky, inherited by fork() and kept across execve() */
    bool dumpable;     /* PR_SET_DUMPABLE / PR_GET_DUMPABLE (suid_dumpable) */
    uint64_t alarm_ticks;

    uintptr_t brk_start;
    uintptr_t brk_current;
    uintptr_t mmap_current;

    /* Shared Memory Mappings (SYSV SHM / Zero-Copy) */
    struct {
        int shmid;
        uintptr_t vaddr;
        size_t size;
        bool active;
    } shm_mappings[32];

    /* memfd(2) MAP_SHARED tracking list */
    struct memfd_mapping *memfd_mappings;

    int exit_code;
    int term_sig;
    int priority; /* Nice value: -20 (highest) to 19 (lowest), default 0 */
    uint64_t start_time_ns; /* Monotonic creation time, preserved across exec. */
    uint64_t cpu_time_ns;   /* All threads, including those already retired. */
    bool stop_event;
    bool continue_event;
    uint8_t stop_signal;
    wait_queue_t wait_child;

    /* Resource Limits */
    rlimit_k_t rlimits[RLIM_NLIMITS];

    /* Resource Accounting */
    uint64_t minflt;
    uint64_t majflt;
    uint64_t nvcsw;
    uint64_t nivcsw;

    uint32_t pending_signals; /* Process-directed pending set */
    /* NOTE: the signal mask is per-thread (thread_t.blocked_signals). */
    uintptr_t signal_handlers[32];
    struct sigaction sigactions[32];
    bool vfork_done; /* Set when a vfork child execs/exits so the blocked parent resumes */

    list_node_t threads;
    list_node_t proc_list_node;
} process_t;

typedef struct proc_info {
    pid_t pid;
    pid_t ppid;
    uid_t uid;
    gid_t gid;
    int state;
    char name[64];
} proc_info_t;

void process_init(void);
process_t *process_create(const char *name);
process_t *process_alloc_child(process_t *parent);
bool process_publish_child(process_t *parent, process_t *child, thread_t *first);
void process_wait_vfork(process_t *parent, pid_t pid);
void process_release_vfork(process_t *child);
bool process_exit_pending(void);
void process_exit(int exit_code);
void process_destroy_unstarted(process_t *proc);
struct child_usage {
    uint64_t cpu_ns, minflt, majflt, nvcsw, nivcsw, heap_kib;
};
pid_t process_waitpid(pid_t pid, int *status, int options, struct child_usage *usage);
process_t *process_get_by_pid(pid_t pid);
/* Callback runs under the process list lock: no sleeping, re-entry or
 * retaining borrowed process/thread pointers. NULL checks existence only. */
bool process_inspect(pid_t pid, void (*visit)(process_t *, void *), void *ctx);
pagemap_t *process_exec_image(process_t *proc, pagemap_t *map, uintptr_t brk, const char *name);
tid_t process_alloc_tid(void);
bool process_attach_thread(process_t *proc, thread_t *t);
bool process_is_main_thread(process_t *proc, thread_t *t);
thread_t *process_get_thread_by_tid(process_t *proc, tid_t tid);
size_t process_get_tid_list(process_t *proc, tid_t *buf, size_t max_count);
int process_send_signal(process_t *proc, int sig);
int process_kill(pid_t pid, int sig);
int process_tkill(tid_t tid, int sig);
int process_tgkill(pid_t tgid, tid_t tid, int sig);
process_t *process_get_foreground(void);
void process_set_foreground(process_t *proc);
void process_signal_ctty(pty_session_t *tty, int sig);
void process_signal_pgrp(pid_t pgid, int sig);
int process_ctty_set_pgrp(pty_session_t *tty, pid_t pgid);
int process_ctty_query(pty_session_t *tty, bool master, bool sid, pid_t *value);
int process_ctty_acquire(pty_session_t *tty, bool steal);
int process_ctty_detach(pty_session_t *tty, bool hangup);
int process_ctty_background(pty_session_t *tty, int sig);
vfs_node_t *process_ctty_lookup(void);
int process_console_acquire(vfs_node_t *node);
int process_console_detach(bool serial);
int process_console_session(bool serial, pid_t *sid, pid_t group);
void process_check_signals(void);
void process_exec_signals(void);
void process_deliver_terminal_signal(uint64_t result);
size_t process_get_list(proc_info_t *buf, size_t max_count);

int process_setpgid(pid_t pid, pid_t pgid);
pid_t process_getpgid(pid_t pid);
pid_t process_setsid(void);
pid_t process_getsid(pid_t pid);
int process_register_scope(bool terminal);
int process_supervise_children(void);
int process_revoke_scope(pid_t leader);

int process_setgroups(size_t size, const gid_t *list);
int process_getgroups(size_t size, gid_t *list);

int process_getpriority(int which, id_t who, int *out_prio);
int process_setpriority(int which, id_t who, int prio);

int process_sigaction(int sig, const struct sigaction *act, struct sigaction *oldact);
int process_sigprocmask(int how, const sigset_t *set, sigset_t *oldset);
int process_sigpending(sigset_t *set);
int process_sigsuspend(const sigset_t *mask);
unsigned int process_alarm(unsigned int seconds);
void process_close_all_fds(process_t *proc);
bool process_boot_isolated(process_t *proc);

#endif /* SZPONTOS_SCHED_PROCESS_H */
