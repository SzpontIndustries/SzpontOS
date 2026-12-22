/* Production staging, split-ring wait and waitqueue code. Pthreads model a
 * scheduler and a device publishing delayed DMA completions/interrupts. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <errno.h>
#include <kernel/spinlock.h>
#include <drivers/scanout.h>
#include <drivers/virtqueue_wait.h>
#define sched_yield kernel_sched_yield
#include <sched/sched.h>
#undef sched_yield

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static _Thread_local unsigned irq_depth;
static void (*after_irq_unlock)(spinlock_t *);
static void lock_irq(spinlock_t *lock, uint64_t *flags) {
    *flags = irq_depth++;
    spinlock_acquire(lock);
}
static void unlock_irq(spinlock_t *lock, uint64_t flags) {
    spinlock_release(lock);
    CHECK(irq_depth == flags + 1);
    irq_depth = flags;
    if (after_irq_unlock) after_irq_unlock(lock);
}
#define spinlock_acquire_irqsave lock_irq
#define spinlock_release_irqrestore unlock_irq
#define SZPONTOS_ARCH_X86_64_IO_H
static void udelay(uint64_t us);
static bool interrupts_enabled(void) { return !irq_depth; }
static uint8_t mmio_read8(const volatile void *ptr) { return *(const volatile uint8_t *)ptr; }
#include "kernel/src/drivers/scanout.c"
#include "kernel/src/drivers/virtqueue.c"
#include "kernel/src/drivers/virtqueue_wait.c"
#include "kernel/src/sched/waitqueue.c"
#include "kernel/src/drivers/virtio_gpu.c"

static bool started = true, use_fake_clock;
static uint64_t fake_ns;
static _Thread_local thread_t self;
static pthread_mutex_t scheduler_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t scheduler_event = PTHREAD_COND_INITIALIZER;
static unsigned blocked, polling_sleeps;
static void (*before_block)(void);
static virtqueue_t *checked_queue;
static scanout_t *checked_scanout;

bool sched_is_started(void) { return started; }
thread_t *sched_get_current_thread(void) { return &self; }
uint64_t rtc_get_monotonic_ns(void) {
    if (use_fake_clock) return fake_ns;
    struct timespec ts;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}
static void udelay(uint64_t us) { CHECK(use_fake_clock); fake_ns += us * 1000; }
static void assert_sleepable(void) {
    CHECK(!irq_depth);
    CHECK(!g_virtio_gpu_lock.lock);
    if (checked_queue) CHECK(!checked_queue->lock.lock);
    if (checked_scanout) CHECK(!checked_scanout->lock.lock);
}
void thread_sleep(uint32_t ms) {
    assert_sleepable();
    __atomic_fetch_add(&polling_sleeps, 1, __ATOMIC_RELAXED);
    if (before_block) { void (*hook)(void) = before_block; before_block = NULL; hook(); }
    if (use_fake_clock) { fake_ns += (uint64_t)ms * 1000000ULL; return; }
    struct timespec delay = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&delay, &delay)) CHECK(errno == EINTR);
}
void sched_unblock_thread(thread_t *thread) {
    CHECK(thread);
    CHECK(!pthread_mutex_lock(&scheduler_lock));
    CHECK(!pthread_cond_broadcast(&scheduler_event));
    CHECK(!pthread_mutex_unlock(&scheduler_lock));
}
bool sched_block_on_waitq_timeout(volatile bool *woken, uint64_t ms, bool timed) {
    assert_sleepable();
    CHECK(timed && ms && ms <= 50);
    if (before_block) { void (*hook)(void) = before_block; before_block = NULL; hook(); }
    if (use_fake_clock) {
        if (!__atomic_load_n(woken, __ATOMIC_ACQUIRE)) fake_ns += ms * 1000000ULL;
        return __atomic_load_n(woken, __ATOMIC_ACQUIRE);
    }
    struct timespec deadline;
    CHECK(!clock_gettime(CLOCK_REALTIME, &deadline));
    deadline.tv_nsec += ms * 1000000;
    deadline.tv_sec += deadline.tv_nsec / 1000000000;
    deadline.tv_nsec %= 1000000000;
    CHECK(!pthread_mutex_lock(&scheduler_lock));
    __atomic_fetch_add(&blocked, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(woken, __ATOMIC_ACQUIRE)) {
        int rc = pthread_cond_timedwait(&scheduler_event, &scheduler_lock, &deadline);
        if (rc == ETIMEDOUT) break;
        CHECK(!rc);
    }
    CHECK(!pthread_mutex_unlock(&scheduler_lock));
    return __atomic_load_n(woken, __ATOMIC_ACQUIRE);
}

#define WIDTH 127
#define HEIGHT 65
static uint32_t staging[WIDTH * HEIGHT], device_pixels[WIDTH * HEIGHT];
static scanout_t image;
static void init_image(void) {
    for (size_t i = 0; i < WIDTH * HEIGHT; ++i) device_pixels[i] = i;
    CHECK(!scanout_init(&image, staging, device_pixels, WIDTH, HEIGHT));
    CHECK(!memcmp(staging, device_pixels, sizeof(staging)) && !scanout_pending(&image));
}

static void damage_and_ownership(void) {
    init_image();
    CHECK(scanout_init(NULL, staging, device_pixels, WIDTH, HEIGHT) == -22);
    CHECK(scanout_init(&image, staging, staging, WIDTH, HEIGHT) == -22);
    CHECK(scanout_init(&image, staging, staging + 1, WIDTH, HEIGHT) == -22);
    CHECK(scanout_init(&image, staging, device_pixels, UINT32_MAX, UINT32_MAX) == -22);
    CHECK(scanout_init(&image, staging, device_pixels, 0, HEIGHT) == -22);
    CHECK(!scanout_damage(&image, SIZE_MAX, 0, 1, 1));
    CHECK(!scanout_damage(&image, 0, 0, 0, 1));
    CHECK(!scanout_blit(&image, staging, WIDTH - 1, 0, 0, WIDTH, HEIGHT));
    CHECK(!scanout_blit(&image, staging, SIZE_MAX, 0, 1, 1, 1));
    CHECK(!scanout_blit(&image, NULL, WIDTH, 0, 0, 1, 1));
    scanout_rect_t rect;
    CHECK(!scanout_begin(&image, &rect));
    CHECK(scanout_damage(&image, 2, 3, 4, 5));
    CHECK(scanout_damage(&image, WIDTH - 2, HEIGHT - 3, SIZE_MAX, SIZE_MAX));
    CHECK(scanout_pending(&image) && scanout_begin(&image, &rect));
    CHECK(rect.x == 2 && rect.y == 3 && rect.width == WIDTH - 2 && rect.height == HEIGHT - 3);
    uint32_t saved[WIDTH * HEIGHT], src[WIDTH * HEIGHT];
    memcpy(saved, device_pixels, sizeof(saved));
    for (unsigned i = 0; i < WIDTH * HEIGHT; ++i) src[i] = 0xff000000U | i;
    CHECK(scanout_blit(&image, src, WIDTH, 0, 0, SIZE_MAX, SIZE_MAX));
    CHECK(!memcmp(saved, device_pixels, sizeof(saved))); /* Device owns snapshot until completion. */
    CHECK(!scanout_pending(&image) && !scanout_begin(&image, &rect));
    scanout_complete(&image);
    CHECK(scanout_pending(&image) && scanout_begin(&image, &rect));
    CHECK(rect.x == 0 && rect.y == 0 && rect.width == WIDTH && rect.height == HEIGHT);
    CHECK(!memcmp(src, device_pixels, sizeof(src)));
    scanout_complete(&image);
    CHECK(!scanout_pending(&image));
}

