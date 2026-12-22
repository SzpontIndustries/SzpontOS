/* Deterministic races in production epoll/source-watch/descriptor pinning code.
 * Reuse the existing event-device model and its checked usercopy boundary. */
#define main event_poll_baseline_main
#define sched_yield kernel_sched_yield
#include "scripts/tests/event_poll_regression.c"
#undef main
#include "kernel/src/fs/fdtable.c"
#include "kernel/src/fs/epoll.c"
#include "kernel/src/fs/pipe.c"
#undef sched_yield
#include <pthread.h>

/* Host-memory final-close adapter. The guest tests also exercise production
 * fd_release, including its higher-half and pipe-node teardown paths. */
void fd_release(file_descriptor_t *file) {
    CHECK(file && file->refcount);
    if (__atomic_sub_fetch(&file->refcount, 1, __ATOMIC_ACQ_REL)) return;
    epoll_file_release(file);
    CHECK(!file->node->ops->close(file->node));
    kfree(file);
}
short vfs_poll_node(file_descriptor_t *file, short events) {
    CHECK(file && file->node && file->node->ops && file->node->ops->poll);
    return file->node->ops->poll(file, events);
}
uint64_t pit_get_ticks(void) { return clock_ns / 1000000ULL; }
uint32_t pit_get_frequency(void) { return 1000; }
static _Atomic unsigned hardware_polls;
void netif_poll_all(void) { ++hardware_polls; }
void usb_poll(void) { ++hardware_polls; }
void keyboard_poll_hardware(void) { ++hardware_polls; }

static int ep, target;
static void close_description(int fd) {
    file_descriptor_t *file = fd_take(&process, fd);
    CHECK(file);
    fd_release(file);
}
static void interest(uint32_t events) {
    struct epoll_event ev = { .events = events, .data.u64 = 0x12345678 };
    CHECK(!sys_epoll_ctl(ep, EPOLL_CTL_ADD, target, &ev));
}
static void setup(uint32_t events) {
    target = sys_eventfd2(0, EFD_NONBLOCK);
    CHECK(target >= 0);
    source = get_file(target);
    ep = sys_epoll_create1(0);
    CHECK(ep >= 0);
    interest(events);
}
static void cleanup(void) {
    if (process.fds[target]) close_description(target);
    if (process.fds[ep]) close_description(ep);
    CHECK(!g_epoll_instances && !g_poll_watches && !allocations);
}
static void during_copy_refill(void) {
    CHECK(!irq_depth);
    uint64_t value;
    CHECK(read_value(source, &value, 8) == 8 && value == 1);
    add_event();
}
static void during_copy_close(void) { close_description(target); }
static void during_copy_delete(void) { CHECK(!sys_epoll_ctl(ep, EPOLL_CTL_DEL, target, NULL)); }
static void during_copy_close_epoll(void) { close_description(ep); }
static void during_copy_rearm(void) {
    struct epoll_event mod = { .events = EPOLLIN | EPOLLET | EPOLLONESHOT, .data.u64 = 99 };
    CHECK(!sys_epoll_ctl(ep, EPOLL_CTL_MOD, target, &mod));
}

