/*
 * SzpontOS - VirtIO GPU / VirtIO-VGA 2D Driver (virtio_gpu.c)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/virtio_gpu.h>
#include <drivers/drm.h>
#include <drivers/framebuffer.h>
#include <drivers/pci.h>
#include <drivers/dma.h>
#include <drivers/scanout.h>
#include <drivers/virtqueue_wait.h>
#include <sched/sched.h>
#include <arch/x86_64/io.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/heap.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>
#include <kernel/string.h>

static bool g_virtio_gpu_active = false;
static spinlock_t g_virtio_gpu_lock = SPINLOCK_INIT; /* geometry and producer admission */
static bool g_retiring;
static unsigned g_producers;
static void (*g_fallback)(const uint32_t *, size_t, size_t, size_t, size_t, size_t);
/* A single sleepable owner covers the control ring, scratch buffers and
 * DMA consumer. Console producers only acquire the short staging row lock. */
static bool g_queue_owned;
static void virtio_gpu_lock(void) {
    while (__atomic_test_and_set(&g_queue_owned, __ATOMIC_ACQUIRE)) thread_sleep(1);
}

static void virtio_gpu_unlock(void);
static void check_display_locked(bool probe);

static pci_device_t *g_vgpu_pci = NULL;
static virtio_pci_t g_transport;

static uint16_t g_ctrl_qsize = 0;
static virtqueue_t g_ctrl_queue;
static virtqueue_slot_t *g_ctrl_slots = NULL;
static bool g_ctrl_failed = false;
static bool g_dma_quarantined = false;
static bool g_resource_missing;
static unsigned g_recovery_attempts;
static volatile uint16_t *g_ctrl_notify_addr = NULL;
static int g_irq_vector = -1;
static uint64_t g_irq_count;
static wait_queue_t g_completion_wq, g_present_wq;
static thread_t *g_present_thread;
static bool g_deferred_present;
static scanout_t g_scanout;
static uint32_t *g_staging;
static uint64_t g_wait_sleeps, g_present_count;

/* cursorq has no feature bit. Keep the split ring and two disjoint outbound
 * commands in one device-lifetime page. The second is only for a late hide. */
static virtqueue_t g_cursorq;
static virtqueue_slot_t g_cursor_slots[8];
static uintptr_t g_cursor_page;
static volatile uint16_t *g_cursor_notify;
static bool g_cursor_available;
static void cursor_reset_locked(void);

static void setup_cursor_queue(void) {
    int max = virtio_pci_queue_size(&g_transport, 1);
    if (max < 2) return;
    uint16_t size = MIN(max, 8);
    void *ring = dma_alloc_zero(PAGE_SIZE, &g_cursor_page, true);
    if (!ring || virtqueue_init(&g_cursorq, size, ring, g_cursor_page, PAGE_SIZE / 2, g_cursor_slots) ||
        virtio_pci_setup_queue(&g_transport, 1, &g_cursorq, &g_cursor_notify)) return;
    __atomic_store_n(&g_cursor_available, true, __ATOMIC_RELEASE);
    klog_info("VirtIO-GPU: cursorq ready (%u descriptors)", size);
}

/* Do not take the GPU/DRM/console locks here: the interrupted command path can
 * hold them while polling. MSI-X does not require the legacy ISR bit to be set,
 * but reading it acknowledges any configuration/legacy status before EOI. */
static void virtio_gpu_interrupt(void *arg) {
    virtio_pci_t *transport = arg;
    (void)mmio_read8(transport->isr);
    __atomic_fetch_add(&g_irq_count, 1, __ATOMIC_RELAXED);
    wait_queue_wake_all(&g_completion_wq);
}

int virtio_gpu_get_irq_vector(void) { return __atomic_load_n(&g_irq_vector, __ATOMIC_RELAXED); }
uint64_t virtio_gpu_get_irq_count(void) { return __atomic_load_n(&g_irq_count, __ATOMIC_RELAXED); }
uint64_t virtio_gpu_get_wait_sleeps(void) { return __atomic_load_n(&g_wait_sleeps, __ATOMIC_RELAXED); }
uint64_t virtio_gpu_get_present_count(void) { return __atomic_load_n(&g_present_count, __ATOMIC_RELAXED); }

#define VGPU_CONTROL_SIZE PAGE_SIZE
#define VGPU_PAYLOAD_SIZE (512 * 1024)
#define VGPU_PAYLOAD_PAGES (VGPU_PAYLOAD_SIZE / PAGE_SIZE)

/* Virgl 3D State */
static bool g_has_virgl_3d = false;
static bool g_context_init;
static uint32_t g_next_resource_id = 2;
static uint64_t g_next_fence_id = 1;

/* Virgl Capset Cache */
typedef struct {
    uint32_t id;
    uint32_t version;
    uint32_t size;
    uint8_t data[2048];
    bool valid;
} virtio_gpu_capset_cache_t;

static virtio_gpu_capset_cache_t g_capset_virgl;
static virtio_gpu_capset_cache_t g_capset_virgl2;

/* Preallocated DMA buffers for commands and responses */
static uint8_t *g_cmd_buf = NULL;
static uintptr_t g_cmd_buf_phys = 0;
static uint8_t *g_resp_buf = NULL;
static uintptr_t g_resp_buf_phys = 0;
static dma_sg_buffer_t g_extra_buf;
/* The existing GPU transaction lock serializes these CPU-only arrays. */
static dma_segment_t g_extra_segments[VGPU_PAYLOAD_PAGES];
static virtqueue_buffer_t g_command_buffers[VGPU_PAYLOAD_PAGES + 2];
static vring_desc_t *g_indirect_desc;
static uintptr_t g_indirect_phys;

/* Primary Framebuffer Scanout Buffer */
static uint32_t g_scanout_id = 1;
/* Output index and host resource IDs are separate namespaces. */
static uint32_t g_output;
static virtio_gpu_output_t g_display;
static bool g_disconnected;
static bool g_disabled;
static uint32_t g_screen_width = 1280;
static uint32_t g_screen_height = 800;
static uint32_t g_screen_pitch = 1280 * 4;
static uint32_t *g_fb_virt = NULL;
static uintptr_t g_fb_phys = 0;
static size_t g_fb_size = 0;
static size_t g_fb_num_pages = 0;

static void *alloc_dma_zero(size_t size, uintptr_t *phys_out) {
    return dma_alloc_zero(size, phys_out, true);
}

/* Unlike the kernel heap the page allocator can fail without panicking.
 * scanout_init fills the entire CPU image before publishing it. */
static uint32_t *alloc_staging(size_t bytes) {
    uintptr_t phys = pmm_alloc_pages(DIV_ROUND_UP(bytes, PAGE_SIZE));
    return phys ? PHYS_TO_VIRT(phys) : NULL;
}

/* The GPU is probed before the scheduler starts. Reset must finish before
 * features are selected or pages from an abandoned queue can be freed. */
static bool virtio_gpu_reset(void) {
    __atomic_store_n(&g_irq_vector, -1, __ATOMIC_RELAXED);
    if (virtio_pci_reset(&g_transport)) return true;
    klog_warn("VirtIO-GPU: Device reset timed out");
    return false;
}

static bool virtio_gpu_negotiate(uint64_t *accepted) {
    uint64_t supported = VIRTIO_F_INDIRECT_DESC | VIRTIO_GPU_F_EDID;
    if (g_transport.device_length >= 16) supported |= VIRTIO_GPU_F_VIRGL | VIRTIO_GPU_F_CONTEXT_INIT;
    if (virtio_pci_negotiate(&g_transport, supported, 0)) {
        klog_warn("VirtIO-GPU: Device rejected features or lacks VERSION_1");
        return false;
    }
    *accepted = g_transport.accepted_features;
    klog_info("VirtIO-GPU: Features offered=0x%lx accepted=0x%lx (split queue)", g_transport.offered_features, *accepted);
    return true;
}

/* A late completion must never observe overwritten scratch buffers or reused
 * descriptors. Disable this queue first; only reset acknowledgement permits
 * the initialization failure path to release its DMA allocations. */
static void virtio_gpu_fail_queue(void) {
    if (g_ctrl_failed) return;
    g_ctrl_failed = true;
    /* Recovery only negotiates 2D. All previous context IDs are now lost. */
    __atomic_store_n(&g_has_virgl_3d, false, __ATOMIC_RELEASE);
    virtqueue_break(&g_ctrl_queue);
    __atomic_store_n(&g_cursor_available, false, __ATOMIC_RELEASE);
    g_dma_quarantined = !virtio_gpu_reset();
}

