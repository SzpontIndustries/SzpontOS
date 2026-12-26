/*
 * SzpontOS - POSIX Threads (pthreads) Core Implementation
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <sys/syscall.h>
#include "tls.h"

#define ARCH_SET_FS 0x1002
#define DEFAULT_STACK_SIZE (64 * 1024)
#define MAX_PTHREAD_KEYS 64

extern int __clone(int (*fn)(void *), void *child_stack, int flags, void *arg, int *ptid, void *tls, int *ctid);
extern int64_t __syscall1(int64_t num, int64_t a1);
extern int64_t __syscall3(int64_t num, int64_t a1, int64_t a2, int64_t a3);
extern int64_t __syscall4(int64_t num, int64_t a1, int64_t a2, int64_t a3, int64_t a4);

static inline int futex_wait(volatile int *addr, int val, const struct timespec *to) {
    return (int)__syscall4(SYS_futex, (int64_t)addr, 0 /* FUTEX_WAIT */, val, (int64_t)to);
}

static inline int futex_wake(volatile int *addr, int count) {
    return (int)__syscall4(SYS_futex, (int64_t)addr, 1 /* FUTEX_WAKE */, count, 0);
}

typedef struct pthread_key_entry {
    int in_use;
    void (*destructor)(void *);
} pthread_key_entry_t;

static pthread_key_entry_t g_keys[MAX_PTHREAD_KEYS];
static pthread_spinlock_t g_key_lock = 0;

/* Preserve the kernel and dlopen descriptor ABI for non-static modules. */
__attribute__((visibility("default"))) szpont_tls_module_t __szpont_tls_modules[64] = {0};
__attribute__((visibility("default"))) size_t __szpont_tls_mod_count = 0;

typedef struct __pthread_internal {
    tls_tcb_t *tp;
    void *start_module;
    pthread_t tid;
    void *(*start_routine)(void *);
    void *arg;
    void *retval;
    int detached;
    volatile int clear_child_tid;
    volatile int ready; /* Publication gate: child spins until parent stores tids */
    void *stack_base;
    size_t stack_size;
    void *tsd[MAX_PTHREAD_KEYS];
    char name[16];
    int cancel_state;
    int cancel_type;
    int cancel_pending;
    void *dynamic[64];
    int joining;
    struct __pthread_internal *next;
} pthread_internal_t;

static pthread_internal_t *g_thread_list = NULL;
static pthread_spinlock_t g_list_lock = 0;
static pthread_internal_t g_main_thread;
static const tls_layout_t legacy_layout = {.align = 16};
static tls_tcb_t legacy_tp;
static int g_pthreads_initialized = 0;

static void adopt_main(tls_tcb_t *tp) {
    tp->thread = &g_main_thread;
    g_main_thread.tp = tp;
    g_main_thread.tid = (pthread_t)getpid();
    g_main_thread.clear_child_tid = (int)g_main_thread.tid;
    strncpy(g_main_thread.name, "main", sizeof(g_main_thread.name) - 1);
    g_main_thread.cancel_state = PTHREAD_CANCEL_ENABLE;
    g_main_thread.cancel_type = PTHREAD_CANCEL_DEFERRED;
    g_thread_list = &g_main_thread;
    g_pthreads_initialized = 1;
}

const ld_ops_t *__szpont_ld_ops;

extern void __szpont_finalize_image(uintptr_t, size_t);

image_finalizer_t __szpont_tls_start(tls_tcb_t *tp, char **env, void (*fini)(void), const ld_ops_t *ops) {
    if (ops->version != SZPONT_LD_ABI || ops->size < sizeof(*ops)) abort();
    __szpont_ld_ops = ops;
    environ = env;
    __szpont_tls_mod_count = tp->layout->count + 1;
    adopt_main(tp);
    if (atexit(fini)) abort();
    return __szpont_finalize_image;
}

static void pthread_init_main_thread(void) {
    if (g_pthreads_initialized) return;
    legacy_tp.self = &legacy_tp;
    legacy_tp.dtv = legacy_tp.slots;
    legacy_tp.layout = &legacy_layout;
    if (arch_prctl(ARCH_SET_FS, (unsigned long)&legacy_tp)) abort();
    adopt_main(&legacy_tp);
}

static inline pthread_internal_t *get_current_thread(void) {
    if (!g_pthreads_initialized) {
        pthread_init_main_thread();
    }
    tls_tcb_t *tp;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(tp));
    return tp->thread;
}

