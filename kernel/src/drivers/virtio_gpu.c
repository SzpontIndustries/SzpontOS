/*
 * SzpontOS - VirtIO GPU / VirtIO-VGA 2D Driver (virtio_gpu.c)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/virtio_gpu.h>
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
static spinlock_t g_virtio_gpu_lock = SPINLOCK_INIT;

/* The polling transaction must not be preempted by a console writer on the
 * same CPU. The scheduler can switch kernel threads from its timer interrupt;
 * a plain spinlock would then strand its owner while the next thread spins.
 * This is still the synchronous path, not the future sleepable GPU submit. */
static uint64_t virtio_gpu_lock(void) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_virtio_gpu_lock, &flags);
    return flags;
}

static void virtio_gpu_unlock(uint64_t flags) {
    spinlock_release_irqrestore(&g_virtio_gpu_lock, flags);
}

static pci_device_t *g_vgpu_pci = NULL;
static virtio_pci_t g_transport;

static uint16_t g_ctrl_qsize = 0;
static virtqueue_t g_ctrl_queue;
static virtqueue_slot_t *g_ctrl_slots = NULL;
static bool g_ctrl_failed = false;
static bool g_dma_quarantined = false;
static uint32_t g_recovery_attempts;
static volatile uint16_t *g_ctrl_notify_addr = NULL;
static int g_irq_vector = -1;
static uint64_t g_irq_count;
static wait_queue_t g_completion_wq, g_present_wq;
static thread_t *g_present_thread;
static bool g_deferred_present;
static scanout_t g_scanout;
static uint32_t *g_staging;
static uint64_t g_wait_sleeps, g_present_count;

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

/* The GPU is probed before the scheduler starts. Reset must finish before
 * features are selected or pages from an abandoned queue can be freed. */
static bool virtio_gpu_reset(void) {
    __atomic_store_n(&g_irq_vector, -1, __ATOMIC_RELAXED);
    if (virtio_pci_reset(&g_transport)) return true;
    klog_warn("VirtIO-GPU: Device reset timed out");
    return false;
}

static bool virtio_gpu_negotiate(uint64_t *accepted) {
    uint64_t supported = VIRTIO_F_INDIRECT_DESC;
    if (g_transport.device_length >= 16) supported |= VIRTIO_GPU_F_VIRGL;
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
    if (g_recovery_attempts < 2) {
        ++g_recovery_attempts;
        klog_warn("VirtIO-GPU: presentation queue fault, attempting bounded recovery (%u/2)", g_recovery_attempts);
    }
    g_ctrl_failed = true;
    g_has_virgl_3d = false;
    virtqueue_break(&g_ctrl_queue);
    virtio_gpu_reset();
    /* The queue's descriptors and backing remain quarantined. Keep the last
     * valid image available to the software path, but never submit to a queue
     * whose ownership was not re-established. */
    if (g_fb_virt && g_fb_size)
        fb_blit_from_buffer(g_fb_virt, g_screen_width, 0, 0, g_screen_width, g_screen_height);
    __atomic_store_n(&g_virtio_gpu_active, false, __ATOMIC_RELEASE);
}

static bool virtio_gpu_send_command(const void *cmd, size_t cmd_size,
                                    const void *extra, size_t extra_size,
                                    void *resp, size_t resp_size) {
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
    int submitted = extra_size && g_indirect_desc ?
        virtqueue_submit_indirect(&g_ctrl_queue, g_command_buffers, count, g_indirect_desc,
                                  g_indirect_phys, PAGE_SIZE, NULL, &id) :
        virtqueue_submit(&g_ctrl_queue, g_command_buffers, count, NULL, &id);
    if (submitted) return false;

    /* Ring doorbell */
    virtio_pci_notify(g_ctrl_notify_addr, 0);

    /* This path remains early/synchronous (including Virgl). */
    if (virtqueue_wait_used(&g_ctrl_queue, 1, NULL, 1000000000ULL, false, NULL)) {
        virtio_gpu_fail_queue();
        klog_warn("VirtIO-GPU: Command timeout! (type: 0x%x)", ((virtio_gpu_ctrl_hdr_t *)cmd)->type);
        return false;
    }

    virtqueue_completion_t used;
    if (virtqueue_pop(&g_ctrl_queue, &used) != 1 || used.id != id) {
        virtio_gpu_fail_queue();
        return false;
    }
    if (used.len < resp_size) return false;
    memcpy(resp, g_resp_buf, resp_size);

    virtio_gpu_ctrl_hdr_t *hdr = (virtio_gpu_ctrl_hdr_t *)resp;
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

    /* Only the 2D presentation worker owns the queue without a transaction
     * spinlock. Virgl's existing synchronous paths must NOT sleep here. */
    bool sleepable = __atomic_load_n(&g_deferred_present, __ATOMIC_ACQUIRE) &&
                     sched_is_started() && sched_get_current_thread() == g_present_thread;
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
    return virtio_gpu_fenced_response(xfer_resp, &xfer->hdr) && virtio_gpu_fenced_response(flush_resp, &flush->hdr);
}