static void delivery_races(void) {
    for (unsigned kind = 0; kind < 4; ++kind) {
        setup(EPOLLIN | EPOLLET);
        add_event();
        before_usercopy = kind == 0 ? during_copy_refill : kind == 1 ? during_copy_close :
                          kind == 2 ? during_copy_delete : during_copy_close_epoll;
        struct epoll_event ev;
        CHECK(sys_epoll_wait(ep, &ev, 1, 0) == 1 && ev.data.u64 == 0x12345678 && !before_usercopy);
        if (process.fds[ep]) {
            CHECK(sys_epoll_wait(ep, &ev, 1, 0) == (kind == 0 ? 1 : 0));
            CHECK(!sys_epoll_wait(ep, &ev, 1, 0));
        }
        cleanup();
    }
    setup(EPOLLIN | EPOLLET | EPOLLONESHOT);
    add_event();
    struct epoll_event ev;
    fail_copy = true;
    CHECK(sys_epoll_wait(ep, &ev, 1, 0) == -14);
    fail_copy = false;
    CHECK(sys_epoll_wait(ep, &ev, 1, 0) == 1);
    CHECK(!sys_epoll_wait(ep, &ev, 1, 0));
    struct epoll_event mod = { .events = EPOLLIN | EPOLLET | EPOLLONESHOT, .data.u64 = 99 };
    CHECK(!sys_epoll_ctl(ep, EPOLL_CTL_MOD, target, &mod));
    CHECK(sys_epoll_wait(ep, &ev, 1, 0) == 1 && ev.data.u64 == 99);
    cleanup();

    setup(EPOLLIN | EPOLLET | EPOLLONESHOT);
    add_event();
    before_usercopy = during_copy_rearm;
    CHECK(sys_epoll_wait(ep, &ev, 1, 0) == 1 && ev.data.u64 == 0x12345678);
    /* MOD sampled ready data while the old generation was in flight. Its
     * notification must survive delivery of that older generation. */
    CHECK(sys_epoll_wait(ep, &ev, 1, 0) == 1 && ev.data.u64 == 99);
    CHECK(!sys_epoll_wait(ep, &ev, 1, 0));
    cleanup();
}

static _Atomic unsigned rearm_phase;
static pthread_t paused_waiter;

static void pause_old_copy(void) {
    rearm_phase = 1;
    while (rearm_phase != 2) sched_yield();
}

static void *old_generation_wait(void *arg) {
    (void)arg;
    thread.process = &process;
    struct epoll_event ev;
    CHECK(sys_epoll_wait(ep, &ev, 1, 0) == 1 && ev.data.u64 == 0x12345678);
    return NULL;
}

static void finish_old_generation(spinlock_t *lock) {
    if (lock != &g_poll_source_lock) return;
    /* MOD published the new revision but has not sampled the source. Let
     * delivery of the old revision finish in this exact gap. */
    after_unlock = NULL;
    CHECK(rearm_phase == 1);
    rearm_phase = 2;
    CHECK(!pthread_join(paused_waiter, NULL));
}

static void rearm_sampling_race(void) {
    setup(EPOLLIN | EPOLLET | EPOLLONESHOT);
    add_event();
    rearm_phase = 0;
    before_usercopy = pause_old_copy;
    CHECK(!pthread_create(&paused_waiter, NULL, old_generation_wait, NULL));
    while (rearm_phase != 1) sched_yield();
    after_unlock = finish_old_generation;
    during_copy_rearm();
    CHECK(!after_unlock && rearm_phase == 2);
    struct epoll_event ev;
    CHECK(sys_epoll_wait(ep, &ev, 1, 0) == 1 && ev.data.u64 == 99);
    CHECK(!sys_epoll_wait(ep, &ev, 1, 0));
    cleanup();
}

static void masks_and_exact_sources(void) {
    setup(EPOLLIN | EPOLLET);
    add_event();
    struct epoll_event ev;
    CHECK(sys_epoll_wait(ep, &ev, 1, 0) == 1);
    uintptr_t node = (uintptr_t)source->node;
    size_t bucket = ((node >> 6) ^ (node >> 13)) & 63;
    uintptr_t other = 64;
    while ((((other >> 6) ^ (other >> 13)) & 63) != bucket || other == node) other += 64;
    vfs_poll_notify((void *)other, POLLIN);
    CHECK(!sys_epoll_wait(ep, &ev, 1, 0));
    vfs_poll_notify(source->node, POLLOUT);
    CHECK(!sys_epoll_wait(ep, &ev, 1, 0));
    on_sleep = during_copy_refill;
    CHECK(sys_epoll_wait(ep, &ev, 1, -1) == 1 && !on_sleep);
    cleanup();
}