static bool virtio_gpu_send_command(const void *cmd, size_t cmd_size,
                                    const void *extra, size_t extra_size,
                                    void *resp, size_t resp_size) {
    g_resource_missing = false;
    if (g_ctrl_failed || !g_transport.common || !g_cmd_buf || !cmd || !resp ||
        cmd_size < sizeof(virtio_gpu_ctrl_hdr_t) || resp_size < sizeof(virtio_gpu_ctrl_hdr_t) ||
        (extra_size && !extra))
        return false;

    if (cmd_size > VGPU_CONTROL_SIZE || extra_size > VGPU_PAYLOAD_SIZE || resp_size > VGPU_CONTROL_SIZE)
        return false;

    size_t segments = 0;
    if (extra_size) {
        /* Page-sized ranges keep normal payloads bounded and exercise scatter
         * DMA. For a larger stream, merge contiguous pages to fit queue limits. */
        uint32_t max_segment = DIV_ROUND_UP(extra_size, PAGE_SIZE) + 2 <= g_ctrl_qsize ? PAGE_SIZE : UINT32_MAX;
        if (dma_sg_segments(&g_extra_buf, 0, extra_size, max_segment, g_extra_segments,
                            VGPU_PAYLOAD_PAGES, &segments) || segments + 2 > g_ctrl_qsize)
            return false;
    }
    memcpy(g_cmd_buf, cmd, cmd_size);
    if (extra_size && dma_sg_write(&g_extra_buf, 0, extra, extra_size)) return false;
    memset(g_resp_buf, 0, resp_size);

    uint16_t count = 0, id;
    g_command_buffers[count++] = (virtqueue_buffer_t){ g_cmd_buf_phys, cmd_size, false };
    for (size_t i = 0; i < segments; ++i)
        g_command_buffers[count++] = (virtqueue_buffer_t){ g_extra_segments[i].addr, g_extra_segments[i].length, false };
    g_command_buffers[count++] = (virtqueue_buffer_t){ g_resp_buf_phys, resp_size, true };
    int submitted = extra_size && g_indirect_desc && g_ctrl_queue.indirect ?
        virtqueue_submit_indirect(&g_ctrl_queue, g_command_buffers, count, g_indirect_desc,
                                  g_indirect_phys, PAGE_SIZE, NULL, &id) :
        virtqueue_submit(&g_ctrl_queue, g_command_buffers, count, NULL, &id);
    if (submitted) {
        if (g_ctrl_queue.broken) virtio_gpu_fail_queue();
        return false;
    }

    /* Ring doorbell */
    virtio_pci_notify(g_ctrl_notify_addr, 0);

    bool sleepable = sched_is_started() && interrupts_enabled() && sched_get_current_thread();
    wait_queue_t *wq = virtio_gpu_get_irq_vector() >= 0 ? &g_completion_wq : NULL;
    if (virtqueue_wait_used(&g_ctrl_queue, 1, wq, 1000000000ULL, sleepable, &g_wait_sleeps)) {
        virtio_gpu_fail_queue();
        klog_warn("VirtIO-GPU: Command timeout! (type: 0x%x)", ((virtio_gpu_ctrl_hdr_t *)cmd)->type);
        return false;
    }

    virtqueue_completion_t used;
    if (virtqueue_pop(&g_ctrl_queue, &used) != 1 || used.id != id) {
        virtio_gpu_fail_queue();
        return false;
    }
    /* An optional EDID error or short reply is not a broken queue. Some
     * devices return only the populated prefix of the wire structure. */
    if (((const virtio_gpu_ctrl_hdr_t *)cmd)->type == VIRTIO_GPU_CMD_GET_EDID) {
        virtio_gpu_resp_edid_t *reply = resp;
        size_t prefix = sizeof(*reply) - sizeof(reply->edid);
        if (resp_size != sizeof(*reply) || used.len < prefix || used.len > resp_size) return false;
        memcpy(reply, g_resp_buf, used.len);
        return reply->hdr.type == VIRTIO_GPU_RESP_OK_EDID && reply->size <= used.len - prefix;
    }
    if (used.len < sizeof(virtio_gpu_ctrl_hdr_t)) {
        virtio_gpu_fail_queue();
        return false;
    }
    if (used.len < resp_size) return false;
    memcpy(resp, g_resp_buf, resp_size);

    virtio_gpu_ctrl_hdr_t *hdr = (virtio_gpu_ctrl_hdr_t *)resp;
    const virtio_gpu_ctrl_hdr_t *request = cmd;
    if ((request->flags & VIRTIO_GPU_FLAG_FENCE) &&
        (!(hdr->flags & VIRTIO_GPU_FLAG_FENCE) || hdr->fence_id != request->fence_id)) {
        virtio_gpu_fail_queue();
        return false;
    }
    g_resource_missing = hdr->type == VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
    if (resp_size == sizeof(*hdr)) return hdr->type == VIRTIO_GPU_RESP_OK_NODATA;
    return hdr->type >= VIRTIO_GPU_RESP_OK_NODATA && hdr->type < VIRTIO_GPU_RESP_ERR_UNSPEC;
}

static bool virtio_gpu_fenced_response(const virtio_gpu_ctrl_hdr_t *response,
                                       const virtio_gpu_ctrl_hdr_t *request) {
    return request->fence_id && (request->flags & VIRTIO_GPU_FLAG_FENCE) &&
           response->type == VIRTIO_GPU_RESP_OK_NODATA && (response->flags & VIRTIO_GPU_FLAG_FENCE) &&
           response->fence_id == request->fence_id;
}

static bool virtio_gpu_send_batch_xfer_and_flush(const virtio_gpu_transfer_to_host_2d_t *xfer,
                                                 const virtio_gpu_resource_flush_t *flush) {
    if (g_ctrl_failed || !g_transport.common || !g_cmd_buf)
        return false;

    if (g_ctrl_qsize < 4)
        return false;

    memcpy(g_cmd_buf, xfer, sizeof(*xfer));
    memcpy(g_cmd_buf + 256, flush, sizeof(*flush));

    memset(g_resp_buf, 0, 512);

    virtqueue_buffer_t buffers[2] = {
        { g_cmd_buf_phys, sizeof(*xfer), false },
        { g_resp_buf_phys, sizeof(virtio_gpu_ctrl_hdr_t), true },
    };
    uint16_t ids[2];
    if (virtqueue_submit(&g_ctrl_queue, buffers, 2, NULL, &ids[0])) return false;
    buffers[0] = (virtqueue_buffer_t){ g_cmd_buf_phys + 256, sizeof(*flush), false };
    buffers[1].addr += 256;
    if (virtqueue_submit(&g_ctrl_queue, buffers, 2, NULL, &ids[1])) {
        virtio_gpu_fail_queue();
        return false;
    }

    /* Single doorbell ring to trigger host batch processing */
    virtio_pci_notify(g_ctrl_notify_addr, 0);

    /* The queue owner can sleep without blocking console producers. */
    bool sleepable = __atomic_load_n(&g_deferred_present, __ATOMIC_ACQUIRE) &&
                     sched_is_started() && interrupts_enabled() && sched_get_current_thread();
    wait_queue_t *irq_wq = virtio_gpu_get_irq_vector() >= 0 ? &g_completion_wq : NULL;
    int rc = virtqueue_wait_used(&g_ctrl_queue, 2, irq_wq, 1000000000ULL, sleepable, &g_wait_sleeps);
    if (rc) {
        uint16_t used = __atomic_load_n(&g_ctrl_queue.used->idx, __ATOMIC_ACQUIRE);
        virtio_gpu_fail_queue();
        klog_warn("VirtIO-GPU: Batch flush failed (error=%d, used=%u)", rc, used);
        return false;
    }

    unsigned completed = 0;
    for (unsigned i = 0; i < 2; ++i) {
        virtqueue_completion_t used;
        if (virtqueue_pop(&g_ctrl_queue, &used) != 1 ||
            (used.id != ids[0] && used.id != ids[1])) {
            virtio_gpu_fail_queue();
            return false;
        }
        unsigned index = used.id == ids[0] ? 0 : 1;
        if ((completed & (1U << index)) || used.len < sizeof(virtio_gpu_ctrl_hdr_t)) {
            virtio_gpu_fail_queue();
            return false;
        }
        completed |= 1U << index;
    }
    virtio_gpu_ctrl_hdr_t *xfer_resp = (virtio_gpu_ctrl_hdr_t *)g_resp_buf;
    virtio_gpu_ctrl_hdr_t *flush_resp = (virtio_gpu_ctrl_hdr_t *)(g_resp_buf + 256);
    /* A fenced response, not just a used descriptor, establishes that the
     * host has finished accessing this snapshot. It may now be overwritten. */
    if (virtio_gpu_fenced_response(xfer_resp, &xfer->hdr) &&
        virtio_gpu_fenced_response(flush_resp, &flush->hdr)) return true;
    /* Only a fenced device error permits an in-place retry. */
    if (!(xfer_resp->flags & VIRTIO_GPU_FLAG_FENCE) || xfer_resp->fence_id != xfer->hdr.fence_id ||
        !(flush_resp->flags & VIRTIO_GPU_FLAG_FENCE) || flush_resp->fence_id != flush->hdr.fence_id)
        virtio_gpu_fail_queue();
    return false;
}

static bool virtio_gpu_flush_sync(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    /* 1. Transfer dirty rectangle to host 2D resource */
    virtio_gpu_transfer_to_host_2d_t xfer;
    memset(&xfer, 0, sizeof(xfer));
    xfer.hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    xfer.hdr.flags = VIRTIO_GPU_FLAG_FENCE;
    xfer.hdr.fence_id = virtio_gpu_alloc_fence_id();
    xfer.resource_id = g_scanout_id;
    xfer.offset = ((uint64_t)y * g_screen_pitch) + ((uint64_t)x * 4);
    xfer.r.x = x;
    xfer.r.y = y;
    xfer.r.width = w;
    xfer.r.height = h;

    /* 2. Flush resource to host display scanout */
    virtio_gpu_resource_flush_t flush;
    memset(&flush, 0, sizeof(flush));
    flush.hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
    flush.hdr.flags = VIRTIO_GPU_FLAG_FENCE;
    flush.hdr.fence_id = virtio_gpu_alloc_fence_id();
    flush.resource_id = g_scanout_id;
    flush.r.x = x;
    flush.r.y = y;
    flush.r.width = w;
    flush.r.height = h;

    /* Batch both commands to minimize VM exit overhead */
    return virtio_gpu_send_batch_xfer_and_flush(&xfer, &flush);
}