tls_tcb_t *__szpont_current_tp(void) {
    return get_current_thread()->tp;
}

static int __pthread_trampoline(void *arg) {
    pthread_internal_t *t = (pthread_internal_t *)arg;

    /* Publication gate: wait until the creator has stored tids and linked
     * us into the thread list. Prevents exit-before-publish races where the
     * child clears clear_child_tid before the parent records it. */
    while (__atomic_load_n(&t->ready, __ATOMIC_ACQUIRE) == 0) {
        __builtin_ia32_pause();
    }

    void *ret = t->start_routine(t->arg);
    pthread_exit(ret);
    return 0;
}

static void release_thread(pthread_internal_t *t) {
    if (t == &g_main_thread) return;
    for (size_t i = 0; i < 64; ++i)
        if (t->dynamic[i]) free(t->dynamic[i]);
    free(t->tp->allocation);
    free(t->stack_base);
    free(t);
}

/* Only another thread can reclaim a detached stack, after kernel TID clear. */
static void reap_detached(void) {
    pthread_internal_t *dead = NULL;
    while (__sync_lock_test_and_set(&g_list_lock, 1)) __builtin_ia32_pause();
    pthread_internal_t **link = &g_thread_list;
    while (*link) {
        pthread_internal_t *t = *link;
        if (t->detached && !__atomic_load_n(&t->clear_child_tid, __ATOMIC_ACQUIRE)) {
            *link = t->next;
            t->next = dead;
            dead = t;
        } else link = &t->next;
    }
    __sync_lock_release(&g_list_lock);
    while (dead) {
        pthread_internal_t *next = dead->next;
        release_thread(dead);
        dead = next;
    }
}

int pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start_routine)(void *), void *arg) {
    if (!thread || !start_routine)
        return EINVAL;
    pthread_init_main_thread();
    reap_detached();

    size_t stack_size = (attr && attr->stacksize) ? attr->stacksize : DEFAULT_STACK_SIZE;
    void *stack_base = malloc(stack_size);
    if (!stack_base)
        return ENOMEM;

    pthread_internal_t *t = (pthread_internal_t *)malloc(sizeof(pthread_internal_t));
    if (!t) {
        free(stack_base);
        return ENOMEM;
    }
    memset(t, 0, sizeof(pthread_internal_t));
    t->start_routine = start_routine;
    t->arg = arg;
    t->detached = (attr && attr->detachstate == PTHREAD_CREATE_DETACHED) ? 1 : 0;
    t->stack_base = stack_base;
    t->stack_size = stack_size;
    const tls_layout_t *layout = g_main_thread.tp->layout;
    void *memory = calloc(1, tls_bytes(layout));
    if (!memory) {
        free(stack_base);
        free(t);
        return ENOMEM;
    }
    t->tp = tls_install(memory, layout);
    t->tp->thread = t;
    t->tp->stack_guard = g_main_thread.tp->stack_guard;
    t->cancel_state = PTHREAD_CANCEL_ENABLE;
    t->cancel_type = PTHREAD_CANCEL_DEFERRED;
    strncpy(t->name, "worker", sizeof(t->name) - 1);

    /* Align stack pointer to 16 bytes */
    uintptr_t stack_top = (uintptr_t)stack_base + stack_size - 16;
    stack_top &= ~15ULL;

    int flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SETTLS | CLONE_PARENT_SETTID |
                CLONE_CHILD_CLEARTID;

    int child_tid = 0;
    __atomic_store_n(&t->ready, 0, __ATOMIC_RELAXED);
    if (__szpont_ld_ops) t->start_module = __szpont_ld_ops->pin((void *)start_routine);
    int res = __clone(__pthread_trampoline, (void *)stack_top, flags, t, &child_tid, t->tp, (int *)&t->clear_child_tid);
    if (res < 0 || child_tid <= 0) {
        if (t->start_module) __szpont_ld_ops->unpin(t->start_module);
        release_thread(t);
        return EAGAIN;
    }

    t->tid = (pthread_t)child_tid;
    t->clear_child_tid = child_tid;
    *thread = t->tid;

    /* Register thread in global list */
    while (__sync_lock_test_and_set(&g_list_lock, 1)) {
        __builtin_ia32_pause();
    }
    t->next = g_thread_list;
    g_thread_list = t;
    __sync_lock_release(&g_list_lock);

    /* Publish: the child spins in the trampoline until tids and the list
     * link are visible, so it can neither exit nor clear the TID word early. */
    __atomic_store_n(&t->ready, 1, __ATOMIC_RELEASE);

    return 0;
}

