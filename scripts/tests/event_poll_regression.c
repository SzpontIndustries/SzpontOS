/* Production event descriptors and waitqueues, with deterministic scheduler
 * handoff hooks and checked host buffers in place of page-table usercopy. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kernel/spinlock.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static _Thread_local unsigned irq_depth;
static _Atomic(void (*)(spinlock_t *)) after_unlock;
static void lock_irq(spinlock_t *lock, uint64_t *flags) {
    *flags = irq_depth++;
    spinlock_acquire(lock);
}
static void unlock_irq(spinlock_t *lock, uint64_t flags) {
    spinlock_release(lock);
    CHECK(irq_depth == flags + 1);
    irq_depth = flags;
    void (*hook)(spinlock_t *) = after_unlock;
    if (hook) hook(lock);
}
#define spinlock_acquire_irqsave lock_irq
#define spinlock_release_irqrestore unlock_irq
#include "kernel/src/fs/eventfd.c"
#include "kernel/src/fs/timerfd.c"
#include "kernel/src/fs/signalfd.c"
#include "kernel/src/sched/waitqueue.c"

static process_t process;
static _Thread_local thread_t thread;
static uint64_t clock_ns;
static _Atomic unsigned allocations, wakes, sleeps;
static int fail_allocation = -1;
static void (*on_sleep)(void);
static bool fail_copy;
static void (*before_usercopy)(void);

void *kmalloc(size_t size) {
    if (fail_allocation == 0) return NULL;
    if (fail_allocation > 0) --fail_allocation;
    void *ptr = malloc(size);
    if (ptr) ++allocations;
    return ptr;
}
void *kzalloc(size_t size) {
    void *ptr = kmalloc(size);
    if (ptr) memset(ptr, 0, size);
    return ptr;
}
void kfree(void *ptr) { if (ptr) { CHECK(allocations); --allocations; free(ptr); } }
int ksnprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int rc = vsnprintf(buf, size, fmt, args);
    va_end(args);
    return rc;
}
bool copy_from_user(void *dst, uintptr_t src, size_t size) {
    if (fail_copy || !src || src > USER_ADDR_MAX || size > USER_ADDR_MAX - src) return false;
    memcpy(dst, (const void *)src, size);
    return true;
}
bool copy_to_user(uintptr_t dst, const void *src, size_t size) {
    if (fail_copy || !dst || dst > USER_ADDR_MAX || size > USER_ADDR_MAX - dst) return false;
    if (before_usercopy) { void (*hook)(void) = before_usercopy; before_usercopy = NULL; hook(); }
    memcpy((void *)dst, src, size);
    return true;
}
process_t *sched_get_current_process(void) { return &process; }
thread_t *sched_get_current_thread(void) { return &thread; }
uint64_t rtc_get_monotonic_ns(void) { return clock_ns; }
void rtc_get_timespec(struct timespec_kernel *ts) {
    ts->tv_sec = clock_ns / 1000000000ULL;
    ts->tv_nsec = clock_ns % 1000000000ULL;
}
void sched_unblock_thread(thread_t *target) { CHECK(target && target->process == &process); ++wakes; }
bool sched_block_on_waitq_timeout(volatile bool *woken, uint64_t ms, bool timed) {
    CHECK(!irq_depth && !timed && !ms);
    ++sleeps;
    if (on_sleep) { void (*hook)(void) = on_sleep; on_sleep = NULL; hook(); }
    CHECK(__atomic_load_n(woken, __ATOMIC_ACQUIRE));
    return true;
}

static file_descriptor_t *get_file(int fd) {
    CHECK(fd >= 0 && fd < MAX_FD && process.fds[fd]);
    file_descriptor_t *file = process.fds[fd];
    /* Readiness must be an operation, never an anonymous-node name test. */
    strcpy(file->node->name, "not-a-special-name");
    CHECK(file->node->ops->poll);
    return file;
}
static void close_file(int fd) {
    file_descriptor_t *file = get_file(fd);
    process.fds[fd] = NULL;
    CHECK(!file->node->ops->close(file->node));
    kfree(file);
}
static short ready(file_descriptor_t *file) {
    return file->node->ops->poll(file, POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM);
}
static ssize_t read_value(file_descriptor_t *file, void *value, size_t size) {
    return file->node->ops->read(file->node, 0, size, value);
}
static file_descriptor_t *source;
static void add_event(void) {
    uint64_t value = 1;
    CHECK(source->node->ops->write(source->node, 0, sizeof(value), &value) == 8);
}
static void drain_event(void) {
    uint64_t value;
    CHECK(read_value(source, &value, sizeof(value)) == 8 && value == EVENTFD_VAL_MAX);
}
static void expire_timer(void) { clock_ns += 3000000; timerfd_tick(); }
static void send_signal(void) {
    process.pending_signals |= 1U << SIGUSR1;
    signalfd_notify(&process, SIGUSR1);
}