void virtio_gpu_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!virtio_gpu_is_active()) return;
    if (__atomic_load_n(&g_deferred_present, __ATOMIC_ACQUIRE)) {
        if (scanout_damage(&g_scanout, x, y, w, h)) wait_queue_wake_one(&g_present_wq);
        return;
    }
    if (__atomic_test_and_set(&g_queue_owned, __ATOMIC_ACQUIRE)) return;
    if (!g_disabled && x < g_screen_width && y < g_screen_height && w && h &&
        !virtio_gpu_flush_sync(x, y, MIN(w, g_screen_width - x), MIN(h, g_screen_height - y)) &&
        !g_ctrl_failed) virtio_gpu_fail_queue();
    virtio_gpu_unlock();
}

static bool virtio_gpu_present_pending(void) {
    scanout_rect_t rect;
    uint64_t token;
    if (!virtio_gpu_is_active() || g_ctrl_failed || g_disabled || g_disconnected) return false;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (!scanout_begin_present(&g_scanout, &rect, &token)) return false;
        if (virtio_gpu_flush_sync(rect.x, rect.y, rect.width, rect.height)) {
            scanout_present_complete(&g_scanout, token, SCANOUT_PRESENT_OK);
            g_recovery_attempts = 0;
            __atomic_fetch_add(&g_present_count, 1, __ATOMIC_RELAXED);
            return true;
        }
        if (attempt || g_ctrl_queue.broken) virtio_gpu_fail_queue();
        if (g_dma_quarantined) return false;
        scanout_present_complete(&g_scanout, token, SCANOUT_PRESENT_ERROR);
        if (g_ctrl_failed) break;
    }
    return false;
}

static void virtio_gpu_present_worker(void) {
    uint64_t notified = 0;
    for (;;) {
        wait_node_t waiter;
        wait_queue_prepare(&g_present_wq, &waiter, NULL);
        if (!virtio_gpu_is_active()) {
            wait_queue_cancel(&g_present_wq, &waiter);
            /* Never take KMS ownership under the control queue lock. */
            drm_backend_changed();
            thread_exit(0);
            return;
        }
        /* Configuration interrupts may be suppressed or share the queue
         * vector. Poll events even on an idle or DPMS-disabled desktop. */
        if (__atomic_load_n(&g_disabled, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&g_disconnected, __ATOMIC_ACQUIRE) || !scanout_pending(&g_scanout))
            wait_queue_commit_timeout(&g_present_wq, &waiter, 250, true);
        else wait_queue_cancel(&g_present_wq, &waiter);
        virtio_gpu_lock();
        if (virtio_gpu_is_active()) check_display_locked(false);
        if (!g_disabled) virtio_gpu_present_pending();
        virtio_gpu_unlock();
        virtio_gpu_output_t output;
        if (virtio_gpu_get_output(&output) && output.version != notified) {
            notified = output.version;
            drm_backend_changed();
        }
    }
}

bool virtio_gpu_start_worker(void) {
    if (!virtio_gpu_is_active() || !g_staging || sched_is_started()) return false;
    if (g_present_thread) return true;
    process_t *kernel = process_get_by_pid(0);
    if (!kernel) return false;
    g_present_thread = thread_create(kernel, virtio_gpu_present_worker, false);
    if (!g_present_thread) return false;
    scanout_damage(&g_scanout, 0, 0, g_screen_width, g_screen_height);
    __atomic_store_n(&g_deferred_present, true, __ATOMIC_RELEASE);
    klog_info("VirtIO-GPU: Deferred 2D presentation worker ready (%s completion)",
              virtio_gpu_get_irq_vector() >= 0 ? "MSI-X" : "timed polling");
    return true;
}

bool virtio_gpu_blit(const uint32_t *src, size_t pitch_pixels, size_t dst_x, size_t dst_y, size_t w, size_t h) {
    return virtio_gpu_blit_generation(src, pitch_pixels, dst_x, dst_y, w, h, 0);
}

bool virtio_gpu_blit_generation(const uint32_t *src, size_t pitch_pixels, size_t dst_x, size_t dst_y,
                                size_t w, size_t h, uint64_t generation) {
    if (!virtio_gpu_is_active() || !src || __atomic_load_n(&g_disabled, __ATOMIC_ACQUIRE)) return false;

    if (__atomic_load_n(&g_deferred_present, __ATOMIC_ACQUIRE)) {
        uint64_t flags;
        spinlock_acquire_irqsave(&g_virtio_gpu_lock, &flags);
        bool admitted = !g_retiring;
        if (admitted) __atomic_add_fetch(&g_producers, 1, __ATOMIC_RELAXED);
        spinlock_release_irqrestore(&g_virtio_gpu_lock, flags);
        if (!admitted) return false;
        bool copied = scanout_blit_generation(&g_scanout, src, pitch_pixels, dst_x, dst_y, w, h, generation);
        __atomic_sub_fetch(&g_producers, 1, __ATOMIC_RELEASE);
        if (copied && !__atomic_load_n(&g_disconnected, __ATOMIC_ACQUIRE))
            wait_queue_wake_one(&g_present_wq);
        return copied;
    }

    /* Early boot or no scheduler worker: console callbacks cannot sleep. */
    if (__atomic_test_and_set(&g_queue_owned, __ATOMIC_ACQUIRE)) return false;
    bool ok = !g_disabled &&
              scanout_blit_generation(&g_scanout, src, pitch_pixels, dst_x, dst_y, w, h, generation) &&
              (g_disconnected || virtio_gpu_present_pending());
    virtio_gpu_unlock();
    return ok;
}

bool virtio_gpu_is_active(void) {
    return __atomic_load_n(&g_virtio_gpu_active, __ATOMIC_ACQUIRE);
}

typedef struct {
    uint32_t id, width, height;
    uintptr_t phys;
    uint32_t *dma, *staging;
    bool ready;
} gpu_surface_t;

/* At most one inactive surface, reused for alternating page flips. Failed
 * retirement blocks further allocation until the device releases ownership. */
static gpu_surface_t g_spare;

static bool surface_command(void *cmd, size_t size, const virtio_gpu_mem_entry_t *entry) {
    virtio_gpu_ctrl_hdr_t *hdr = cmd, response;
    hdr->flags = VIRTIO_GPU_FLAG_FENCE;
    hdr->fence_id = virtio_gpu_alloc_fence_id();
    return virtio_gpu_send_command(cmd, size, entry, entry ? sizeof(*entry) : 0,
                                   &response, sizeof(response));
}

static bool unref_locked(uint32_t id) {
    virtio_gpu_ctx_resource_t drop = { .hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNREF, .resource_id = id };
    /* UNREF also detaches backing. Never recycle DMA on a lost fence. */
    return surface_command(&drop, sizeof(drop), NULL) || g_resource_missing || (g_ctrl_failed && !g_dma_quarantined);
}

bool virtio_gpu_unref_resource(uint32_t id) {
    virtio_gpu_lock();
    /* Old Virgl resources were already retired by an acknowledged reset. */
    bool ok = virtio_gpu_has_virgl() ? unref_locked(id) : !g_dma_quarantined;
    virtio_gpu_unlock();
    return ok;
}

static bool retire_surface(gpu_surface_t *s) {
    s->ready = false;
    if (s->id && !unref_locked(s->id)) return false;
    size_t pages = DIV_ROUND_UP((size_t)s->width * s->height * 4, PAGE_SIZE);
    if (s->dma) pmm_free_pages(s->phys, pages);
    if (s->staging) pmm_free_pages(VIRT_TO_PHYS(s->staging), pages);
    *s = (gpu_surface_t){0};
    return true;
}

static bool retire_spare(void) {
    return retire_surface(&g_spare);
}

static bool map_surface_format(gpu_surface_t *s, uint32_t id, uint32_t format) {
    virtio_gpu_resource_create_2d_t create = {
        .hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D, .resource_id = id,
        .format = format, .width = s->width, .height = s->height
    };
    if (!surface_command(&create, sizeof(create), NULL)) return false;
    s->id = id;
    virtio_gpu_resource_attach_backing_t attach = {
        .hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING, .resource_id = id, .nr_entries = 1
    };
    virtio_gpu_mem_entry_t entry = { .addr = s->phys, .length = s->width * s->height * 4 };
    s->ready = surface_command(&attach, sizeof(attach), &entry);
    return s->ready;
}

static bool map_surface(gpu_surface_t *s, uint32_t id) {
    return map_surface_format(s, id, VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM);
}

static int prepare_spare(uint32_t w, uint32_t h) {
    gpu_surface_t *s = &g_spare;
    if (s->ready && s->width == w && s->height == h) return 0;
    if (!retire_spare() || g_ctrl_failed) return -5;
    s->width = w;
    s->height = h;
    size_t bytes = (size_t)w * h * 4;
    s->dma = alloc_dma_zero(bytes, &s->phys);
    if (s->dma) s->staging = alloc_staging(bytes);
    if (!s->dma || !s->staging) {
        retire_spare();
        return -12;
    }
    if (!map_surface(s, virtio_gpu_alloc_resource_id())) {
        retire_spare();
        return -5;
    }
    return 0;
}

static bool bind_surface(uint32_t id, uint32_t w, uint32_t h) {
    virtio_gpu_set_scanout_t set = {
        .hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT, .scanout_id = g_output,
        .resource_id = id, .r = {0, 0, w, h}
    };
    if (!surface_command(&set, sizeof(set), NULL)) return false;
    if (!id) return true;
    virtio_gpu_resource_flush_t flush = {
        .hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH, .resource_id = id, .r = set.r
    };
    return surface_command(&flush, sizeof(flush), NULL);
}

static bool upload_frame(uint32_t id, uint32_t w, uint32_t h) {
    virtio_gpu_transfer_to_host_2d_t transfer = {
        .hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D, .resource_id = id, .r = {0, 0, w, h}
    };
    return surface_command(&transfer, sizeof(transfer), NULL);
}