void __pthread_run_destructors(void) {
    if (!g_pthreads_initialized) return;
    pthread_internal_t *self = get_current_thread();
    for (int pass = 0; pass < 4; ++pass) {
        int ran = 0;
        for (int i = 0; i < MAX_PTHREAD_KEYS; i++) {
            if (!self->tsd[i]) continue;
            while (__sync_lock_test_and_set(&g_key_lock, 1)) __builtin_ia32_pause();
            void (*destroy)(void *) = g_keys[i].in_use ? g_keys[i].destructor : NULL;
            __sync_lock_release(&g_key_lock);
            if (destroy) {
                void *val = self->tsd[i];
                self->tsd[i] = NULL;
                destroy(val);
                ran = 1;
            }
        }
        if (!ran) break;
    }
}

void pthread_exit(void *retval) {
    pthread_internal_t *self = get_current_thread();
    self->retval = retval;
    __pthread_run_destructors();
    if (__szpont_ld_ops) {
        if (self->start_module) __szpont_ld_ops->unpin(self->start_module);
        __szpont_ld_ops->thread_exit();
    }

    /* Terminate calling thread (SYS_exit clears clear_child_tid and futex-wakes joiners) */
    __syscall1(SYS_exit, 0);
    while (1) {
        sched_yield();
    }
}

int pthread_join(pthread_t thread, void **retval) {
    pthread_init_main_thread();

    while (__sync_lock_test_and_set(&g_list_lock, 1)) {
        __builtin_ia32_pause();
    }
    pthread_internal_t *curr = g_thread_list;
    while (curr && curr->tid != thread) {
        curr = curr->next;
    }
    int error = !curr ? ESRCH : curr->detached || curr->joining ? EINVAL :
                curr == get_current_thread() ? EDEADLK : 0;
    if (!error) curr->joining = 1;
    __sync_lock_release(&g_list_lock);
    if (error) return error;

    /* Wait on clear_child_tid futex until the child thread exits.
     * Atomic snapshot + value-checked wait: the kernel clears the word then
     * wakes, so a mismatch means "already exited" (EAGAIN) and a match means
     * we are queued before any future clear. No missed wake either way. */
    for (;;) {
        int observed = __atomic_load_n(&curr->clear_child_tid, __ATOMIC_ACQUIRE);
        if (observed == 0)
            break;
        futex_wait(&curr->clear_child_tid, observed, NULL);
    }

    if (retval) {
        *retval = curr->retval;
    }

    /* Unlink from thread list */
    while (__sync_lock_test_and_set(&g_list_lock, 1)) {
        __builtin_ia32_pause();
    }
    if (g_thread_list == curr) {
        g_thread_list = curr->next;
    } else {
        pthread_internal_t *prev = g_thread_list;
        while (prev && prev->next != curr)
            prev = prev->next;
        if (prev)
            prev->next = curr->next;
    }
    __sync_lock_release(&g_list_lock);

    release_thread(curr);
    reap_detached();

    return 0;
}

int pthread_detach(pthread_t thread) {
    pthread_init_main_thread();

    while (__sync_lock_test_and_set(&g_list_lock, 1)) {
        __builtin_ia32_pause();
    }
    pthread_internal_t *curr = g_thread_list;
    while (curr && curr->tid != thread) {
        curr = curr->next;
    }
    int error = !curr ? ESRCH : curr->joining || curr->detached ? EINVAL : 0;
    if (!error) curr->detached = 1;
    __sync_lock_release(&g_list_lock);
    if (!error) reap_detached();
    return error;
}

pthread_t pthread_self(void) {
    return get_current_thread()->tid;
}

int pthread_kill(pthread_t thread, int sig) {
    if (sig < 0 || sig >= NSIG)
        return EINVAL;
    pthread_init_main_thread();
    /* Verify the thread belongs to this process before trapping to kernel. */
    while (__sync_lock_test_and_set(&g_list_lock, 1)) {
        __builtin_ia32_pause();
    }
    pthread_internal_t *curr = g_thread_list;
    while (curr && curr->tid != thread) {
        curr = curr->next;
    }
    __sync_lock_release(&g_list_lock);
    if (!curr)
        return ESRCH;
    long ret = __syscall3(SYS_tgkill, (int64_t)getpid(), (int64_t)thread, (int64_t)sig);
    if (ret < 0)
        return (ret == -3) ? ESRCH : EINVAL;
    return 0;
}