static bool virtio_gpu_flush_sync(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    /* 1. Transfer dirty rectangle to host 2D resource */
    virtio_gpu_transfer_to_host_2d_t xfer;
    memset(&xfer, 0, sizeof(xfer));
    xfer.hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    xfer.hdr.flags = VIRTIO_GPU_FLAG_FENCE;
    xfer.hdr.fence_id = virtio_gpu_alloc_fence_id();
    xfer.resource_id = 1;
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
    flush.resource_id = 1;
    flush.r.x = x;
    flush.r.y = y;
    flush.r.width = w;
    flush.r.height = h;

    /* Batch both commands to minimize VM exit overhead */
    return virtio_gpu_send_batch_xfer_and_flush(&xfer, &flush);
}

void virtio_gpu_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!virtio_gpu_is_active() || x >= g_screen_width || y >= g_screen_height || !w || !h) return;
    w = MIN(w, g_screen_width - x);
    h = MIN(h, g_screen_height - y);
    if (__atomic_load_n(&g_deferred_present, __ATOMIC_ACQUIRE)) {
        if (scanout_damage(&g_scanout, x, y, w, h)) wait_queue_wake_one(&g_present_wq);
        return;
    }
    uint64_t irq_flags = virtio_gpu_lock();
    if (!virtio_gpu_flush_sync(x, y, w, h) && !g_ctrl_failed) virtio_gpu_fail_queue();
    virtio_gpu_unlock(irq_flags);
}

static bool virtio_gpu_present_pending(void) {
    scanout_rect_t rect;
    uint64_t token = 0;
    if (!virtio_gpu_is_active() || !scanout_begin_present(&g_scanout, &rect, &token)) return false;
    /* No GPU, DRM, console or damage lock held while submitting/waiting.
     * All runtime producers only write staging; this thread alone touches
     * command scratch, consumes used entries and updates scanout DMA. */
    if (!virtio_gpu_flush_sync(rect.x, rect.y, rect.width, rect.height)) {
        if (!g_ctrl_failed) virtio_gpu_fail_queue();
        scanout_present_complete(&g_scanout, token, SCANOUT_PRESENT_ERROR);
        return false; /* Keep snapshot pinned, including after a failed reset. */
    }
    scanout_present_complete(&g_scanout, token, SCANOUT_PRESENT_OK);
    __atomic_fetch_add(&g_present_count, 1, __ATOMIC_RELAXED);
    return true;
}

static void virtio_gpu_present_worker(void) {
    for (;;) {
        wait_node_t waiter;
        wait_queue_prepare(&g_present_wq, &waiter, NULL);
        if (!virtio_gpu_is_active() || !scanout_pending(&g_scanout)) {
            wait_queue_commit_timeout(&g_present_wq, &waiter, 0, false);
            continue;
        }
        wait_queue_cancel(&g_present_wq, &waiter);
        virtio_gpu_present_pending();
    }
}

bool virtio_gpu_start_worker(void) {
    if (!virtio_gpu_is_active() || g_has_virgl_3d || !g_staging || sched_is_started()) return false;
    if (g_present_thread) return true;
    process_t *kernel = process_get_by_pid(0);
    if (!kernel || scanout_init(&g_scanout, g_staging, g_fb_virt, g_screen_width, g_screen_height)) return false;
    g_present_thread = thread_create(kernel, virtio_gpu_present_worker, false);
    if (!g_present_thread) return false;
    scanout_damage(&g_scanout, 0, 0, g_screen_width, g_screen_height);
    __atomic_store_n(&g_deferred_present, true, __ATOMIC_RELEASE);
    klog_info("VirtIO-GPU: Deferred 2D presentation worker ready (%s completion)",
              virtio_gpu_get_irq_vector() >= 0 ? "MSI-X" : "timed polling");
    return true;
}