/* All cursor state is serialized by the sleepable GPU owner. The guest BO
 * is only a source snapshot; it is never attached to the host cursor. */
static gpu_surface_t g_cursor;
static bool g_cursor_visible;
static int32_t g_cursor_x, g_cursor_y;
static uint32_t g_hot_x, g_hot_y;

bool virtio_gpu_has_cursor(void) {
    return virtio_gpu_is_active() && __atomic_load_n(&g_cursor_available, __ATOMIC_ACQUIRE);
}

/* Only after acknowledged device reset, outside the failing transaction. */
static void cursor_reset_locked(void) {
    __atomic_store_n(&g_cursor_available, false, __ATOMIC_RELEASE);
    g_cursor_visible = false;
    g_cursor.id = 0;
    retire_surface(&g_cursor);
    if (g_cursor_page) pmm_free_page(g_cursor_page);
    g_cursor_page = 0;
}

static bool cursor_submit(virtio_gpu_update_cursor_t cmd, bool emergency, uint16_t *id) {
    uintptr_t addr = g_cursor_page + PAGE_SIZE / 2 + (emergency ? sizeof(cmd) : 0);
    memcpy(PHYS_TO_VIRT(addr), &cmd, sizeof(cmd));
    virtqueue_buffer_t buffer = { addr, sizeof(cmd), false };
    if (virtqueue_submit(&g_cursorq, &buffer, 1, NULL, id)) return false;
    virtio_pci_notify(g_cursor_notify, 1);
    return true;
}

static bool cursor_send(bool show, bool move) {
    if (!virtio_gpu_has_cursor()) return false;
    /* DRM gives the top-left corner; VirtIO positions the hotspot. Preserve
     * negative edge positions as their 32-bit wire representation. */
    virtio_gpu_update_cursor_t cmd = {
        .hdr.type = move ? VIRTIO_GPU_CMD_MOVE_CURSOR : VIRTIO_GPU_CMD_UPDATE_CURSOR,
        .scanout_id = g_output, .x = (uint32_t)g_cursor_x + g_hot_x,
        .y = (uint32_t)g_cursor_y + g_hot_y, .resource_id = show ? g_cursor.id : 0,
        .hot_x = g_hot_x, .hot_y = g_hot_y
    };
    uint16_t id;
    virtqueue_completion_t used;
    if (cursor_submit(cmd, false, &id) &&
        !virtqueue_wait_used(&g_cursorq, 1, NULL, 100000000ULL, true, &g_wait_sleeps) &&
        virtqueue_pop(&g_cursorq, &used) == 1 && used.id == id) {
        g_cursor_visible = show;
        return true;
    }
    /* Preserve controlq and Virgl contexts. Never reuse a timed-out command;
     * if the host resumes, a final resource-zero update follows it. */
    cmd.hdr.type = VIRTIO_GPU_CMD_UPDATE_CURSOR;
    cmd.resource_id = 0;
    cursor_submit(cmd, true, &id);
    virtqueue_break(&g_cursorq);
    __atomic_store_n(&g_cursor_available, false, __ATOMIC_RELEASE);
    g_cursor_visible = false;
    klog_warn("VirtIO-GPU: cursorq failed, switching to software cursor");
    return false;
}

static bool cursor_hide(void) {
    return !g_cursor_visible || cursor_send(false, false);
}

static void cursor_drop(void) {
    cursor_hide();
    if (!g_dma_quarantined && !retire_surface(&g_cursor))
        __atomic_store_n(&g_cursor_available, false, __ATOMIC_RELEASE);
}

void virtio_gpu_cursor_release(void) {
    virtio_gpu_lock();
    cursor_drop();
    g_cursor_x = g_cursor_y = 0;
    g_hot_x = g_hot_y = 0;
    virtio_gpu_unlock();
}

static void cursor_replay(void) {
    if (g_cursor.ready && !g_disabled && !g_disconnected && !cursor_send(true, false))
        cursor_drop();
}

int virtio_gpu_cursor(bool update, const uint32_t *pixels, uint32_t hot_x, uint32_t hot_y,
                      bool move, int32_t x, int32_t y) {
    const uint32_t side = VIRTIO_GPU_CURSOR_SIZE;
    const size_t bytes = side * side * sizeof(*pixels);
    virtio_gpu_lock();
    if (!virtio_gpu_has_cursor()) goto out;
    if (move) {
        g_cursor_x = x;
        g_cursor_y = y;
    }
    if (update && !pixels) {
        cursor_drop();
    } else {
        if (update) {
            if (!g_cursor.ready) {
                g_cursor.width = g_cursor.height = side;
                g_cursor.dma = alloc_dma_zero(bytes, &g_cursor.phys);
                if (!g_cursor.dma || !map_surface_format(&g_cursor, virtio_gpu_alloc_resource_id(),
                                                        VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM)) goto fail;
            }
            memcpy(g_cursor.dma, pixels, bytes);
            /* Wait for the controlq transfer fence before publishing on the
             * independent cursorq, including when replacing a visible image. */
            if (!upload_frame(g_cursor.id, side, side)) goto fail;
            g_hot_x = hot_x;
            g_hot_y = hot_y;
        }
        if (g_cursor.ready && !g_disabled && !g_disconnected &&
            !cursor_send(true, !update && g_cursor_visible)) goto fail;
    }
    bool ok = virtio_gpu_has_cursor();
    virtio_gpu_unlock();
    return ok ? 0 : -6;
fail:
    cursor_drop();
    __atomic_store_n(&g_cursor_available, false, __ATOMIC_RELEASE);
out:
    virtio_gpu_unlock();
    return -6;
}

static void query_edid(virtio_gpu_output_t *next) {
    static const uint8_t header[] = {0, 255, 255, 255, 255, 255, 255, 0};
    if (!(g_transport.accepted_features & VIRTIO_GPU_F_EDID)) return;
    virtio_gpu_get_edid_t cmd = { .hdr.type = VIRTIO_GPU_CMD_GET_EDID, .scanout_id = next->scanout_id };
    virtio_gpu_resp_edid_t reply;
    if (!virtio_gpu_send_command(&cmd, sizeof(cmd), NULL, 0, &reply, sizeof(reply)) ||
        reply.size < 128 || reply.size % 128 || memcmp(reply.edid, header, sizeof(header))) return;

    /* Hosts may report a zero-padded buffer. Never publish padding or
     * accept an extension count that runs past the returned payload. */
    uint32_t length = (1U + reply.edid[126]) * 128;
    if (length > reply.size) return;
    for (uint32_t i = length; i < reply.size; ++i)
        if (reply.edid[i]) return;
    for (uint32_t block = 0; block < length; block += 128) {
        uint8_t sum = 0;
        for (unsigned i = 0; i < 128; ++i) sum += reply.edid[block + i];
        if (sum || (block && !reply.edid[block])) return;
    }
    memcpy(next->edid, reply.edid, length);
    next->edid_len = length;
}

/* The host advertises preferred sizes. Only KMS can change the stride of
 * a live framebuffer; a display event replays the committed mode instead. */
static bool query_output(virtio_gpu_output_t *next) {
    uint32_t count = VIRTIO_GPU_MAX_SCANOUTS;
    if (g_transport.device_length >= 12 &&
        virtio_pci_read_device(&g_transport, 8, &count, sizeof(count))) return false;
    count = MIN(count, VIRTIO_GPU_MAX_SCANOUTS);
    *next = (virtio_gpu_output_t){ .scanout_id = UINT32_MAX };
    if (!count) return true;
    virtio_gpu_ctrl_hdr_t cmd = { .type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO };
    virtio_gpu_resp_display_info_t info;
    if (!virtio_gpu_send_command(&cmd, sizeof(cmd), NULL, 0, &info, sizeof(info)) ||
        info.hdr.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO) return false;
    uint32_t output = g_output;
    if (output >= count || !info.pmodes[output].enabled) {
        for (output = 0; output < count && !info.pmodes[output].enabled; ++output) {}
    }
    if (output == count) return true;
    next->connected = true;
    next->scanout_id = output;
    virtio_gpu_rect_t r = info.pmodes[output].r;
    if (r.width >= 320 && r.width <= 3840 && r.height >= 200 && r.height <= 2160) {
        next->width = r.width;
        next->height = r.height;
    }
    query_edid(next);
    return !g_ctrl_failed;
}

/* Queue ownership serializes writers. Readers only take the geometry lock
 * and see the new route after the committed surface has been restored. */
static void select_output(const virtio_gpu_output_t *next) {
    if (next->connected) g_output = next->scanout_id;
    __atomic_store_n(&g_disconnected, !next->connected, __ATOMIC_RELEASE);
}

static void publish_output(virtio_gpu_output_t *next, bool reset) {
    bool rerouted = reset || next->connected != g_display.connected || next->scanout_id != g_display.scanout_id;
    if (!rerouted && next->width == g_display.width && next->height == g_display.height &&
        next->edid_len == g_display.edid_len && !memcmp(next->edid, g_display.edid, next->edid_len)) return;
    next->version = g_display.version + 1;
    next->epoch = g_display.epoch + rerouted;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_virtio_gpu_lock, &flags);
    g_display = *next;
    spinlock_release_irqrestore(&g_virtio_gpu_lock, flags);
}

bool virtio_gpu_get_output(virtio_gpu_output_t *out) {
    if (!out) return false;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_virtio_gpu_lock, &flags);
    bool active = virtio_gpu_is_active();
    *out = active ? g_display : (virtio_gpu_output_t){0};
    spinlock_release_irqrestore(&g_virtio_gpu_lock, flags);
    return active;
}

/* Queue ownership fixes the generation. A reset or reconnect loses host
 * contents, while producers may already have advanced beyond the last DMA
 * snapshot. Leave writes racing this copy dirty for the next worker pass. */