static unsigned finished;
static void *producer(void *arg) {
    unsigned row = (uintptr_t)arg;
    uint32_t src[WIDTH * HEIGHT];
    for (unsigned iteration = 0; iteration < 200; ++iteration) {
        for (unsigned y = row; y < HEIGHT; y += 4) {
            for (unsigned x = 0; x < WIDTH; ++x) src[y * WIDTH + x] = (iteration << 16) | (y << 8) | x;
            CHECK(scanout_blit(&image, src, WIDTH, 0, y, WIDTH, 1));
        }
    }
    __atomic_fetch_add(&finished, 1, __ATOMIC_RELEASE);
    return NULL;
}
static void concurrent_producers(void) {
    init_image();
    finished = 0;
    pthread_t threads[4];
    for (uintptr_t i = 0; i < 4; ++i) CHECK(!pthread_create(&threads[i], NULL, producer, (void *)i));
    scanout_rect_t rect;
    while (__atomic_load_n(&finished, __ATOMIC_ACQUIRE) != 4 || scanout_pending(&image)) {
        if (scanout_begin(&image, &rect)) {
            uint32_t saved[WIDTH * HEIGHT];
            memcpy(saved, device_pixels, sizeof(saved));
            for (unsigned n = 0; n < 5; ++n) sched_yield(); /* Delayed transfer; producers keep running. */
            CHECK(!memcmp(saved, device_pixels, sizeof(saved)));
            scanout_complete(&image);
        } else sched_yield();
    }
    for (unsigned i = 0; i < 4; ++i) CHECK(!pthread_join(threads[i], NULL));
    for (unsigned y = 0; y < HEIGHT; ++y)
        for (unsigned x = 0; x < WIDTH; ++x)
            CHECK(device_pixels[y * WIDTH + x] == ((199U << 16) | (y << 8) | x));
}