static void borrowed_registration(void) {
    setup(EPOLLIN | EPOLLET);
    file_descriptor_t *file = fd_get(&process, target);
    CHECK(file == source && file->refcount == 2);
    int original = target;
    process.fds[100] = file; /* Transfer the pin as an inherited/dup table reference. */
    close_description(original);
    target = sys_eventfd2(0, EFD_NONBLOCK);
    CHECK(target == original);
    struct epoll_event other = { .events = EPOLLIN | EPOLLET, .data.u64 = 77 }, ev[2];
    CHECK(!sys_epoll_ctl(ep, EPOLL_CTL_ADD, target, &other));
    add_event(); /* The old file, not its reused number. */
    CHECK(sys_epoll_wait(ep, ev, 2, 0) == 1 && ev[0].data.u64 == 0x12345678);
    CHECK(sys_epoll_ctl(ep, EPOLL_CTL_DEL, 100, NULL) == -2);
    close_description(100);
    source = get_file(target);
    add_event();
    CHECK(sys_epoll_wait(ep, ev, 2, 0) == 1 && ev[0].data.u64 == 77);
    cleanup();
    file_descriptor_t dead = {0};
    CHECK(!fd_try_retain(&dead));
}

static void exclusive_wakes(void) {
    setup(EPOLLIN | EPOLLET | EPOLLEXCLUSIVE);
    int second = sys_epoll_create1(0);
    struct epoll_event in = { .events = EPOLLIN | EPOLLET | EPOLLEXCLUSIVE }, out;
    CHECK(!sys_epoll_ctl(second, EPOLL_CTL_ADD, target, &in));
    add_event();
    CHECK(sys_epoll_wait(ep, &out, 1, 0) + sys_epoll_wait(second, &out, 1, 0) == 1);
    CHECK(sys_epoll_ctl(ep, EPOLL_CTL_MOD, target, &in) == -22);
    close_description(second);
    cleanup();
}

static void mask_restore(void) {
    setup(EPOLLIN | EPOLLET);
    uint32_t old = thread.blocked_signals;
    thread.blocked_signals |= 1U << SIGUSR2;
    process.pending_signals |= 1U << SIGUSR2;
    sigset_t empty = 0;
    struct epoll_event event;
    CHECK(sys_epoll_pwait(ep, &event, 1, -1, &empty, sizeof(empty)) == -4);
    CHECK(thread.blocked_signals == (old | (1U << SIGUSR2)));
    CHECK(sys_epoll_pwait(ep, &event, 1, 0, &empty, 4) == -22);
    thread.blocked_signals = old;
    process.pending_signals = 0;
    cleanup();
}

static void allocation_rollback(void) {
    for (int fail = 0; fail < 3; ++fail) {
        fail_allocation = fail;
        CHECK(sys_epoll_create1(0) == -12 && !allocations && !g_epoll_instances);
    }
    fail_allocation = -1;
    setup(EPOLLIN | EPOLLET);
    CHECK(!sys_epoll_ctl(ep, EPOLL_CTL_DEL, target, NULL));
    struct epoll_event ev = { .events = EPOLLIN | EPOLLET };
    unsigned before = allocations;
    fail_allocation = 0;
    CHECK(sys_epoll_ctl(ep, EPOLL_CTL_ADD, target, &ev) == -12);
    CHECK(allocations == before && !g_poll_watches);
    fail_allocation = -1;
    CHECK(!sys_epoll_ctl(ep, EPOLL_CTL_ADD, target, &ev));
    cleanup();
}