void virtio_gpu_blit(const uint32_t *src, size_t pitch_pixels, size_t dst_x, size_t dst_y, size_t w, size_t h) {
    if (!virtio_gpu_is_active() || !g_fb_virt || !src)
        return;

    if (__atomic_load_n(&g_deferred_present, __ATOMIC_ACQUIRE)) {
        if (scanout_blit(&g_scanout, src, pitch_pixels, dst_x, dst_y, w, h))
            wait_queue_wake_one(&g_present_wq);
        return;
    }

    if (dst_x >= g_screen_width || dst_y >= g_screen_height)
        return;

    if (w > g_screen_width - dst_x)
        w = g_screen_width - dst_x;
    if (h > g_screen_height - dst_y)
        h = g_screen_height - dst_y;

    if (w == 0 || h == 0)
        return;

    size_t dst_stride = g_screen_width;
    for (size_t row = 0; row < h; row++) {
        const uint32_t *s = src + ((dst_y + row) * pitch_pixels) + dst_x;
        uint32_t *d = g_fb_virt + ((dst_y + row) * dst_stride) + dst_x;
        memcpy(d, s, w * sizeof(uint32_t));
    }

    virtio_gpu_flush(dst_x, dst_y, w, h);
}

bool virtio_gpu_is_active(void) {
    return __atomic_load_n(&g_virtio_gpu_active, __ATOMIC_ACQUIRE);
}

void virtio_gpu_scanout_modeset(void) {
    if (!__atomic_load_n(&g_deferred_present, __ATOMIC_ACQUIRE)) return;
    scanout_invalidate(&g_scanout);
    wait_queue_wake_one(&g_present_wq);
}

void virtio_gpu_get_resolution(uint32_t *w, uint32_t *h) {
    if (w) *w = g_screen_width;
    if (h) *h = g_screen_height;
}

void *virtio_gpu_get_framebuffer(void) {
    return __atomic_load_n(&g_deferred_present, __ATOMIC_ACQUIRE) ? g_staging : g_fb_virt;
}

uint32_t virtio_gpu_get_pitch(void) {
    return g_screen_pitch;
}

bool virtio_gpu_has_virgl(void) {
    return g_has_virgl_3d;
}

uint32_t virtio_gpu_get_supported_capsets(void) {
    if (!g_has_virgl_3d) return 0;
    uint32_t mask = 0;
    if (g_capset_virgl.valid)
        mask |= (1 << VIRTIO_GPU_CAPSET_VIRGL);
    if (g_capset_virgl2.valid)
        mask |= (1 << VIRTIO_GPU_CAPSET_VIRGL2);
    return mask;
}