static void event_counters(void) {
    int fd = sys_eventfd2(0, EFD_NONBLOCK);
    source = get_file(fd);
    CHECK(ready(source) == (POLLOUT | POLLWRNORM));
    uint64_t value = 0;
    CHECK(read_value(source, &value, 8) == -11);
    poll_wait_set_t set;
    const void *nodes[] = { source->node };
    vfs_poll_prepare_nodes(nodes, 1, &set);
    add_event();
    CHECK(set.woken && vfs_poll_finish(&set, 0, false, true));
    CHECK(ready(source) == (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM));
    fail_copy = true;
    CHECK(read_value(source, &value, 8) == -14);
    fail_copy = false;
    CHECK(read_value(source, &value, 8) == 8 && value == 1);
    value = EVENTFD_VAL_MAX;
    CHECK(source->node->ops->write(source->node, 0, 8, &value) == 8);
    CHECK(ready(source) == (POLLIN | POLLRDNORM));
    value = 1;
    CHECK(source->node->ops->write(source->node, 0, 8, &value) == -11);
    source->flags &= ~EFD_NONBLOCK; /* fcntl may clear the creation-time flag. */
    on_sleep = drain_event;
    CHECK(source->node->ops->write(source->node, 0, 8, &value) == 8 && !on_sleep);
    CHECK(read_value(source, &value, 8) == 8 && value == 1);
    on_sleep = add_event;
    CHECK(read_value(source, &value, 8) == 8 && value == 1 && !on_sleep);
    value = UINT64_MAX;
    CHECK(source->node->ops->write(source->node, 0, 8, &value) == -22);
    CHECK(source->node->ops->write(source->node, 0, 8, (void *)(USER_ADDR_MAX + 1)) == -14);
    process.pending_signals = 1U << SIGUSR2;
    CHECK(read_value(source, &value, 8) == -4);
    process.pending_signals = 0;
    close_file(fd);
    fd = sys_eventfd2(2, EFD_SEMAPHORE | EFD_NONBLOCK);
    source = get_file(fd);
    CHECK(read_value(source, &value, 8) == 8 && value == 1);
    CHECK(ready(source) & POLLIN);
    CHECK(read_value(source, &value, 8) == 8 && value == 1);
    CHECK(!(ready(source) & POLLIN));
    close_file(fd);
    for (int fail = 0; fail < 3; ++fail) {
        fail_allocation = fail;
        CHECK(sys_eventfd2(0, 0) == -12 && !allocations);
    }
    fail_allocation = -1;
}

static void timed_events(void) {
    int fd = sys_timerfd_create(1, TFD_NONBLOCK);
    source = get_file(fd);
    struct itimerspec_kernel spec = { .it_value = { 0, 1000000 }, .it_interval = { 0, 1000000 } };
    CHECK(!sys_timerfd_settime(fd, 0, &spec, NULL) && !ready(source));
    struct itimerspec_kernel current;
    CHECK(!sys_timerfd_gettime(fd, &current));
    CHECK(current.it_value.tv_nsec == 1000000 && current.it_interval.tv_nsec == 1000000);
    for (int invalid = 0; invalid < 4; ++invalid) {
        struct itimerspec_kernel bad = spec;
        if (invalid == 0) bad.it_value.tv_sec = -1;
        if (invalid == 1) bad.it_interval.tv_sec = -1;
        if (invalid == 2) bad.it_value.tv_nsec = 1000000000;
        if (invalid == 3) bad.it_value.tv_sec = INT64_MAX;
        CHECK(sys_timerfd_settime(fd, 0, &bad, NULL) == -22);
        CHECK(!sys_timerfd_gettime(fd, &current) && current.it_value.tv_nsec == 1000000);
    }
    CHECK(sys_timerfd_settime(fd, 0, &spec, (void *)(USER_ADDR_MAX + 1)) == -14);
    CHECK(sys_timerfd_gettime(fd, (void *)(USER_ADDR_MAX + 1)) == -14);
    poll_wait_set_t set;
    const void *nodes[] = { source->node };
    vfs_poll_prepare_nodes(nodes, 1, &set);
    expire_timer();
    CHECK(set.woken && vfs_poll_finish(&set, 0, false, true));
    CHECK(ready(source) == (POLLIN | POLLRDNORM));
    uint64_t count;
    fail_copy = true;
    CHECK(read_value(source, &count, 8) == -14);
    fail_copy = false;
    CHECK(read_value(source, &count, 8) == 8 && count == 3 && !ready(source));
    source->flags &= ~TFD_NONBLOCK;
    on_sleep = expire_timer;
    CHECK(read_value(source, &count, 8) == 8 && count == 3 && !on_sleep);
    expire_timer(); /* Disarming must clear unread expirations as well. */
    CHECK(ready(source) & POLLIN);
    spec = (struct itimerspec_kernel){0};
    CHECK(!sys_timerfd_settime(fd, 0, &spec, NULL));
    CHECK(!ready(source));
    close_file(fd);
    CHECK(!g_timerfd_list);
}