static virtqueue_t queue;
static virtqueue_slot_t slots[8];
static _Alignas(16) uint8_t ring[1024];
static wait_queue_t completion;
static uint64_t waits;
static uint16_t ids[2];
static void init_queue(void) {
    CHECK(!virtqueue_init(&queue, 8, ring, 0x1000, sizeof(ring), slots));
    virtqueue_buffer_t buffers[] = { { 0x2000, 64, false }, { 0x3000, 24, true } };
    for (unsigned i = 0; i < 2; ++i) CHECK(!virtqueue_submit(&queue, buffers, 2, NULL, &ids[i]));
    wait_queue_init(&completion);
    checked_queue = &queue;
    checked_scanout = &image;
    waits = blocked = polling_sleeps = 0;
    started = true;
    use_fake_clock = false;
}
static void publish(unsigned count, bool interrupt) {
    unsigned from = __atomic_load_n(&queue.used->idx, __ATOMIC_ACQUIRE);
    for (unsigned i = from; i < count; ++i) queue.used->ring[i] = (vring_used_elem_t){ ids[i], 24 };
    __atomic_store_n(&queue.used->idx, count, __ATOMIC_RELEASE);
    if (interrupt) wait_queue_wake_all(&completion);
}
static void publish_in_registration_gap(void) { publish(2, true); }
static void expire_after_registration(spinlock_t *lock) {
    if (lock != &completion.lock) return;
    after_irq_unlock = NULL;
    fake_ns += 2000000ULL;
}
static void *delayed_device(void *arg) {
    bool interrupt = (uintptr_t)arg != 0;
    while (interrupt ? !__atomic_load_n(&blocked, __ATOMIC_ACQUIRE) :
                       !__atomic_load_n(&polling_sleeps, __ATOMIC_ACQUIRE)) sched_yield();
    publish(1, interrupt);
    if (interrupt) {
        while (__atomic_load_n(&blocked, __ATOMIC_ACQUIRE) < 2) sched_yield();
    }
    publish(2, interrupt);
    return NULL;
}
static void *lost_interrupt(void *arg) {
    CHECK(!arg);
    while (!__atomic_load_n(&blocked, __ATOMIC_ACQUIRE)) sched_yield();
    publish(2, false);
    return NULL;
}
static void completion_waits(void) {
    init_queue();
    publish(2, false);
    CHECK(!virtqueue_wait_used(&queue, 2, &completion, 0, true, &waits) && !waits);
    init_queue();
    before_block = publish_in_registration_gap;
    CHECK(!virtqueue_wait_used(&queue, 2, &completion, 100000000ULL, true, &waits));
    CHECK(waits == 1 && list_is_empty(&completion.waiters));
    for (unsigned irq = 0; irq < 2; ++irq) {
        init_queue();
        pthread_t device;
        CHECK(!pthread_create(&device, NULL, delayed_device, (void *)(uintptr_t)irq));
        CHECK(!virtqueue_wait_used(&queue, 2, irq ? &completion : NULL, 1000000000ULL, true, &waits));
        CHECK(!pthread_join(device, NULL));
        CHECK(waits > 0 && queue.num_pending == 2 && list_is_empty(&completion.waiters));
        virtqueue_completion_t used;
        CHECK(virtqueue_pop(&queue, &used) == 1 && used.id == ids[0]);
        CHECK(virtqueue_pop(&queue, &used) == 1 && used.id == ids[1]);
        CHECK(queue.num_free == 8 && !queue.num_pending);
    }
    init_queue();
    pthread_t device;
    CHECK(!pthread_create(&device, NULL, lost_interrupt, NULL));
    CHECK(!virtqueue_wait_used(&queue, 2, &completion, 1000000000ULL, true, &waits));
    CHECK(!pthread_join(device, NULL));
    CHECK(waits && queue.num_pending == 2 && list_is_empty(&completion.waiters));
    init_queue();
    uint64_t start = rtc_get_monotonic_ns();
    CHECK(virtqueue_wait_used(&queue, 2, &completion, 2000000ULL, true, &waits) == -110);
    CHECK(rtc_get_monotonic_ns() - start >= 2000000ULL && waits && list_is_empty(&completion.waiters));
    CHECK(queue.num_pending == 2 && queue.num_free == 4); /* Timeout never recycles DMA. */
    publish(2, false); /* A late completion is still consumable by the owner. */
    CHECK(!virtqueue_wait_used(&queue, 2, &completion, 0, true, &waits));
    init_queue();
    use_fake_clock = true;
    fake_ns = 0;
    started = false;
    CHECK(virtqueue_wait_used(&queue, 2, NULL, 1000000, false, &waits) == -110);
    CHECK(fake_ns == 1000000 && !waits && !blocked);
    CHECK(virtqueue_wait_used(&queue, 2, &completion, 1000000, true, &waits) == -22);
    started = true;
    __atomic_store_n(&queue.used->idx, 3, __ATOMIC_RELEASE);
    CHECK(virtqueue_wait_used(&queue, 2, NULL, 1, false, NULL) == -5 && queue.broken);
    CHECK(queue.num_free == 4 && queue.num_pending == 2);
    CHECK(virtqueue_wait_used(NULL, 1, NULL, 1, false, NULL) == -22);
    virtqueue_t uninitialized = { .size = 8 };
    CHECK(virtqueue_wait_used(&uninitialized, 1, NULL, 1, false, NULL) == -22);
    CHECK(virtqueue_wait_used(&queue, 0, NULL, 1, false, NULL) == -22);
    use_fake_clock = false;
    init_queue();
    irq_depth = 1;
    CHECK(virtqueue_wait_used(&queue, 2, &completion, 1000000, true, &waits) == -22);
    CHECK(!waits && list_is_empty(&completion.waiters));
    irq_depth = 0;
    CHECK(virtqueue_wait_used(&queue, 3, &completion, 1, true, &waits) == -22);
    use_fake_clock = true;
    fake_ns = 0;
    after_irq_unlock = expire_after_registration;
    CHECK(virtqueue_wait_used(&queue, 2, &completion, 1000000, true, &waits) == -110);
    CHECK(!waits && !after_irq_unlock && list_is_empty(&completion.waiters));
    use_fake_clock = false;
    init_queue();
    queue.last_used_idx = UINT16_MAX;
    __atomic_store_n(&queue.used->idx, 1, __ATOMIC_RELEASE);
    CHECK(!virtqueue_wait_used(&queue, 2, NULL, 1, false, NULL)); /* 16-bit wrap. */
}