int pthread_equal(pthread_t t1, pthread_t t2) {
    return t1 == t2;
}

int pthread_yield(void) {
    return sched_yield();
}

int pthread_once(pthread_once_t *once_control, void (*init_routine)(void)) {
    if (!once_control || !init_routine)
        return EINVAL;

    if (*once_control == 2)
        return 0; /* Already initialized */

    if (__sync_bool_compare_and_swap(once_control, 0, 1)) {
        init_routine();
        __sync_synchronize();
        *once_control = 2;
    } else {
        while (*once_control != 2) {
            sched_yield();
        }
    }
    return 0;
}

/* =========================================================================
 * Thread Attributes
 * ========================================================================= */

int pthread_attr_init(pthread_attr_t *attr) {
    if (!attr)
        return EINVAL;
    attr->detachstate = PTHREAD_CREATE_JOINABLE;
    attr->stacksize = DEFAULT_STACK_SIZE;
    attr->stackaddr = NULL;
    return 0;
}

int pthread_attr_destroy(pthread_attr_t *attr) {
    if (!attr)
        return EINVAL;
    memset(attr, 0, sizeof(pthread_attr_t));
    return 0;
}

int pthread_attr_setstacksize(pthread_attr_t *attr, size_t stacksize) {
    if (!attr || stacksize < 4096)
        return EINVAL;
    attr->stacksize = stacksize;
    return 0;
}

int pthread_attr_getstacksize(const pthread_attr_t *attr, size_t *stacksize) {
    if (!attr || !stacksize)
        return EINVAL;
    *stacksize = attr->stacksize;
    return 0;
}

int pthread_attr_setdetachstate(pthread_attr_t *attr, int detachstate) {
    if (!attr || (detachstate != PTHREAD_CREATE_JOINABLE && detachstate != PTHREAD_CREATE_DETACHED))
        return EINVAL;
    attr->detachstate = detachstate;
    return 0;
}

int pthread_attr_getdetachstate(const pthread_attr_t *attr, int *detachstate) {
    if (!attr || !detachstate)
        return EINVAL;
    *detachstate = attr->detachstate;
    return 0;
}

int pthread_attr_setscope(pthread_attr_t *attr, int scope) {
    if (!attr || (scope != PTHREAD_SCOPE_SYSTEM && scope != PTHREAD_SCOPE_PROCESS))
        return EINVAL;
    return 0;
}

int pthread_attr_getscope(const pthread_attr_t *attr, int *scope) {
    if (!attr || !scope)
        return EINVAL;
    *scope = PTHREAD_SCOPE_SYSTEM;
    return 0;
}

/* =========================================================================
 * Thread-Specific Data (TSD / Keys)
 * ========================================================================= */

int pthread_key_create(pthread_key_t *key, void (*destructor)(void *)) {
    if (!key)
        return EINVAL;

    while (__sync_lock_test_and_set(&g_key_lock, 1)) {
        __builtin_ia32_pause();
    }

    int found = -1;
    for (int i = 0; i < MAX_PTHREAD_KEYS; i++) {
        if (!g_keys[i].in_use) {
            g_keys[i].in_use = 1;
            g_keys[i].destructor = destructor;
            found = i;
            break;
        }
    }

    __sync_lock_release(&g_key_lock);

    if (found < 0)
        return EAGAIN;
    *key = (pthread_key_t)found;
    return 0;
}

int pthread_key_delete(pthread_key_t key) {
    if (key >= MAX_PTHREAD_KEYS)
        return EINVAL;

    while (__sync_lock_test_and_set(&g_key_lock, 1)) {
        __builtin_ia32_pause();
    }
    g_keys[key].in_use = 0;
    g_keys[key].destructor = NULL;
    __sync_lock_release(&g_key_lock);
    return 0;
}

void *pthread_getspecific(pthread_key_t key) {
    if (key >= MAX_PTHREAD_KEYS)
        return NULL;
    pthread_internal_t *self = get_current_thread();
    return self->tsd[key];
}

int pthread_setspecific(pthread_key_t key, const void *value) {
    if (key >= MAX_PTHREAD_KEYS)
        return EINVAL;
    pthread_internal_t *self = get_current_thread();
    self->tsd[key] = (void *)value;
    return 0;
}

int pthread_sigmask(int how, const sigset_t *set, sigset_t *oldset) {
    return sigprocmask(how, set, oldset);
}