static bool replay_surface_locked(void) {
    if (!scanout_damage(&g_scanout, 0, 0, g_screen_width, g_screen_height)) return false;
    if (g_disabled || g_disconnected) return true;
    scanout_rect_t frame;
    uint64_t token;
    if (!scanout_begin_present(&g_scanout, &frame, &token)) return false;
    bool ok = upload_frame(g_scanout_id, frame.width, frame.height) &&
              bind_surface(g_scanout_id, frame.width, frame.height);
    if (!g_dma_quarantined)
        scanout_present_complete(&g_scanout, token, ok ? SCANOUT_PRESENT_OK : SCANOUT_PRESENT_ERROR);
    if (ok) __atomic_fetch_add(&g_present_count, 1, __ATOMIC_RELAXED);
    return ok;
}

static void check_display_locked(bool probe) {
    uint8_t status = mmio_read8(&g_transport.common->device_status);
    if (!(status & VIRTIO_STATUS_DRIVER_OK) ||
        (status & (VIRTIO_STATUS_FAILED | VIRTIO_STATUS_DEVICE_NEEDS_RESET))) {
        virtio_gpu_fail_queue();
        return;
    }
    uint32_t events = 0;
    if (g_transport.device_length >= 8 &&
        virtio_pci_read_device(&g_transport, 0, &events, sizeof(events))) return;
    /* Clear DISPLAY before querying so a second change remains pending. */
    if (events & 1U) mmio_write32(g_transport.device + 4, 1U);
    else if (!probe && !g_disconnected) return;
    uint32_t old = g_output;
    virtio_gpu_output_t next;
    if (!query_output(&next)) {
        virtio_gpu_fail_queue();
        return;
    }
    if (!(events & 1U) && next.connected == g_display.connected && next.scanout_id == g_display.scanout_id &&
        next.width == g_display.width && next.height == g_display.height) {
        publish_output(&next, false);
        return;
    }
    cursor_hide();
    select_output(&next);
    if (g_disabled || g_disconnected) {
        publish_output(&next, false);
        return;
    }
    if (!replay_surface_locked()) {
        virtio_gpu_fail_queue();
        return;
    }
    if (old != g_output) {
        virtio_gpu_set_scanout_t off = { .hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT, .scanout_id = old };
        surface_command(&off, sizeof(off), NULL);
    }
    cursor_replay();
    if (!g_ctrl_failed) publish_output(&next, false);
}

void virtio_gpu_probe_output(void) {
    virtio_gpu_lock();
    if (virtio_gpu_is_active()) check_display_locked(true);
    virtio_gpu_unlock();
}

/* Called only after reset acknowledgement and after the failing transaction
 * has unwound. No DRM handle, mapping, or presentation generation changes. */
static bool restart_2d_locked(void) {
    g_spare.id = 0;
    retire_spare();
    g_ctrl_failed = false;
    if (virtio_pci_negotiate(&g_transport, VIRTIO_F_INDIRECT_DESC | VIRTIO_GPU_F_EDID, 0) ||
        virtqueue_init(&g_ctrl_queue, g_ctrl_qsize, g_ctrl_queue.desc, g_ctrl_queue.desc_phys,
                       virtqueue_bytes(g_ctrl_qsize), g_ctrl_slots) ||
        virtio_pci_setup_queue(&g_transport, 0, &g_ctrl_queue, &g_ctrl_notify_addr)) return false;
    /* A lost MSI-X notification may have caused the timeout. Use timed polling. */
    if (virtio_pci_start(&g_transport)) return false;
    virtio_gpu_output_t next;
    if (!query_output(&next)) return false;
    select_output(&next);
    gpu_surface_t front = { .width = g_screen_width, .height = g_screen_height, .phys = g_fb_phys };
    if (!map_surface(&front, g_scanout_id) || !replay_surface_locked()) return false;
    publish_output(&next, true);
    return true;
}

static void virtio_gpu_unlock(void) {
    if (g_ctrl_failed && virtio_gpu_is_active()) {
        if (!g_dma_quarantined) cursor_reset_locked();
        /* A reset destroys Virgl contexts, so never silently replay their IDs. */
        /* Only a subsequent normal presentation replenishes this budget. */
        while (!g_dma_quarantined && g_recovery_attempts < 2 &&
               g_deferred_present && interrupts_enabled()) {
            ++g_recovery_attempts;
            if (restart_2d_locked()) break;
            virtio_gpu_fail_queue();
        }
        if (g_ctrl_failed) {
            /* Close admission first. Deferred copies never need queue ownership,
             * so the retiring consumer can let an entire DIRTYFB finish before
             * freezing the fallback image, without blocking console writers. */
            uint64_t flags;
            spinlock_acquire_irqsave(&g_virtio_gpu_lock, &flags);
            g_retiring = true;
            spinlock_release_irqrestore(&g_virtio_gpu_lock, flags);
            if (g_deferred_present && interrupts_enabled()) {
                while (__atomic_load_n(&g_producers, __ATOMIC_ACQUIRE)) thread_sleep(1);
            }
            const uint32_t *image = scanout_freeze(&g_scanout);
            if (!g_disabled && g_fallback && image)
                g_fallback(image, g_screen_width, 0, 0, g_screen_width, g_screen_height);
            __atomic_store_n(&g_virtio_gpu_active, false, __ATOMIC_RELEASE);
            if (g_deferred_present) wait_queue_wake_one(&g_present_wq);
        }
    }
    __atomic_clear(&g_queue_owned, __ATOMIC_RELEASE);
}

static void restore_surface(void) {
    if (!g_ctrl_failed && !g_disconnected && !bind_surface(g_scanout_id, g_screen_width, g_screen_height))
        virtio_gpu_fail_queue();
}

/* A DPMS detach keeps the current surface and damage token valid. Only
 * tearing down the CRTC invalidates the generation. */
int virtio_gpu_disable(uint64_t preserve_generation) {
    virtio_gpu_lock();
    if (!virtio_gpu_is_active() || (preserve_generation &&
        preserve_generation != scanout_generation(&g_scanout))) {
        virtio_gpu_unlock();
        return -5;
    }
    cursor_hide();
    bool ok = g_disabled || g_disconnected || bind_surface(0, 0, 0);
    if (ok) {
        __atomic_store_n(&g_disabled, true, __ATOMIC_RELEASE);
        if (!preserve_generation) {
            scanout_invalidate(&g_scanout);
            cursor_drop();
            g_cursor_x = g_cursor_y = 0;
        }
    } else {
        restore_surface();
        cursor_replay();
    }
    virtio_gpu_unlock();
    return ok ? 0 : -5;
}

void virtio_gpu_resume_console(void) {
    /* The desktop mode can be smaller or larger than the boot console.
     * Replace it with a complete console snapshot before retiring the spare.
     * If allocation fails, keep the current dimensions and replay damage. */
    uint64_t generation;
    virtio_gpu_rect_t view = {0, 0, fb_get_width(), fb_get_height()};
    const uint32_t *pixels = fb_get_backbuffer_ptr();
    if (pixels && virtio_gpu_present(pixels, fb_get_pitch() / 4, fb_get_pitch() * view.height,
                                     view, 0, 0, NULL, 0, &generation))
        klog_warn("VirtIO-GPU: retaining current surface for console");
    virtio_gpu_lock();
    if (g_disabled && virtio_gpu_is_active()) {
        restore_surface();
        __atomic_store_n(&g_disabled, false, __ATOMIC_RELEASE);
        wait_queue_wake_one(&g_present_wq);
    }
    retire_spare();
    virtio_gpu_unlock();
}

static bool valid_view(const uint32_t *src, size_t pitch, size_t bytes, virtio_gpu_rect_t view) {
    uint32_t w = view.width, h = view.height;
    if (!src || !w || !h || w > 3840 || h > 2160 || pitch < (size_t)view.x + w ||
        pitch > UINT32_MAX / 4 || view.y > UINT32_MAX - h) return false;
    size_t end = (view.y + h - 1) * pitch + view.x + w;
    return end <= bytes / 4 && (uintptr_t)src <= UINT64_MAX - end * 4;
}

/* The box addresses the host texture; offset and stride address its BO backing.
 * Keep queue ownership through the fenced read and the scanout snapshot. */
static bool readback_locked(uint32_t ctx_id, uint32_t resource, size_t pitch, virtio_gpu_rect_t box) {
    if (!ctx_id || !resource || !virtio_gpu_has_virgl()) return false;
    virtio_gpu_transfer_host_3d_t read = {
        .hdr = { .type = VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D, .ctx_id = ctx_id },
        .resource_id = resource, .stride = pitch * 4, .offset = (box.y * pitch + box.x) * 4,
        .box = {box.x, box.y, 0, box.width, box.height, 1}
    };
    return surface_command(&read, sizeof(read), NULL);
}

int virtio_gpu_present_damage(const uint32_t *src, size_t pitch, size_t bo_bytes,
                              virtio_gpu_rect_t view, virtio_gpu_rect_t damage,
                              uint32_t ctx_id, uint32_t host_resource, uint64_t generation) {
    if (!generation || !valid_view(src, pitch, bo_bytes, view) || !damage.width || !damage.height ||
        damage.x >= view.width || damage.width > view.width - damage.x ||
        damage.y >= view.height || damage.height > view.height - damage.y) return -22;

    virtio_gpu_lock();
    int ret = -5;
    if (!virtio_gpu_has_virgl() || g_disabled || generation != scanout_generation(&g_scanout) ||
        view.width != g_screen_width || view.height != g_screen_height) goto out;
    check_display_locked(false);
    if (g_ctrl_failed) goto out;
    virtio_gpu_rect_t box = {view.x + damage.x, view.y + damage.y, damage.width, damage.height};
    if (!readback_locked(ctx_id, host_resource, pitch, box)) goto out;

    /* Update the persistent replay image, then consume its damage here rather
     * than returning before the worker has confirmed transfer and flush. */
    if (scanout_blit_generation(&g_scanout, src + view.y * pitch + view.x, pitch,
                                damage.x, damage.y, damage.width, damage.height, generation) &&
        (g_disconnected || virtio_gpu_present_pending())) ret = 0;
out:
    virtio_gpu_unlock();
    return ret;
}