static void fenced_responses(void) {
    virtio_gpu_ctrl_hdr_t request = { .flags = VIRTIO_GPU_FLAG_FENCE, .fence_id = 0x123456780001ULL };
    virtio_gpu_ctrl_hdr_t response = { .type = VIRTIO_GPU_RESP_OK_NODATA, .flags = VIRTIO_GPU_FLAG_FENCE,
                                     .fence_id = request.fence_id };
    CHECK(virtio_gpu_fenced_response(&response, &request));
    response.fence_id++;
    CHECK(!virtio_gpu_fenced_response(&response, &request));
    response.fence_id = request.fence_id;
    response.flags = 0;
    CHECK(!virtio_gpu_fenced_response(&response, &request));
    response.flags = VIRTIO_GPU_FLAG_FENCE;
    response.type = VIRTIO_GPU_RESP_ERR_UNSPEC;
    CHECK(!virtio_gpu_fenced_response(&response, &request));
    response.type = VIRTIO_GPU_RESP_OK_NODATA;
    request.fence_id = response.fence_id = 0;
    CHECK(!virtio_gpu_fenced_response(&response, &request));
}

/* Exercise the actual worker transaction, not just the fence predicate. The
 * device model walks DMA descriptors on notify and can finish after the CPU
 * has registered its wait, return malformed responses, or keep owning DMA. */