static void pipe_notifications(void) {
    /* Stack-backed channel: exercise production pipe ops with a pinned pair,
     * then remove the registration before releasing the test-owned storage. */
    pipe_chan_t channel = { .readers = 1, .writers = 1 };
    vfs_node_t rd = { .flags = VFS_TYPE_PIPE, .ops = &g_pipe_read_ops, .device_data = &channel };
    vfs_node_t wr = { .flags = VFS_TYPE_PIPE, .ops = &g_pipe_write_ops, .device_data = &channel };
    file_descriptor_t reader = { .node = &rd, .refcount = 1, .flags = EFD_NONBLOCK };
    file_descriptor_t writer = { .node = &wr, .refcount = 1, .flags = O_WRONLY | EFD_NONBLOCK };
    channel.rnode = &rd;
    channel.wnode = &wr;
    wait_queue_init(&channel.read_wq);
    wait_queue_init(&channel.write_wq);
    process.fds[100] = &reader;
    process.fds[101] = &writer;
    ep = sys_epoll_create1(0);
    struct epoll_event in = { .events = EPOLLIN | EPOLLET }, out;
    CHECK(!sys_epoll_ctl(ep, EPOLL_CTL_ADD, 100, &in));
    char data[PIPE_BUF_SIZE];
    memset(data, 'x', sizeof(data));
    for (int i = 0; i < 1000; ++i) {
        CHECK(pipe_write_op(&wr, 0, sizeof(data), data) == sizeof(data));
        CHECK(sys_epoll_wait(ep, &out, 1, 0) == 1);
        CHECK(pipe_read_op(&rd, 0, 1, data) == 1);
        CHECK(!sys_epoll_wait(ep, &out, 1, 0));
        CHECK(pipe_write_op(&wr, 0, 2, data) == -11); /* Atomic small write, only one byte free. */
        CHECK(pipe_read_op(&rd, 0, sizeof(data), data) == sizeof(data) - 1);
    }
    CHECK(!sys_epoll_ctl(ep, EPOLL_CTL_DEL, 100, NULL));
    close_description(ep);
    process.fds[100] = process.fds[101] = NULL;
    CHECK(reader.refcount == 1 && writer.refcount == 1 && !allocations);
}

static _Atomic bool parallel_stop;
static _Atomic unsigned parallel_waits;

static void *parallel_wait(void *arg) {
    (void)arg;
    thread.process = &process;
    while (!parallel_stop) {
        struct epoll_event events[4];
        int count = sys_epoll_wait(ep, events, 4, 0);
        CHECK(count >= 0 && count <= 4);
        for (int i = 0; i < count; ++i)
            CHECK(events[i].events == EPOLLIN && events[i].data.u64 == 0x12345678);
        ++parallel_waits;
    }
    CHECK(!irq_depth);
    return NULL;
}

static void parallel_lifetime(void) {
    ep = sys_epoll_create1(0);
    CHECK(ep >= 0);
    parallel_stop = false;
    parallel_waits = 0;
    pthread_t workers[2];
    for (unsigned i = 0; i < 2; ++i) CHECK(!pthread_create(&workers[i], NULL, parallel_wait, NULL));
    while (parallel_waits < 2) sched_yield();
    for (unsigned i = 0; i < 10000; ++i) {
        target = sys_eventfd2(1, EFD_NONBLOCK);
        CHECK(target >= 0);
        interest(EPOLLIN | EPOLLET | EPOLLONESHOT);
        struct epoll_event mod = { .events = EPOLLIN | EPOLLET | EPOLLONESHOT, .data.u64 = 0x12345678 };
        if (i & 1) CHECK(!sys_epoll_ctl(ep, EPOLL_CTL_MOD, target, &mod));
        if (i % 3 == 0) CHECK(!sys_epoll_ctl(ep, EPOLL_CTL_DEL, target, NULL));
        close_description(target);
    }
    parallel_stop = true;
    for (unsigned i = 0; i < 2; ++i) CHECK(!pthread_join(workers[i], NULL));
    close_description(ep);
    CHECK(!g_epoll_instances && !g_poll_watches && !allocations);
}

int main(void) {
    CHECK(!event_poll_baseline_main());
    delivery_races();
    rearm_sampling_race();
    masks_and_exact_sources();
    borrowed_registration();
    exclusive_wakes();
    mask_restore();
    allocation_rollback();
    pipe_notifications();
    parallel_lifetime();
    CHECK(!g_poll_watches && !g_epoll_instances && !allocations && hardware_polls);
    puts("PASS: epoll ET source queue, copy/refill/MOD/DEL/close races, ONESHOT/EFAULT, dup/FD reuse, exclusive, pwait masks, pipe ops, 10000 parallel lifetime cycles");
    return 0;
}