int virtio_gpu_present(const uint32_t *src, size_t pitch, size_t bo_bytes, virtio_gpu_rect_t view,
                       uint32_t ctx_id, uint32_t host_resource, const virtio_gpu_output_t *output,
                       uint64_t expected_generation, uint64_t *generation) {
    if (!generation || !valid_view(src, pitch, bo_bytes, view)) return -22;
    uint32_t w = view.width, h = view.height;
    size_t offset = view.y * pitch + view.x;
    virtio_gpu_lock();
    int ret = -5;
    /* KMS also uses a generation-checked full upload to resume DPMS. */
    if (!virtio_gpu_is_active() || (expected_generation &&
        expected_generation != scanout_generation(&g_scanout))) goto out;
    check_display_locked(false);
    if (g_ctrl_failed || (output && g_disconnected)) goto out;
    /* A display event may have overtaken KMS validation. Flips depend only
     * on the route; modesets also depend on the enumerated timings. The
     * console can stage a replacement even with no monitor attached. */
    if (output && (output->epoch != g_display.epoch ||
                   (!expected_generation && output->version != g_display.version))) {
        ret = -11;
        goto out;
    }
    if (host_resource && !readback_locked(ctx_id, host_resource, pitch, view)) goto out;
    ret = prepare_spare(w, h);
    if (ret) goto out;
    gpu_surface_t next = g_spare;
    for (size_t y = 0; y < h; y++) memcpy(next.dma + y * w, src + offset + y * pitch, w * 4);
    scanout_t prepared;
    ret = -5;
    if (scanout_init(&prepared, next.staging, next.dma, w, h)) goto out;
    if (!upload_frame(next.id, w, h)) {
        /* Only an explicit fenced INVALID_RESOURCE_ID permits remapping
         * the same snapshot without first retiring its old host resource. */
        g_spare.ready = false;
        if (!g_resource_missing) goto out;
        g_spare.id = 0;
        if (!map_surface(&g_spare, virtio_gpu_alloc_resource_id())) goto out;
        next = g_spare;
        if (!upload_frame(next.id, w, h)) {
            g_spare.ready = false;
            goto out;
        }
    }
    if (!g_disconnected && !bind_surface(next.id, w, h)) {
        g_spare.ready = false;
        if (!g_disabled) restore_surface();
        else if (!g_ctrl_failed && !bind_surface(0, 0, 0)) virtio_gpu_fail_queue();
        goto out;
    }
    g_spare = (gpu_surface_t){ g_scanout_id, g_screen_width, g_screen_height,
                               g_fb_phys, g_fb_virt, g_staging, true };
    uint64_t flags;
    spinlock_acquire_irqsave(&g_virtio_gpu_lock, &flags);
    g_scanout_id = next.id;
    g_screen_width = w;
    g_screen_height = h;
    g_screen_pitch = w * 4;
    g_fb_size = (size_t)g_screen_pitch * h;
    g_fb_num_pages = DIV_ROUND_UP(g_fb_size, PAGE_SIZE);
    g_fb_phys = next.phys;
    g_fb_virt = next.dma;
    g_staging = next.staging;
    *generation = scanout_replace(&g_scanout, &prepared);
    spinlock_release_irqrestore(&g_virtio_gpu_lock, flags);
    bool replay_cursor = g_disabled || !expected_generation;
    __atomic_store_n(&g_disabled, false, __ATOMIC_RELEASE);
    if (replay_cursor) cursor_replay();
    g_recovery_attempts = 0;
    __atomic_fetch_add(&g_present_count, 1, __ATOMIC_RELAXED);
    ret = 0;
out:
    virtio_gpu_unlock();
    return ret;
}

void virtio_gpu_get_resolution(uint32_t *w, uint32_t *h) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_virtio_gpu_lock, &flags);
    if (w) *w = g_screen_width;
    if (h) *h = g_screen_height;
    spinlock_release_irqrestore(&g_virtio_gpu_lock, flags);
}

uint32_t virtio_gpu_get_pitch(void) {
    uint32_t w;
    virtio_gpu_get_resolution(&w, NULL);
    return w * 4;
}

bool virtio_gpu_has_virgl(void) {
    return virtio_gpu_is_active() && __atomic_load_n(&g_has_virgl_3d, __ATOMIC_ACQUIRE);
}

uint32_t virtio_gpu_get_supported_capsets(void) {
    if (!virtio_gpu_has_virgl()) return 0;
    uint32_t mask = 0;
    if (g_capset_virgl.valid)
        mask |= (1 << VIRTIO_GPU_CAPSET_VIRGL);
    if (g_capset_virgl2.valid)
        mask |= (1 << VIRTIO_GPU_CAPSET_VIRGL2);
    return mask;
}

int virtio_gpu_get_caps(uint32_t cap_set_id, uint32_t cap_set_ver, void *out_caps, size_t max_size) {
    if (!virtio_gpu_has_virgl() || !out_caps || max_size == 0)
        return -1;

    virtio_gpu_capset_cache_t *cached = NULL;
    if (cap_set_id == VIRTIO_GPU_CAPSET_VIRGL && g_capset_virgl.valid) {
        cached = &g_capset_virgl;
    } else if (cap_set_id == VIRTIO_GPU_CAPSET_VIRGL2 && g_capset_virgl2.valid) {
        cached = &g_capset_virgl2;
    }

    /* Mesa requests version zero for Virgl. Only return probed capsets. */
    if (!cached || (cap_set_ver && cap_set_ver != cached->version))
        return -1;

    size_t copy_size = (max_size < cached->size) ? max_size : cached->size;
    memcpy(out_caps, cached->data, copy_size);
    return (int)copy_size;
}

uint32_t virtio_gpu_alloc_resource_id(void) {
    return __atomic_fetch_add(&g_next_resource_id, 1, __ATOMIC_RELAXED);
}

uint64_t virtio_gpu_alloc_fence_id(void) {
    return __atomic_fetch_add(&g_next_fence_id, 1, __ATOMIC_RELAXED);
}

static void virtio_gpu_init_capsets(uint32_t num_capsets) {
    memset(&g_capset_virgl, 0, sizeof(g_capset_virgl));
    memset(&g_capset_virgl2, 0, sizeof(g_capset_virgl2));

    for (uint32_t idx = 0; idx < num_capsets; idx++) {
        virtio_gpu_get_capset_info_t info_cmd;
        memset(&info_cmd, 0, sizeof(info_cmd));
        info_cmd.hdr.type = VIRTIO_GPU_CMD_GET_CAPSET_INFO;
        info_cmd.capset_index = idx;

        virtio_gpu_resp_capset_info_t info_resp;
        memset(&info_resp, 0, sizeof(info_resp));

        virtio_gpu_lock();
        bool ok = virtio_gpu_send_command(&info_cmd, sizeof(info_cmd), NULL, 0, &info_resp, sizeof(info_resp));
        virtio_gpu_unlock();

        if (!ok || info_resp.hdr.type != VIRTIO_GPU_RESP_OK_CAPSET_INFO)
            continue;

        uint32_t cid = info_resp.capset_id;
        uint32_t cver = info_resp.capset_max_version;
        uint32_t csz = info_resp.capset_max_size;

        klog_info("VirtIO-GPU: Capset index %u -> id=%u, max_ver=%u, max_size=%u",
                  idx, cid, cver, csz);

        if (cid == VIRTIO_GPU_CAPSET_VIRGL || cid == VIRTIO_GPU_CAPSET_VIRGL2) {
            if (!csz || csz > sizeof(g_capset_virgl.data)) continue;
            virtio_gpu_get_capset_t get_cmd;
            memset(&get_cmd, 0, sizeof(get_cmd));
            get_cmd.hdr.type = VIRTIO_GPU_CMD_GET_CAPSET;
            get_cmd.capset_id = cid;
            get_cmd.capset_version = cver;

            size_t req_resp_size = sizeof(virtio_gpu_ctrl_hdr_t) + csz;

            uint8_t *resp_buf = (uint8_t *)kmalloc(req_resp_size);
            if (!resp_buf)
                continue;

            memset(resp_buf, 0, req_resp_size);
            virtio_gpu_lock();
            bool get_ok = virtio_gpu_send_command(&get_cmd, sizeof(get_cmd), NULL, 0, resp_buf, req_resp_size);
            virtio_gpu_unlock();

            if (get_ok) {
                virtio_gpu_ctrl_hdr_t *rh = (virtio_gpu_ctrl_hdr_t *)resp_buf;
                if (rh->type == VIRTIO_GPU_RESP_OK_CAPSET) {
                    virtio_gpu_capset_cache_t *cache = (cid == VIRTIO_GPU_CAPSET_VIRGL) ? &g_capset_virgl : &g_capset_virgl2;
                    cache->id = cid;
                    cache->version = cver;
                    cache->size = csz;
                    memcpy(cache->data, resp_buf + sizeof(virtio_gpu_ctrl_hdr_t), cache->size);
                    cache->valid = true;
                    klog_info("VirtIO-GPU: Successfully cached Capset ID %u (%u bytes)", cid, (uint32_t)cache->size);
                }
            }
            kfree(resp_buf);
        }
    }
}