enum device_result { COMPLETE, NO_FENCE, WRONG_FENCE, ERROR_REPLY, SHORT_REPLY,
                     BAD_ID, DUPLICATE_ID, PARTIAL, TIMEOUT };
static enum device_result device_result;
static bool reverse_used, reset_ack;
static unsigned notifications, resets;
static char device_log[256];
static uint32_t pinned_pixels[WIDTH * HEIGHT];
static _Alignas(16) uint8_t gpu_ring[1024], gpu_commands[PAGE_SIZE], gpu_responses[PAGE_SIZE];
static virtqueue_slot_t gpu_slots[8];
static virtio_pci_common_cfg_t gpu_common;
static volatile uint16_t gpu_doorbell;

static uint16_t gpu_batch_head(unsigned index) {
    return g_ctrl_queue.avail->ring[(uint16_t)(g_ctrl_queue.avail_idx - 2 + index) % g_ctrl_queue.size];
}

static void complete_gpu_batch(void) {
    CHECK(g_scanout.in_flight && !memcmp(device_pixels, pinned_pixels, sizeof(pinned_pixels)));
    uint16_t base = g_ctrl_queue.last_used_idx;
    for (unsigned i = 0; i < 2; ++i) {
        uint16_t head = gpu_batch_head(i);
        vring_desc_t *command = &g_ctrl_queue.desc[head];
        vring_desc_t *reply = &g_ctrl_queue.desc[command->next];
        virtio_gpu_ctrl_hdr_t request;
        memcpy(&request, (const void *)(uintptr_t)command->addr, sizeof(request));
        virtio_gpu_ctrl_hdr_t response = { .type = VIRTIO_GPU_RESP_OK_NODATA,
                                          .flags = request.flags, .fence_id = request.fence_id };
        if (i == 1) {
            if (device_result == NO_FENCE) response.flags = 0;
            if (device_result == WRONG_FENCE) ++response.fence_id;
            if (device_result == ERROR_REPLY) response.type = VIRTIO_GPU_RESP_ERR_UNSPEC;
        }
        memcpy((void *)(uintptr_t)reply->addr, &response, sizeof(response));
        unsigned pos = reverse_used ? 1 - i : i;
        uint32_t id = device_result == BAD_ID && i == 1 ? g_ctrl_queue.size :
                      device_result == DUPLICATE_ID ? gpu_batch_head(0) : head;
        uint32_t len = device_result == SHORT_REPLY && i == 1 ? sizeof(response) - 1 : sizeof(response);
        g_ctrl_queue.used->ring[(uint16_t)(base + pos) % g_ctrl_queue.size] = (vring_used_elem_t){ id, len };
    }
    __atomic_store_n(&g_ctrl_queue.used->idx, (uint16_t)(base + (device_result == PARTIAL ? 1 : 2)), __ATOMIC_RELEASE);
    if (virtio_gpu_get_irq_vector() >= 0) wait_queue_wake_all(&g_completion_wq);
}