int virtio_gpu_get_caps(uint32_t cap_set_id, uint32_t cap_set_ver, void *out_caps, size_t max_size) {
    if (!g_has_virgl_3d || !out_caps || max_size == 0)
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

        uint64_t irq_flags = virtio_gpu_lock();
        bool ok = virtio_gpu_send_command(&info_cmd, sizeof(info_cmd), NULL, 0, &info_resp, sizeof(info_resp));
        virtio_gpu_unlock(irq_flags);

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
            irq_flags = virtio_gpu_lock();
            bool get_ok = virtio_gpu_send_command(&get_cmd, sizeof(get_cmd), NULL, 0, resp_buf, req_resp_size);
            virtio_gpu_unlock(irq_flags);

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

int virtio_gpu_create_context(uint32_t ctx_id, const char *debug_name) {
    /* In deferred 2D mode the presentation worker is the sole queue owner.
     * There is no negotiated 3D context API in that mode. */
    if (__atomic_load_n(&g_deferred_present, __ATOMIC_ACQUIRE)) return -1;
    if (!g_virtio_gpu_active && !g_transport.common)
        return -1;

    virtio_gpu_ctx_create_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.hdr.type = VIRTIO_GPU_CMD_CTX_CREATE;
    cmd.hdr.ctx_id = ctx_id;
    if (debug_name) {
        size_t len = strlen(debug_name);
        if (len >= sizeof(cmd.debug_name)) len = sizeof(cmd.debug_name) - 1;
        memcpy(cmd.debug_name, debug_name, len);
        cmd.nlen = (uint32_t)len;
    }

    virtio_gpu_ctrl_hdr_t resp;
    uint64_t irq_flags = virtio_gpu_lock();
    bool ok = virtio_gpu_send_command(&cmd, sizeof(cmd), NULL, 0, &resp, sizeof(resp));
    virtio_gpu_unlock(irq_flags);
    return ok ? 0 : -1;
}

int virtio_gpu_destroy_context(uint32_t ctx_id) {
    if (!g_virtio_gpu_active || !g_has_virgl_3d)
        return -1;

    virtio_gpu_ctx_destroy_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.hdr.type = VIRTIO_GPU_CMD_CTX_DESTROY;
    cmd.hdr.ctx_id = ctx_id;

    virtio_gpu_ctrl_hdr_t resp;
    uint64_t irq_flags = virtio_gpu_lock();
    bool ok = virtio_gpu_send_command(&cmd, sizeof(cmd), NULL, 0, &resp, sizeof(resp));
    virtio_gpu_unlock(irq_flags);
    return ok ? 0 : -1;
}

int virtio_gpu_attach_resource_to_ctx(uint32_t ctx_id, uint32_t res_id) {
    if (!g_virtio_gpu_active || !g_has_virgl_3d)
        return -1;

    virtio_gpu_ctx_resource_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.hdr.type = VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE;
    cmd.hdr.ctx_id = (ctx_id > 0) ? ctx_id : 1;
    cmd.resource_id = res_id;

    virtio_gpu_ctrl_hdr_t resp;
    uint64_t irq_flags = virtio_gpu_lock();
    bool ok = virtio_gpu_send_command(&cmd, sizeof(cmd), NULL, 0, &resp, sizeof(resp));
    virtio_gpu_unlock(irq_flags);
    return ok ? 0 : -1;
}

int virtio_gpu_create_3d_resource(uint32_t res_id, uint32_t target, uint32_t format,
                                  uint32_t bind, uint32_t width, uint32_t height,
                                  uint32_t depth, uint32_t array_size, uint32_t last_level,
                                  uint32_t nr_samples, uint32_t flags, uintptr_t phys_addr, size_t size) {
    if (!g_virtio_gpu_active || !g_has_virgl_3d)
        return -1;

    virtio_gpu_resource_create_3d_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_3D;
    cmd.hdr.ctx_id = 1;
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

    virtio_gpu_ctrl_hdr_t resp;
    uint64_t irq_flags = virtio_gpu_lock();
    if (!virtio_gpu_send_command(&cmd, sizeof(cmd), NULL, 0, &resp, sizeof(resp))) {
        virtio_gpu_unlock(irq_flags);
        klog_warn("VirtIO-GPU: Failed to create 3D resource %u", res_id);
        return -1;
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

        if (!virtio_gpu_send_command(&attach, sizeof(attach), &mem, sizeof(mem), &resp, sizeof(resp))) {
            virtio_gpu_unlock(irq_flags);
            klog_warn("VirtIO-GPU: Failed to attach backing memory to 3D resource %u", res_id);
            return -1;
        }

        virtio_gpu_ctx_resource_t ctx_res;
        memset(&ctx_res, 0, sizeof(ctx_res));
        ctx_res.hdr.type = VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE;
        ctx_res.hdr.ctx_id = 1;
        ctx_res.resource_id = res_id;
        virtio_gpu_send_command(&ctx_res, sizeof(ctx_res), NULL, 0, &resp, sizeof(resp));
    }

    virtio_gpu_unlock(irq_flags);
    return 0;
}

int virtio_gpu_submit_3d(uint32_t ctx_id, const void *cmd_buf, size_t size, uint64_t fence_id) {
    if (!g_virtio_gpu_active || !g_has_virgl_3d || !cmd_buf || size == 0)
        return -1;

    virtio_gpu_cmd_submit_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.hdr.type = VIRTIO_GPU_CMD_SUBMIT_3D;
    cmd.hdr.ctx_id = (ctx_id > 0) ? ctx_id : 1;
    if (fence_id > 0) {
        cmd.hdr.flags = VIRTIO_GPU_FLAG_FENCE;
        cmd.hdr.fence_id = fence_id;
    }
    cmd.size = (uint32_t)size;

    virtio_gpu_ctrl_hdr_t resp;
    uint64_t irq_flags = virtio_gpu_lock();
    bool ok = virtio_gpu_send_command(&cmd, sizeof(cmd), cmd_buf, size, &resp, sizeof(resp));
    virtio_gpu_unlock(irq_flags);

    return ok ? 0 : -1;
}

int virtio_gpu_transfer_to_host_3d(uint32_t ctx_id, uint32_t res_id, uint64_t offset,
                                   uint32_t level, uint32_t stride, uint32_t layer_stride,
                                   const virtio_gpu_box_t *box) {
    if (!g_virtio_gpu_active || !g_has_virgl_3d || !box)
        return -1;

    virtio_gpu_transfer_host_3d_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D;
    cmd.hdr.ctx_id = (ctx_id > 0) ? ctx_id : 1;
    cmd.resource_id = res_id;
    cmd.offset = offset;
    cmd.level = level;
    cmd.stride = stride;
    cmd.layer_stride = layer_stride;
    memcpy(&cmd.box, box, sizeof(virtio_gpu_box_t));

    virtio_gpu_ctrl_hdr_t resp;
    uint64_t irq_flags = virtio_gpu_lock();
    bool ok = virtio_gpu_send_command(&cmd, sizeof(cmd), NULL, 0, &resp, sizeof(resp));
    virtio_gpu_unlock(irq_flags);
    return ok ? 0 : -1;
}

int virtio_gpu_transfer_from_host_3d(uint32_t ctx_id, uint32_t res_id, uint64_t offset,
                                     uint32_t level, uint32_t stride, uint32_t layer_stride,
                                     const virtio_gpu_box_t *box) {
    if (!g_virtio_gpu_active || !g_has_virgl_3d || !box)
        return -1;

    virtio_gpu_transfer_host_3d_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.hdr.type = VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D;
    cmd.hdr.ctx_id = (ctx_id > 0) ? ctx_id : 1;
    cmd.resource_id = res_id;
    cmd.offset = offset;
    cmd.level = level;
    cmd.stride = stride;
    cmd.layer_stride = layer_stride;
    memcpy(&cmd.box, box, sizeof(virtio_gpu_box_t));

    virtio_gpu_ctrl_hdr_t resp;
    uint64_t irq_flags = virtio_gpu_lock();
    bool ok = virtio_gpu_send_command(&cmd, sizeof(cmd), NULL, 0, &resp, sizeof(resp));
    virtio_gpu_unlock(irq_flags);
    return ok ? 0 : -1;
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

    /* Query Host Display Info */
    virtio_gpu_ctrl_hdr_t get_disp_cmd;
    memset(&get_disp_cmd, 0, sizeof(get_disp_cmd));
    get_disp_cmd.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;

    virtio_gpu_resp_display_info_t disp_info;
    memset(&disp_info, 0, sizeof(disp_info));

    if (!virtio_gpu_send_command(&get_disp_cmd, sizeof(get_disp_cmd), NULL, 0, &disp_info, sizeof(disp_info)) ||
        disp_info.hdr.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO) {
        klog_warn("VirtIO-GPU: GET_DISPLAY_INFO failed");
        goto fail;
    }
    klog_info("VirtIO-GPU: Display query: host %ux%u (enabled=%d), bootloader %lux%lu",
              disp_info.pmodes[0].r.width, disp_info.pmodes[0].r.height, disp_info.pmodes[0].enabled,
              fb_get_width(), fb_get_height());

    /* Determine target display resolution:
     * 1. If host VirtIO-GPU display info provides a resolution, use it (e.g. 2560x1440 configured in QEMU).
     * 2. Otherwise, check Limine Framebuffer mode.
     * 3. Ensure a modern high-resolution widescreen layout of at least 1920x1080 (Full HD).
     */
    if (disp_info.pmodes[0].enabled && disp_info.pmodes[0].r.width > 0 && disp_info.pmodes[0].r.height > 0) {
        g_screen_width = disp_info.pmodes[0].r.width;
        g_screen_height = disp_info.pmodes[0].r.height;
    } else if (framebuffer_is_available() && fb_get_width() > 0 && fb_get_height() > 0) {
        g_screen_width = (uint32_t)fb_get_width();
        g_screen_height = (uint32_t)fb_get_height();
    }

    if (g_screen_width < 1920 || g_screen_height < 1080) {
        g_screen_width = 1920;
        g_screen_height = 1080;
    }

    if (g_screen_width > UINT32_MAX / 4 / g_screen_height) goto fail;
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

    virtio_gpu_ctrl_hdr_t resp;
    if (!virtio_gpu_send_command(&create_cmd, sizeof(create_cmd), NULL, 0, &resp, sizeof(resp))) {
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
    bool attached = virtio_gpu_send_command(&attach_cmd, sizeof(attach_cmd), entries, entry_bytes, &resp, sizeof(resp));
    kfree(entries);
    if (!attached) {
        klog_warn("VirtIO-GPU: Failed to attach backing memory, falling back to Framebuffer");
        goto fail;
    }
    klog_info("VirtIO-GPU: SG DMA payload attached (%lu image entries, %lu payload pages)",
              entry_count, DIV_ROUND_UP(entry_bytes, PAGE_SIZE));
    klog_info("VirtIO-GPU: Payload descriptors: %s", g_indirect_desc ? "indirect" : "direct");

    /* 8. Bind Resource to Scanout 0 */
    virtio_gpu_set_scanout_t scanout_cmd;
    memset(&scanout_cmd, 0, sizeof(scanout_cmd));
    scanout_cmd.hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
    scanout_cmd.scanout_id = 0;
    scanout_cmd.resource_id = 1;
    scanout_cmd.r.x = 0;
    scanout_cmd.r.y = 0;
    scanout_cmd.r.width = g_screen_width;
    scanout_cmd.r.height = g_screen_height;

    if (!virtio_gpu_send_command(&scanout_cmd, sizeof(scanout_cmd), NULL, 0, &resp, sizeof(resp))) {
        klog_warn("VirtIO-GPU: Failed to set scanout, falling back to Framebuffer");
        goto fail;
    }

    /* Copy existing console backbuffer if available to preserve bootsplash/logs */
    if (framebuffer_is_available() && fb_get_backbuffer_ptr()) {
        const uint32_t *bb = fb_get_backbuffer_ptr();
        size_t fb_w = fb_get_width();
        size_t fb_h = fb_get_height();
        size_t copy_w = (fb_w < g_screen_width) ? fb_w : g_screen_width;
        size_t copy_h = (fb_h < g_screen_height) ? fb_h : g_screen_height;
        for (size_t y = 0; y < copy_h; y++) {
            memcpy(&g_fb_virt[y * g_screen_width], &bb[y * fb_w], copy_w * sizeof(uint32_t));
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
        if ((g_capset_virgl.valid || g_capset_virgl2.valid) && !virtio_gpu_create_context(1, "SzpontOS-Virgl")) {
            g_has_virgl_3d = true;
        } else {
            klog_warn("VirtIO-GPU: Virgl probe failed, using 2D scanout");
        }
    }

    if (!g_has_virgl_3d) {
        g_staging = kmalloc(g_fb_size);
        if (!g_staging) goto fail;
    }
    g_vgpu_pci = pci_dev;
    __atomic_store_n(&g_virtio_gpu_active, true, __ATOMIC_RELEASE);
    virtio_gpu_flush(0, 0, g_screen_width, g_screen_height);
    if (g_ctrl_failed) goto fail;
    klog_info("VirtIO-GPU: Hardware %s driver successfully initialized! (%ux%u, %u bpp, Scanout 0)",
              g_has_virgl_3d ? "3D (Virgl)" : "2D", g_screen_width, g_screen_height, 32);

    return true;

fail:
    __atomic_store_n(&g_irq_vector, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_virtio_gpu_active, false, __ATOMIC_RELEASE);
    g_has_virgl_3d = false;
    g_vgpu_pci = NULL;
    if (virtio_pci_close(&g_transport)) {
        if (g_fb_virt) pmm_free_pages(g_fb_phys, g_fb_num_pages);
        dma_sg_free(&g_extra_buf);
        if (g_indirect_desc) pmm_free_page(g_indirect_phys);
        if (g_resp_buf) pmm_free_pages(g_resp_buf_phys, VGPU_CONTROL_SIZE / PAGE_SIZE);
        if (g_cmd_buf) pmm_free_pages(g_cmd_buf_phys, VGPU_CONTROL_SIZE / PAGE_SIZE);
        if (ring_phys) pmm_free_pages(ring_phys, DIV_ROUND_UP(ring_size, PAGE_SIZE));
    } else g_dma_quarantined = true;
    /* CPU-only metadata is never a DMA target. */
    kfree(g_ctrl_slots);
    kfree(g_staging);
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