bool virtio_gpu_has_context_init(void) {
    return virtio_gpu_has_virgl() && g_context_init;
}

static int virgl_command(void *cmd, size_t size) {
    if (!((virtio_gpu_ctrl_hdr_t *)cmd)->ctx_id) return -22;
    virtio_gpu_lock();
    bool ok = virtio_gpu_has_virgl() && surface_command(cmd, size, NULL);
    virtio_gpu_unlock();
    return ok ? 0 : -5;
}

int virtio_gpu_create_context(uint32_t ctx_id, uint32_t capset) {
    if (capset && (!virtio_gpu_has_context_init() || capset >= 32 ||
                   !(virtio_gpu_get_supported_capsets() & (1U << capset)))) return -22;
    virtio_gpu_ctx_create_t cmd = {
        .hdr = { .type = VIRTIO_GPU_CMD_CTX_CREATE, .ctx_id = ctx_id },
        .context_init = capset, .debug_name = "SzpontOS", .nlen = sizeof("SzpontOS") - 1
    };
    return virgl_command(&cmd, sizeof(cmd));
}

int virtio_gpu_destroy_context(uint32_t ctx_id) {
    virtio_gpu_ctx_destroy_t cmd = { .hdr = { .type = VIRTIO_GPU_CMD_CTX_DESTROY, .ctx_id = ctx_id } };
    return virgl_command(&cmd, sizeof(cmd));
}

int virtio_gpu_context_resource(uint32_t ctx_id, uint32_t res_id, bool attach) {
    virtio_gpu_ctx_resource_t cmd = {
        .hdr = { .type = attach ? VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE : VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE,
                 .ctx_id = ctx_id }, .resource_id = res_id
    };
    return virgl_command(&cmd, sizeof(cmd));
}

int virtio_gpu_create_3d_resource(uint32_t ctx_id, uint32_t res_id, uint32_t target, uint32_t format,
                                  uint32_t bind, uint32_t width, uint32_t height,
                                  uint32_t depth, uint32_t array_size, uint32_t last_level,
                                  uint32_t nr_samples, uint32_t flags, uintptr_t phys_addr, size_t size) {
    if (!ctx_id || !phys_addr || !size || size > UINT32_MAX) return -22;

    virtio_gpu_resource_create_3d_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_3D;
    cmd.hdr.ctx_id = ctx_id;
    cmd.resource_id = res_id;
    cmd.target = target;
    cmd.format = format;
    cmd.bind = bind;
    cmd.width = width;
    cmd.height = height;
    cmd.depth = depth ? depth : 1;
    cmd.array_size = array_size ? array_size : 1;
    cmd.last_level = last_level;
    cmd.nr_samples = nr_samples;
    cmd.flags = flags;

    virtio_gpu_lock();
    if (!virtio_gpu_has_virgl() || !surface_command(&cmd, sizeof(cmd), NULL)) {
        virtio_gpu_unlock();
        klog_warn("VirtIO-GPU: Failed to create 3D resource %u", res_id);
        return -5;
    }

    if (phys_addr && size > 0) {
        virtio_gpu_resource_attach_backing_t attach;
        memset(&attach, 0, sizeof(attach));
        attach.hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
        attach.resource_id = res_id;
        attach.nr_entries = 1;

        virtio_gpu_mem_entry_t mem;
        memset(&mem, 0, sizeof(mem));
        mem.addr = phys_addr;
        mem.length = (uint32_t)size;

        if (!surface_command(&attach, sizeof(attach), &mem)) {
            bool released = unref_locked(res_id);
            virtio_gpu_unlock();
            klog_warn("VirtIO-GPU: Failed to attach backing memory to 3D resource %u", res_id);
            return released ? -5 : -16;
        }

        virtio_gpu_ctx_resource_t ctx_res;
        memset(&ctx_res, 0, sizeof(ctx_res));
        ctx_res.hdr.type = VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE;
        ctx_res.hdr.ctx_id = ctx_id;
        ctx_res.resource_id = res_id;
        if (!surface_command(&ctx_res, sizeof(ctx_res), NULL)) {
            bool released = unref_locked(res_id);
            virtio_gpu_unlock();
            return released ? -5 : -16;
        }
    }

    virtio_gpu_unlock();
    return 0;
}

int virtio_gpu_submit_3d(uint32_t ctx_id, const void *cmd_buf, size_t size, uint64_t fence_id) {
    if (!ctx_id || !cmd_buf || !size || size > VGPU_PAYLOAD_SIZE || !fence_id) return -22;

    virtio_gpu_cmd_submit_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.hdr.type = VIRTIO_GPU_CMD_SUBMIT_3D;
    cmd.hdr.ctx_id = ctx_id;
    cmd.hdr.flags = VIRTIO_GPU_FLAG_FENCE;
    cmd.hdr.fence_id = fence_id;
    cmd.size = (uint32_t)size;

    virtio_gpu_ctrl_hdr_t resp;
    virtio_gpu_lock();
    /* Only the matching fenced OK response retires a Virgl batch. A reset
     * may restore 2D, but can never complete a lost 3D submission. */
    bool ok = virtio_gpu_has_virgl() &&
              virtio_gpu_send_command(&cmd, sizeof(cmd), cmd_buf, size, &resp, sizeof(resp)) &&
              virtio_gpu_fenced_response(&resp, &cmd.hdr);
    virtio_gpu_unlock();

    return ok ? 0 : -5;
}

int virtio_gpu_transfer_to_host_3d(uint32_t ctx_id, uint32_t res_id, uint64_t offset,
                                   uint32_t level, uint32_t stride, uint32_t layer_stride,
                                   const virtio_gpu_box_t *box) {
    if (!box) return -22;

    virtio_gpu_transfer_host_3d_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D;
    cmd.hdr.ctx_id = ctx_id;
    cmd.resource_id = res_id;
    cmd.offset = offset;
    cmd.level = level;
    cmd.stride = stride;
    cmd.layer_stride = layer_stride;
    memcpy(&cmd.box, box, sizeof(virtio_gpu_box_t));

    return virgl_command(&cmd, sizeof(cmd));
}

int virtio_gpu_transfer_from_host_3d(uint32_t ctx_id, uint32_t res_id, uint64_t offset,
                                     uint32_t level, uint32_t stride, uint32_t layer_stride,
                                     const virtio_gpu_box_t *box) {
    if (!box) return -22;

    virtio_gpu_transfer_host_3d_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.hdr.type = VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D;
    cmd.hdr.ctx_id = ctx_id;
    cmd.resource_id = res_id;
    cmd.offset = offset;
    cmd.level = level;
    cmd.stride = stride;
    cmd.layer_stride = layer_stride;
    memcpy(&cmd.box, box, sizeof(virtio_gpu_box_t));

    return virgl_command(&cmd, sizeof(cmd));
}