void virtio_pci_notify(volatile uint16_t *notify, uint16_t index) {
    CHECK(notify == &gpu_doorbell && !index);
    ++notifications;
    assert_sleepable();
    CHECK(!g_virtio_gpu_lock.lock && g_scanout.in_flight && g_ctrl_queue.num_pending == 2);
    CHECK(g_ctrl_queue.num_free == 4);
    memcpy(pinned_pixels, device_pixels, sizeof(pinned_pixels));
    uint64_t previous_fence = 0;
    for (unsigned i = 0; i < 2; ++i) {
        uint16_t head = gpu_batch_head(i);
        vring_desc_t *command = &g_ctrl_queue.desc[head];
        vring_desc_t *reply = &g_ctrl_queue.desc[command->next];
        CHECK(command->flags == VRING_DESC_F_NEXT && reply->flags == VRING_DESC_F_WRITE);
        CHECK(reply->len == sizeof(virtio_gpu_ctrl_hdr_t));
        const virtio_gpu_ctrl_hdr_t *header = (const void *)(uintptr_t)command->addr;
        CHECK(header->type == (i ? VIRTIO_GPU_CMD_RESOURCE_FLUSH : VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D));
        CHECK(header->flags == VIRTIO_GPU_FLAG_FENCE && header->fence_id > previous_fence);
        previous_fence = header->fence_id;
        virtio_gpu_rect_t rect;
        if (!i) {
            const virtio_gpu_transfer_to_host_2d_t *xfer = (const void *)header;
            CHECK(command->len == sizeof(*xfer) && xfer->resource_id == 1);
            rect = xfer->r;
            CHECK(xfer->offset == (uint64_t)rect.y * g_screen_pitch + (uint64_t)rect.x * 4);
        } else {
            const virtio_gpu_resource_flush_t *flush = (const void *)header;
            CHECK(command->len == sizeof(*flush) && flush->resource_id == 1);
            rect = flush->r;
        }
        CHECK(rect.x == (notifications == 1 ? 2 : 0) && rect.y == (notifications == 1 ? 3 : 0));
        CHECK(rect.width == WIDTH - (notifications == 1 ? 4 : 0));
        CHECK(rect.height == HEIGHT - (notifications == 1 ? 6 : 0));
    }
    /* Producers remain nonblocking even when the device has not completed.
     * Their writes must not modify the in-flight DMA image. */
    uint32_t src[WIDTH * HEIGHT];
    for (size_t i = 0; i < WIDTH * HEIGHT; ++i) src[i] = 0xabcdef12;
    virtio_gpu_blit(src, WIDTH, 0, 0, WIDTH, HEIGHT);
    CHECK(!memcmp(pinned_pixels, device_pixels, sizeof(pinned_pixels)));
    if (device_result != TIMEOUT) before_block = complete_gpu_batch;
}

bool virtio_pci_reset(virtio_pci_t *transport) {
    CHECK(transport == &g_transport && g_ctrl_failed && g_ctrl_queue.broken);
    CHECK(!virtio_gpu_is_active() && g_scanout.in_flight);
    CHECK(!memcmp(pinned_pixels, device_pixels, sizeof(pinned_pixels)));
    assert_sleepable();
    ++resets;
    if (reset_ack) transport->started = false;
    return reset_ack;
}

void klog(log_level_t level, const char *fmt, ...) {
    CHECK(level == LOG_LEVEL_WARN);
    va_list args;
    va_start(args, fmt);
    int length = vsnprintf(device_log, sizeof(device_log), fmt, args);
    va_end(args);
    CHECK(length >= 0 && (size_t)length < sizeof(device_log));
}

