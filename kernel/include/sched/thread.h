#ifndef SZPONTOS_SCHED_THREAD_H
#define SZPONTOS_SCHED_THREAD_H

#include <kernel/types.h>
#include <kernel/list.h>
#include <fs/vfs.h>

typedef int32_t tid_t;
struct process;

#define KERNEL_STACK_SIZE (32 * 1024)

typedef enum {
    THREAD_READY = 0,
    THREAD_RUNNING = 1,
    THREAD_BLOCKED = 2,
    THREAD_SLEEPING = 3,
    THREAD_ZOMBIE = 4,
    THREAD_STOPPED = 5
} thread_state_t;

typedef struct thread {
    tid_t tid;
    struct process *process;
    thread_state_t state;
    volatile int32_t running_cpu;  /* CPU ID currently executing this thread, or -1 */

    uintptr_t kernel_stack_bottom; /* KERNEL_STACK_SIZE allocated stack base */
    uintptr_t kernel_stack_top;    /* Top of kernel stack (TSS.rsp0) */
    uintptr_t rsp;                 /* Current saved kernel RSP during switch */
    uintptr_t user_stack;          /* User mode stack pointer */
    uintptr_t user_entry;          /* User mode entry point (RIP) */
    uintptr_t fs_base;             /* Thread-Local Storage (TLS) FS base */
    uintptr_t clear_child_tid;     /* Pointer to clear and wake on thread exit */
    uintptr_t robust_head;         /* struct robust_list_head* for set_robust_list(2) */
    size_t robust_len;             /* sizeof(struct robust_list_head), 24 on LP64 */
    uintptr_t rseq_ptr;            /* struct rseq* for rseq(2), 0 when unregistered */
    uint32_t rseq_len;             /* Must be 32 when registered */
    uint32_t rseq_flags;           /* Reserved, currently always 0 */
    uint32_t rseq_sig;             /* Abort signature, stored but not enforced */
    int pdeathsig;                 /* PR_SET_PDEATHSIG signal, 0 = disabled */
    uint32_t thread_pending;       /* Thread-private pending signals (tkill/tgkill) */
    uint32_t blocked_signals;      /* Per-thread signal mask (sigprocmask/pthread_sigmask) */

    uint64_t sleep_until_tick;
    uint64_t scheduled_at_ns;      /* Monotonic timestamp (ns) when thread started running */
    uintptr_t futex_uaddr;
    struct process *futex_proc;
    int exit_code;
    char name[16];                 /* PR_SET_NAME; empty means inherit the process name */

    uint8_t fpu_state[512] __attribute__((aligned(16)));

    list_node_t sched_node;
    list_node_t proc_node;
    list_node_t futex_node;
    uint32_t lookup_mounts; /* Transient VFS references held until syscall return. */
    struct vfs_lookup_ref *lookup_nodes;
    vfs_dirent_t dirent;
    uint64_t start_time_ns;
    uint64_t cpu_time_ns;
} thread_t;

thread_t *thread_create(struct process *proc, void (*entry_point)(void), bool is_user);
thread_t *thread_create_with_context(struct process *proc, void (*entry_point)(void),
                                     uintptr_t user_entry, uintptr_t user_stack);
void thread_exit(int code);
void thread_sleep(uint32_t ms);

#endif /* SZPONTOS_SCHED_THREAD_H */