bool virtio_gpu_init(pci_device_t *pci_dev) {
    if (!pci_dev || g_transport.pci || g_dma_quarantined)
        return false;

    /* Verify device IDs */
    if (pci_dev->vendor_id != VIRTIO_GPU_VENDOR_ID ||
        (pci_dev->device_id != VIRTIO_GPU_DEVICE_ID_MODERN && pci_dev->device_id != VIRTIO_GPU_DEVICE_ID_LEGACY)) {
        return false;
    }

    klog_info("VirtIO-GPU: Probing PCI device %02x:%02x.%d [0x%04x:0x%04x]...",
              pci_dev->bus, pci_dev->slot, pci_dev->func, pci_dev->vendor_id, pci_dev->device_id);

    if (virtio_pci_open(&g_transport, pci_dev)) {
        klog_warn("VirtIO-GPU: Invalid or missing modern VirtIO PCI capabilities, using boot framebuffer");
        return false;
    }
    klog_info("VirtIO-GPU: Shared modern PCI transport initialized");

    uint64_t features;
    uintptr_t ring_phys = 0;
    size_t ring_size = 0;
    if (!virtio_gpu_reset()) goto fail;
    if (!virtio_gpu_negotiate(&features)) goto fail;

    /* 4. Setup Control Queue (Queue 0) */
    int queue_size = virtio_pci_queue_size(&g_transport, 0);
    if (queue_size < 4) {
        klog_warn("VirtIO-GPU: Unsupported control queue size %d", queue_size);
        goto fail;
    }
    g_ctrl_qsize = queue_size;

    /* Allocate Virtqueue DMA buffers */
    ring_size = virtqueue_bytes(g_ctrl_qsize);

    void *ring_virt = alloc_dma_zero(ring_size, &ring_phys);
    if (!ring_virt) {
        klog_warn("VirtIO-GPU: Failed to allocate virtqueue ring memory, falling back to Framebuffer");
        goto fail;
    }

    g_ctrl_slots = kzalloc(g_ctrl_qsize * sizeof(*g_ctrl_slots));
    if (!g_ctrl_slots || virtqueue_init(&g_ctrl_queue, g_ctrl_qsize, ring_virt, ring_phys, ring_size, g_ctrl_slots))
        goto fail;
    g_ctrl_failed = false;
    g_recovery_attempts = 0;
    wait_queue_init(&g_completion_wq);
    wait_queue_init(&g_present_wq);
    klog_info("VirtIO-GPU: Shared split queue initialized (%u descriptors)", g_ctrl_qsize);

    if (virtio_pci_setup_queue(&g_transport, 0, &g_ctrl_queue, &g_ctrl_notify_addr)) goto fail;
    if (features & VIRTIO_F_INDIRECT_DESC) {
        g_indirect_desc = alloc_dma_zero(PAGE_SIZE, &g_indirect_phys);
        if (!g_indirect_desc) goto fail;
    }

    /* Allocate command and response DMA scratch buffers */
    g_cmd_buf = (uint8_t *)alloc_dma_zero(VGPU_CONTROL_SIZE, &g_cmd_buf_phys);
    g_resp_buf = (uint8_t *)alloc_dma_zero(VGPU_CONTROL_SIZE, &g_resp_buf_phys);

    if (!g_cmd_buf || !g_resp_buf || dma_sg_alloc_zero(&g_extra_buf, VGPU_PAYLOAD_SIZE, true)) {
        klog_warn("VirtIO-GPU: Failed to allocate command DMA buffers, falling back to Framebuffer");
        goto fail;
    }

    setup_cursor_queue();
    int irq_vector = virtio_pci_enable_msix(&g_transport, 0, virtio_gpu_interrupt, &g_transport);
    __atomic_store_n(&g_irq_vector, irq_vector, __ATOMIC_RELAXED);
    if (irq_vector >= 0) {
        __atomic_store_n(&g_ctrl_queue.avail->flags, 0, __ATOMIC_RELEASE);
        klog_info("VirtIO-GPU: Control queue MSI-X vector 0x%x (polling completion)", irq_vector);
    } else {
        if (!g_transport.negotiated) goto fail;
        klog_info("VirtIO-GPU: MSI-X unavailable (%d), polling completion", irq_vector);
    }

    /* 5. Set DRIVER_OK status */
    if (virtio_pci_start(&g_transport)) goto fail;

    virtio_gpu_output_t preferred;
    if (!query_output(&preferred)) goto fail;
    select_output(&preferred);
    klog_info("VirtIO-GPU: Display query: host %ux%u (scanout=%u), bootloader %lux%lu",
              preferred.width, preferred.height, g_output,
              fb_get_width(), fb_get_height());

    /* GET_DISPLAY_INFO describes the preferred size, not a fixed panel. */
    if (preferred.width) {
        g_screen_width = preferred.width;
        g_screen_height = preferred.height;
    } else if (framebuffer_is_available() && fb_get_width() >= 320 && fb_get_height() >= 200 &&
               fb_get_width() <= 3840 && fb_get_height() <= 2160) {
        g_screen_width = fb_get_width();
        g_screen_height = fb_get_height();
    }
    g_screen_pitch = g_screen_width * 4;
    g_fb_size = (size_t)g_screen_pitch * g_screen_height;
    g_fb_num_pages = (g_fb_size + PAGE_SIZE - 1) / PAGE_SIZE;

    /* Allocate Contiguous Scanout Framebuffer */
    g_fb_virt = (uint32_t *)alloc_dma_zero(g_fb_size, &g_fb_phys);
    if (!g_fb_virt) {
        klog_warn("VirtIO-GPU: Failed to allocate scanout framebuffer memory (%lu bytes), falling back to Framebuffer", g_fb_size);
        goto fail;
    }

    /* 6. Create 2D Resource (resource_id = 1, B8G8R8X8_UNORM) */
    virtio_gpu_resource_create_2d_t create_cmd;
    memset(&create_cmd, 0, sizeof(create_cmd));
    create_cmd.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
    create_cmd.resource_id = 1;
    create_cmd.format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
    create_cmd.width = g_screen_width;
    create_cmd.height = g_screen_height;

    if (!surface_command(&create_cmd, sizeof(create_cmd), NULL)) {
        klog_warn("VirtIO-GPU: Failed to create 2D resource, falling back to Framebuffer");
        goto fail;
    }

    /* 7. Attach Backing Memory */
    virtio_gpu_resource_attach_backing_t attach_cmd;
    memset(&attach_cmd, 0, sizeof(attach_cmd));
    attach_cmd.hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
    attach_cmd.resource_id = 1;
    /* Describe the image as pages, as required by a future noncontiguous
     * scanout allocation. The entry list itself now crosses SG DMA pages.
     * Very small queues can still attach this contiguous image with one entry. */
    size_t entry_count = g_fb_num_pages;
    size_t entry_bytes = entry_count * sizeof(virtio_gpu_mem_entry_t);
    if (entry_bytes > VGPU_PAYLOAD_SIZE || DIV_ROUND_UP(entry_bytes, PAGE_SIZE) + 2 > g_ctrl_qsize)
        entry_count = 1;
    entry_bytes = entry_count * sizeof(virtio_gpu_mem_entry_t);
    virtio_gpu_mem_entry_t *entries = kzalloc(entry_bytes);
    if (!entries) goto fail;
    for (size_t i = 0; i < entry_count; ++i) {
        entries[i].addr = g_fb_phys + i * PAGE_SIZE;
        entries[i].length = entry_count == 1 ? g_fb_size : MIN(PAGE_SIZE, g_fb_size - i * PAGE_SIZE);
    }
    attach_cmd.nr_entries = entry_count;
    virtio_gpu_ctrl_hdr_t resp;
    attach_cmd.hdr.flags = VIRTIO_GPU_FLAG_FENCE;
    attach_cmd.hdr.fence_id = virtio_gpu_alloc_fence_id();
    bool attached = virtio_gpu_send_command(&attach_cmd, sizeof(attach_cmd), entries, entry_bytes, &resp, sizeof(resp));
    kfree(entries);
    if (!attached) {
        klog_warn("VirtIO-GPU: Failed to attach backing memory, falling back to Framebuffer");
        goto fail;
    }
    klog_info("VirtIO-GPU: SG DMA payload attached (%lu image entries, %lu payload pages)",
              entry_count, DIV_ROUND_UP(entry_bytes, PAGE_SIZE));
    klog_info("VirtIO-GPU: Payload descriptors: %s", g_indirect_desc ? "indirect" : "direct");

    /* Copy existing console backbuffer if available to preserve bootsplash/logs */
    if (framebuffer_is_available() && fb_get_backbuffer_ptr()) {
        const uint32_t *bb = fb_get_backbuffer_ptr();
        size_t fb_w = fb_get_width();
        size_t fb_h = fb_get_height();
        size_t copy_w = (fb_w < g_screen_width) ? fb_w : g_screen_width;
        size_t copy_h = (fb_h < g_screen_height) ? fb_h : g_screen_height;
        for (size_t y = 0; y < copy_h; y++) {
            memcpy(&g_fb_virt[y * g_screen_width], &bb[y * (fb_get_pitch() / 4)], copy_w * sizeof(uint32_t));
        }
    } else {
        for (size_t i = 0; i < (g_screen_width * g_screen_height); i++) {
            g_fb_virt[i] = FB_COLOR_BG;
        }
    }

    if (features & VIRTIO_GPU_F_VIRGL) {
        uint32_t num_capsets = 0;
        if (virtio_pci_read_device(&g_transport, 12, &num_capsets, sizeof(num_capsets))) goto fail;
        klog_info("VirtIO-GPU: Probing %u capsets...", num_capsets);
        virtio_gpu_init_capsets(MIN(num_capsets, 64U));
        if (!g_ctrl_failed && (g_capset_virgl.valid || g_capset_virgl2.valid)) {
            g_context_init = (features & VIRTIO_GPU_F_CONTEXT_INIT) != 0;
            g_has_virgl_3d = true;
        } else {
            klog_warn("VirtIO-GPU: Virgl probe failed, using 2D scanout");
        }
    }

    g_staging = alloc_staging(g_fb_size);
    if (!g_staging || scanout_init(&g_scanout, g_staging, g_fb_virt, g_screen_width, g_screen_height) ||
        !upload_frame(g_scanout_id, g_screen_width, g_screen_height) ||
        (!g_disconnected && !bind_surface(g_scanout_id, g_screen_width, g_screen_height))) goto fail;
    if (framebuffer_is_available()) g_fallback = fb_blit_from_buffer;
    g_vgpu_pci = pci_dev;
    publish_output(&preferred, true);
    __atomic_store_n(&g_virtio_gpu_active, true, __ATOMIC_RELEASE);
    klog_info("VirtIO-GPU: Hardware %s driver successfully initialized! (%ux%u, %u bpp, Scanout %u)",
              g_has_virgl_3d ? "3D (Virgl)" : "2D", g_screen_width, g_screen_height, 32, g_output);

    return true;

fail:
    __atomic_store_n(&g_irq_vector, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_virtio_gpu_active, false, __ATOMIC_RELEASE);
    g_has_virgl_3d = false;
    g_vgpu_pci = NULL;
    if (virtio_pci_close(&g_transport)) {
        cursor_reset_locked();
        if (g_fb_virt) pmm_free_pages(g_fb_phys, g_fb_num_pages);
        dma_sg_free(&g_extra_buf);
        if (g_indirect_desc) pmm_free_page(g_indirect_phys);
        if (g_resp_buf) pmm_free_pages(g_resp_buf_phys, VGPU_CONTROL_SIZE / PAGE_SIZE);
        if (g_cmd_buf) pmm_free_pages(g_cmd_buf_phys, VGPU_CONTROL_SIZE / PAGE_SIZE);
        if (ring_phys) pmm_free_pages(ring_phys, DIV_ROUND_UP(ring_size, PAGE_SIZE));
    } else g_dma_quarantined = true;
    /* CPU-only metadata is never a DMA target. */
    kfree(g_ctrl_slots);
    if (g_staging) pmm_free_pages(VIRT_TO_PHYS(g_staging), g_fb_num_pages);
    g_staging = NULL;
    g_ctrl_slots = NULL;
    g_fb_virt = NULL;
    g_cmd_buf = g_resp_buf = NULL;
    g_indirect_desc = NULL;
    g_ctrl_notify_addr = NULL;
    return false;
}

pci_device_t *virtio_gpu_get_pci_dev(void) {
    return g_vgpu_pci;
}