int pthread_setcancelstate(int state, int *oldstate) {
    pthread_internal_t *self = get_current_thread();
    if (oldstate)
        *oldstate = self->cancel_state;
    if (state != PTHREAD_CANCEL_ENABLE && state != PTHREAD_CANCEL_DISABLE)
        return EINVAL;
    self->cancel_state = state;
    return 0;
}

int pthread_setcanceltype(int type, int *oldtype) {
    pthread_internal_t *self = get_current_thread();
    if (oldtype)
        *oldtype = self->cancel_type;
    if (type != PTHREAD_CANCEL_DEFERRED && type != PTHREAD_CANCEL_ASYNCHRONOUS)
        return EINVAL;
    self->cancel_type = type;
    return 0;
}

int pthread_cancel(pthread_t thread) {
    pthread_init_main_thread();
    while (__sync_lock_test_and_set(&g_list_lock, 1)) {
        __builtin_ia32_pause();
    }
    pthread_internal_t *curr = g_thread_list;
    while (curr && curr->tid != thread) {
        curr = curr->next;
    }
    if (curr) __atomic_store_n(&curr->cancel_pending, 1, __ATOMIC_RELEASE);
    __sync_lock_release(&g_list_lock);
    return curr ? 0 : ESRCH;
}

void pthread_testcancel(void) {
    pthread_internal_t *self = get_current_thread();
    if (__atomic_load_n(&self->cancel_pending, __ATOMIC_ACQUIRE) && self->cancel_state == PTHREAD_CANCEL_ENABLE) {
        pthread_exit(PTHREAD_CANCELED);
    }
}

typedef struct {
    unsigned long ti_module;
    unsigned long ti_offset;
} tls_index;

void *__tls_get_addr(tls_index *ti) {
    pthread_internal_t *t = get_current_thread();
    tls_tcb_t *tp = t->tp;
    if (!ti) return tp;
    size_t mod = ti->ti_module;
    if (mod >= MAX_TLS_MODULES) return NULL;
    if (mod && mod <= tp->layout->count) {
        if (ti->ti_offset > tp->layout->modules[mod].memsz) return NULL;
        return (char *)tp->dtv[mod] + ti->ti_offset;
    }
    if (__szpont_ld_ops) return __szpont_ld_ops->tls(mod, ti->ti_offset);
    if (mod >= 64) return NULL;
    const szpont_tls_module_t *m = &__szpont_tls_modules[mod];
    if (!m->memsz && tp->layout != &legacy_layout) return NULL;
    size_t size = m->memsz ? m->memsz : 4096;
    if (ti->ti_offset > size) return NULL;
    if (!tp->dtv[mod]) {
        size_t a = m->align ? m->align : 16;
        if ((a & (a - 1)) || size > SIZE_MAX - (a - 1) || m->filesz > size) return NULL;
        void *raw = calloc(1, size + a - 1);
        if (!raw) return NULL;
        t->dynamic[mod] = raw;
        void *block = (void *)(((uintptr_t)raw + a - 1) & ~(a - 1));
        if (m->filesz) memcpy(block, (void *)m->image, m->filesz);
        tp->dtv[mod] = block;
    }
    return (char *)tp->dtv[mod] + ti->ti_offset;
}

int pthread_setname_np(pthread_t thread, const char *name) {
    if (!name)
        return EINVAL;
    pthread_init_main_thread();
    while (__sync_lock_test_and_set(&g_list_lock, 1)) {
        __builtin_ia32_pause();
    }
    pthread_internal_t *curr = g_thread_list;
    while (curr && curr->tid != thread) {
        curr = curr->next;
    }
    if (curr) {
        strncpy(curr->name, name, sizeof(curr->name) - 1);
        curr->name[sizeof(curr->name) - 1] = '\0';
    }
    __sync_lock_release(&g_list_lock);
    return curr ? 0 : ESRCH;
}

int pthread_getname_np(pthread_t thread, char *name, size_t len) {
    if (!name || len == 0)
        return EINVAL;
    pthread_init_main_thread();
    while (__sync_lock_test_and_set(&g_list_lock, 1)) {
        __builtin_ia32_pause();
    }
    pthread_internal_t *curr = g_thread_list;
    while (curr && curr->tid != thread) {
        curr = curr->next;
    }
    if (curr) {
        strncpy(name, curr->name[0] ? curr->name : "thread", len - 1);
        name[len - 1] = '\0';
    }
    __sync_lock_release(&g_list_lock);
    return curr ? 0 : ESRCH;
}