static void init_gpu_batch(enum device_result result, bool irq) {
    /* Each case models a new boot. Never reinitialize live device DMA. */
    device_result = result;
    before_block = NULL;
    notifications = resets = 0;
    device_log[0] = '\0';
    g_ctrl_failed = false;
    g_virtio_gpu_active = g_deferred_present = true;
    g_present_thread = &self;
    g_present_count = g_wait_sleeps = 0;
    g_irq_vector = irq ? 96 : -19;
    g_screen_width = WIDTH;
    g_screen_height = HEIGHT;
    g_screen_pitch = WIDTH * sizeof(uint32_t);
    g_fb_virt = device_pixels;
    g_staging = staging;
    g_cmd_buf = gpu_commands;
    g_cmd_buf_phys = (uintptr_t)gpu_commands;
    g_resp_buf = gpu_responses;
    g_resp_buf_phys = (uintptr_t)gpu_responses;
    g_ctrl_qsize = 8;
    g_ctrl_notify_addr = &gpu_doorbell;
    g_transport = (virtio_pci_t){ .common = &gpu_common, .started = true };
    CHECK(!virtqueue_init(&g_ctrl_queue, 8, gpu_ring, 0x1000, sizeof(gpu_ring), gpu_slots));
    wait_queue_init(&g_completion_wq);
    wait_queue_init(&g_present_wq);
    for (size_t i = 0; i < WIDTH * HEIGHT; ++i) device_pixels[i] = i;
    CHECK(!scanout_init(&g_scanout, staging, device_pixels, WIDTH, HEIGHT));
    CHECK(scanout_damage(&g_scanout, 2, 3, WIDTH - 4, HEIGHT - 6));
    checked_queue = &g_ctrl_queue;
    checked_scanout = &g_scanout;
    use_fake_clock = true;
    fake_ns = 0;
}

static void worker_transactions(void) {
    for (unsigned irq = 0; irq < 2; ++irq) {
        for (unsigned order = 0; order < 2; ++order) {
            for (enum device_result result = COMPLETE; result <= TIMEOUT; ++result) {
                for (unsigned ack = 0; ack < 2; ++ack) {
                    init_gpu_batch(result, irq);
                    reverse_used = order;
                    reset_ack = ack;
                    bool ok = virtio_gpu_present_pending();
                    CHECK(ok == (result == COMPLETE));
                    CHECK(notifications == 1 && g_wait_sleeps > 0);
                    CHECK(list_is_empty(&g_completion_wq.waiters));
                    CHECK(!memcmp(pinned_pixels, device_pixels, sizeof(pinned_pixels)));
                    if (ok) {
                        CHECK(!resets && g_present_count == 1 && !g_ctrl_failed && virtio_gpu_is_active());
                        CHECK(!g_scanout.in_flight && scanout_pending(&g_scanout));
                        CHECK(g_ctrl_queue.num_free == 8 && !g_ctrl_queue.num_pending);
                        /* Drain the newer frame through the production GPU
                         * path too, reusing the reclaimed descriptors. */
                        CHECK(virtio_gpu_present_pending());
                        CHECK(g_present_count == 2 && notifications == 2 && !resets);
                        CHECK(!g_scanout.in_flight && g_ctrl_queue.num_free == 8 && !g_ctrl_queue.num_pending);
                        for (size_t i = 0; i < WIDTH * HEIGHT; ++i) CHECK(device_pixels[i] == 0xabcdef12);
                    } else {
                        CHECK(resets == 1 && !g_present_count && g_ctrl_failed && !virtio_gpu_is_active());
                        CHECK(g_scanout.in_flight && g_scanout.dirty && g_ctrl_queue.broken);
                        CHECK(g_transport.started == !reset_ack);
                        if (result >= PARTIAL) {
                            CHECK(strstr(device_log, "error=-110"));
                            CHECK(g_ctrl_queue.num_free == 4 && g_ctrl_queue.num_pending == 2);
                            /* Even a late used entry after failed reset cannot
                             * authorize another frame or scratch/DMA reuse. */
                            complete_gpu_batch();
                            virtqueue_completion_t used;
                            CHECK(virtqueue_pop(&g_ctrl_queue, &used) == -5);
                        }
                        CHECK(!virtio_gpu_present_pending() && resets == 1 && notifications == 1);
                    }
                }
            }
        }
    }
    use_fake_clock = false;
}

int main(void) {
    damage_and_ownership();
    concurrent_producers();
    completion_waits();
    fenced_responses();
    worker_transactions();
    puts("PASS: staged scanout, 4 producers, IRQ wait races/deadlines, real GPU batches/fences, malformed/late/partial replies, reset/timeout DMA ownership");
    return 0;
}