static void signal_events(void) {
    sigset_t mask = (1U << SIGUSR1) | (1U << SIGKILL) | (1U << SIGSTOP);
    int fd = sys_signalfd4(-1, &mask, sizeof(mask), SFD_NONBLOCK);
    source = get_file(fd);
    CHECK(((signalfd_ctx_t *)source->node->device_data)->sigmask == (1U << SIGUSR1));
    CHECK(!ready(source));
    poll_wait_set_t set;
    const void *nodes[] = { source->node };
    vfs_poll_prepare_nodes(nodes, 1, &set);
    send_signal();
    CHECK(set.woken && vfs_poll_finish(&set, 0, false, true));
    CHECK(ready(source) == (POLLIN | POLLRDNORM));
    struct signalfd_siginfo info;
    fail_copy = true;
    CHECK(read_value(source, &info, sizeof(info)) == -14);
    fail_copy = false;
    CHECK(read_value(source, &info, sizeof(info)) == sizeof(info) && info.ssi_signo == SIGUSR1 && !ready(source));
    source->flags &= ~SFD_NONBLOCK;
    on_sleep = send_signal;
    CHECK(read_value(source, &info, sizeof(info)) == sizeof(info) && info.ssi_signo == SIGUSR1 && !on_sleep);
    close_file(fd);
}

static spinlock_t *gap_lock;
static void (*gap_action)(void);
static void registration_gap(spinlock_t *lock) {
    if (lock != gap_lock) return;
    after_unlock = NULL;
    gap_action();
}
static void lost_wake_windows(void) {
    sigset_t mask = 1U << SIGUSR1;
    for (int kind = 0; kind < 3; ++kind) {
        int fd = kind == 0 ? sys_eventfd2(0, 0) : kind == 1 ? sys_timerfd_create(1, 0) :
                 sys_signalfd4(-1, &mask, sizeof(mask), 0);
        source = get_file(fd);
        if (kind == 0) gap_lock = &((eventfd_ctx_t *)source->node->device_data)->lock;
        else if (kind == 1) {
            struct itimerspec_kernel spec = { .it_value = { 0, 1000000 } };
            CHECK(!sys_timerfd_settime(fd, 0, &spec, NULL));
            gap_lock = &((timerfd_ctx_t *)source->node->device_data)->lock;
        } else gap_lock = &((signalfd_ctx_t *)source->node->device_data)->lock;
        gap_action = kind == 0 ? add_event : kind == 1 ? expire_timer : send_signal;
        after_unlock = registration_gap;
        char data[128];
        CHECK(read_value(source, data, sizeof(data)) == (kind == 2 ? 128 : 8));
        CHECK(!after_unlock);
        close_file(fd);
    }
}

static void all_wait_buckets(void) {
    const void *nodes[64];
    bool found[64] = {0};
    size_t count = 0;
    for (uintptr_t p = 64; count < 64; p += 64) {
        size_t index = (((p >> 6) ^ (p >> 13)) & 63);
        if (!found[index]) { found[index] = true; nodes[count++] = (void *)p; }
    }
    poll_wait_set_t set;
    vfs_poll_prepare_nodes(nodes, count, &set);
    CHECK(set.count == 64 && !set.overflow);
    vfs_poll_wake(nodes[63]);
    CHECK(vfs_poll_finish(&set, 0, false, true));
    for (size_t i = 0; i < 64; ++i) CHECK(list_is_empty(&g_poll_wq[i].waiters));
}

int main(void) {
    thread.process = &process;
    thread.blocked_signals = 1U << SIGUSR1;
    vfs_poll_wq_init();
    event_counters();
    timed_events();
    signal_events();
    lost_wake_windows();
    all_wait_buckets();
    CHECK(!allocations && !irq_depth && wakes && sleeps);
    puts("PASS: eventfd/timerfd/signalfd VFS poll, source wakeups, blocking read/write races, EFAULT preservation, all 64 wait buckets");
    return 0;
}
