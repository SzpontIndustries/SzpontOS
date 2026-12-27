/*
 * SzpontOS - DRM/KMS Kernel Driver Implementation
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/drm.h>
#include <drivers/scanout.h>
#include <drivers/framebuffer.h>
#include <drivers/virtio_gpu.h>
#include <drivers/i915/i915_drv.h>
#include <drivers/rtc.h>
#include <mm/heap.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/usercopy.h>
#include <sched/process.h>
#include <sched/sched.h>
#include <sched/waitqueue.h>
#include <arch/x86_64/io.h>
#include <kernel/string.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>

typedef struct {
    uint64_t target, data;
    uint32_t type;
} drm_pending_t;

typedef struct drm_client {
    drm_event_queue_t queue;
    drm_pending_t pending[DRM_MAX_EVENTS];
    size_t reserved;
    struct drm_client *next;
    vfs_node_t *node;
    wait_queue_t readers;
    uint64_t cancel_generation;
    bool cancelled, reading, notify_after_read;
    bool virgl_busy;
    uint32_t ctx_id;
    bool handles[DRM_MAX_DUMB_BUFFERS];
    struct {
        uint32_t id;
        drm_syncobj_t *obj;
    } sync[DRM_MAX_SYNCOBJS];
} drm_client_t;

static drm_client_t *client(file_descriptor_t *file) {
    return __atomic_load_n(&file->private_data, __ATOMIC_ACQUIRE);
}

/* read may precede the first ioctl, including on a duplicated descriptor. */
static drm_client_t *get_client(file_descriptor_t *file) {
    drm_client_t *c = client(file);
    if (c) return c;
    _Static_assert(sizeof(drm_client_t) <= PAGE_SIZE, "DRM client must fit in one page");
    uintptr_t page = pmm_alloc_page();
    if (!page) return client(file);
    c = PHYS_TO_VIRT(page);
    memset(c, 0, sizeof(*c));
    c->node = file->node;
    wait_queue_init(&c->readers);
    void *empty = NULL;
    if (__atomic_compare_exchange_n(&file->private_data, &empty, c, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return c;
    pmm_free_page(page);
    return empty;
}

static spinlock_t g_drm_lock = SPINLOCK_INIT;
static drm_dumb_bo_t g_dumb_buffers[DRM_MAX_DUMB_BUFFERS];
static drm_fb_t g_framebuffers[DRM_MAX_FBS];

static wait_queue_t g_sync_wait;
static wait_queue_t g_exec_wait;
static uint32_t g_next_syncobj_handle = 1;

/* Serializes KMS writers across sleepable device transactions. Lock order:
 * KMS -> DRM table (short) OR GPU queue, never both at once. */
static bool g_kms_busy;
static void kms_lock(void) {
    while (__atomic_test_and_set(&g_kms_busy, __ATOMIC_ACQUIRE)) thread_sleep(1);
}
static void kms_unlock(void) {
    __atomic_clear(&g_kms_busy, __ATOMIC_RELEASE);
}
/* KMS owns the timeline and reservations; read/poll only see the completed
 * FIFO under g_drm_lock. A queued request never holds a file reference. */
static scanout_clock_t g_clock;
static uint64_t g_epoch, g_flip_target;
/* Legacy flips pin the retiring BO; targeted flips pin the source until
 * commit. KMS excludes RMFB of the queued FB and resets on master close. */
static drm_dumb_bo_t *g_flip_pin;
static drm_fb_t *g_queued_fb;
static drm_client_t *g_pending;
static wait_queue_t g_work, g_modeset;
static thread_t *g_worker;
static bool g_intel;
static void reset_timeline(void);

static vfs_ops_t g_dmabuf_ops;

static drm_crtc_state_t g_crtc;
static drm_connector_state_t g_connector;
static drm_encoder_state_t g_encoder;
static const uint16_t virtual_sizes[][2] = {
    {640,480}, {800,600}, {1024,768}, {1280,720}, {1280,800}, {1280,1024},
    {1366,768}, {1440,900}, {1600,900}, {1680,1050}, {1920,1080}, {1920,1200},
    {2560,1440}, {3840,2160}
};
/* Host preference and committed mode can both be non-standard. */
static struct drm_mode_modeinfo g_modes[2 + sizeof(virtual_sizes) / sizeof(virtual_sizes[0])];
static virtio_gpu_output_t g_output;
static uint32_t g_mode_count;
static uint64_t g_generation;
static bool g_virtual;
static bool g_shadow_view;
static const uint32_t dpms_id = 4;
static const uint32_t edid_id = 5;
#define DRM_DRIVER_BLOB_BASE 0x80000000U

/* The KMS-owned output snapshot is itself the immutable blob. Reserve a
 * disjoint ID range and never alias an old handle after a monitor change. */
static uint32_t edid_blob_id(void) {
    if (!g_virtual || !g_output.edid_len || g_output.version >= DRM_DRIVER_BLOB_BASE) return 0;
    return DRM_DRIVER_BLOB_BASE | (uint32_t)g_output.version;
}

static uint64_t g_dpms = DRM_MODE_DPMS_ON;
static file_descriptor_t *g_master;
static bool g_drm_initialized = false;
static uint32_t g_next_bo_handle = 1;
static uint32_t g_next_fb_id = 100;
static int drm_bo_unref_locked(drm_dumb_bo_t *bo);

static int drm_blit_to_screen(const uint32_t *src, size_t pitch, size_t x, size_t y, size_t w, size_t h) {
    if (g_virtual) {
        if (!g_generation || !virtio_gpu_blit_generation(src, pitch, x, y, w, h, g_generation)) return -5;
    } else {
        if (!framebuffer_is_available()) return -5;
        fb_blit_from_buffer(src, pitch, x, y, w, h);
    }
    return 0;
}

static bool dpms_available(void) {
    /* A detached virtual output can still resume once on the fixed panel. */
    return g_virtual || g_intel || (g_shadow_view && g_dpms == DRM_MODE_DPMS_OFF);
}

/* One open description owns the context and its attachments. Serialize
 * handle removal with submissions across sleeping GPU commands. Lock order:
 * optional KMS ownership -> client -> table OR queue. */
static void virgl_lock(drm_client_t *c) {
    while (__atomic_test_and_set(&c->virgl_busy, __ATOMIC_ACQUIRE)) thread_sleep(1);
}

static void virgl_unlock(drm_client_t *c) {
    __atomic_clear(&c->virgl_busy, __ATOMIC_RELEASE);
}

static int ensure_context(drm_client_t *c, uint32_t capset) {
    static uint64_t next_id = 1;
    /* A transport reset permanently retires Virgl, even if 2D recovers. */
    if (!virtio_gpu_has_virgl()) return c->ctx_id ? -5 : -95;
    if (c->ctx_id) return 0;
    uint64_t id = __atomic_fetch_add(&next_id, 1, __ATOMIC_RELAXED);
    if (id > UINT32_MAX) return -28;
    int ret = virtio_gpu_create_context((uint32_t)id, capset);
    if (!ret) c->ctx_id = (uint32_t)id;
    return ret;
}

static void add_mode(uint32_t width, uint32_t height) {
    if (!width || !height || g_mode_count >= sizeof(g_modes) / sizeof(g_modes[0])) return;
    for (uint32_t i = 0; i < g_mode_count; ++i)
        if (g_modes[i].hdisplay == width && g_modes[i].vdisplay == height) return;
    /* Progressive virtual timings, 160 pixels horizontal blanking and at
     * least 460 us vertical blanking. DRM clock is in kHz. */
    uint32_t ht = width + 160, vt = height + MAX(20U, (height * 29 + 999) / 1000);
    struct drm_mode_modeinfo *m = &g_modes[g_mode_count];
    *m = (struct drm_mode_modeinfo){
        .clock = ((uint64_t)ht * vt * 60 + 500) / 1000,
        .hdisplay = width, .hsync_start = width + 48, .hsync_end = width + 80, .htotal = ht,
        .vdisplay = height, .vsync_start = height + 3, .vsync_end = height + 9, .vtotal = vt,
        .vrefresh = 60, .type = DRM_MODE_TYPE_DRIVER | (g_mode_count ? 0 : DRM_MODE_TYPE_PREFERRED)
    };
    ksnprintf(m->name, sizeof(m->name), "%ux%u", width, height);
    ++g_mode_count;
}

static void apply_monitor_info(void) {
    const uint8_t *e = g_output.edid;
    if (!g_output.edid_len || e[18] != 1) return;
    /* EDID 1.4 can encode an aspect ratio with one dimension zero. */
    if (e[21] && e[22]) {
        g_connector.mm_width = e[21] * 10U;
        g_connector.mm_height = e[22] * 10U;
    }
    const uint8_t *d = e + 54;
    uint32_t clock = (d[0] | d[1] << 8) * 10000U;
    if (!clock || !(e[24] & 2)) return;
    uint32_t mm_w = d[12] | (d[14] & 0xf0) << 4;
    uint32_t mm_h = d[13] | (d[14] & 0x0f) << 8;
    if (mm_w && mm_h) {
        g_connector.mm_width = mm_w;
        g_connector.mm_height = mm_h;
    }

    /* Match the first preferred detailed timing to an existing progressive
     * mode at the same rounded refresh. Keep the backend's exact timings. */
    uint32_t w = d[2] | (d[4] & 0xf0) << 4, h = d[5] | (d[7] & 0xf0) << 4;
    uint32_t hb = d[3] | (d[4] & 15) << 8, vb = d[6] | (d[7] & 15) << 8;
    if (!hb || !vb || (d[17] & 0x80)) return;
    uint32_t pixels = (w + hb) * (h + vb);
    uint32_t refresh = (clock + pixels / 2) / pixels;
    for (uint32_t i = 0; i < g_mode_count; ++i) {
        if (g_modes[i].hdisplay != w || g_modes[i].vdisplay != h || g_modes[i].vrefresh != refresh) continue;
        g_modes[0].type &= ~DRM_MODE_TYPE_PREFERRED;
        g_modes[i].type |= DRM_MODE_TYPE_PREFERRED;
        break;
    }
}

/* Under KMS ownership. A probe never replaces the CRTC or its BO layout. */
static void rebuild_virtual_modes(void) {
    g_mode_count = 0;
    g_connector.connection = g_output.connected ? DRM_MODE_CONNECTED : DRM_MODE_DISCONNECTED;
    g_connector.mm_width = g_connector.mm_height = 0;
    if (!g_output.connected) return;
    add_mode(g_output.width, g_output.height);
    if (g_crtc.mode_valid) add_mode(g_crtc.mode.hdisplay, g_crtc.mode.vdisplay);
    if (!g_mode_count) {
        uint32_t width, height;
        virtio_gpu_get_resolution(&width, &height);
        add_mode(width, height);
    }
    for (size_t i = 0; i < sizeof(virtual_sizes) / sizeof(virtual_sizes[0]); ++i)
        add_mode(virtual_sizes[i][0], virtual_sizes[i][1]);
    g_connector.mm_width = g_modes[0].hdisplay * 254U / 960;
    g_connector.mm_height = g_modes[0].vdisplay * 254U / 960;
    apply_monitor_info();
}

static const struct drm_mode_modeinfo *lookup_mode(const struct drm_mode_modeinfo *m) {
    for (uint32_t i = 0; i < g_mode_count; ++i) {
        const struct drm_mode_modeinfo *k = &g_modes[i];
        /* Xorg rebuilds modeinfo without name/type/refresh metadata. */
        if (m->clock == k->clock && m->flags == k->flags && (!m->vrefresh || m->vrefresh == k->vrefresh) &&
            m->hdisplay == k->hdisplay && m->hsync_start == k->hsync_start && m->hsync_end == k->hsync_end &&
            m->htotal == k->htotal && m->hskew == k->hskew && m->vdisplay == k->vdisplay &&
            m->vsync_start == k->vsync_start && m->vsync_end == k->vsync_end && m->vtotal == k->vtotal &&
            m->vscan == k->vscan) return k;
    }
    return NULL;
}

static bool drm_bo_matches_fb(const drm_fb_t *fb, const drm_dumb_bo_t *bo) {
    if (!fb || !bo || !bo->allocated || !bo->kernel_virt || !fb->width || !fb->height)
        return false;
    if (fb->bpp != 32 || (bo->bpp && bo->bpp != 32) || (fb->depth != 24 && fb->depth != 32) ||
        (fb->pixel_format && fb->pixel_format != DRM_FORMAT_XRGB8888 && fb->pixel_format != DRM_FORMAT_ARGB8888))
        return false;
    if (fb->width > bo->width || fb->height > bo->height || fb->pitch < (uint64_t)fb->width * 4 ||
        (fb->pitch & 3) || bo->pitch < fb->pitch || (uint64_t)fb->pitch * fb->height > bo->size) return false;
    return true;
}

static void drm_setup_default_mode(void) {
    size_t width = 0;
    size_t height = 0;

    if (i915_is_active()) {
        width = i915_get_device()->mode.hdisplay;
        height = i915_get_device()->mode.vdisplay;
    } else if (virtio_gpu_is_active()) {
        uint32_t vw = 0, vh = 0;
        virtio_gpu_get_resolution(&vw, &vh);
        width = vw;
        height = vh;
    } else {
        width = fb_get_width();
        height = fb_get_height();
    }

    if (width == 0 || height == 0) {
        width = 1280;
        height = 960;
    }

    g_mode_count = 0;
    g_virtual = !i915_is_active() && virtio_gpu_is_active();
    if (i915_is_active()) g_modes[g_mode_count++] = i915_get_device()->mode;
    else add_mode(width, height);

    g_connector.connector_id = 1;
    g_connector.connector_type = DRM_MODE_CONNECTOR_VIRTUAL;
    g_connector.connection = DRM_MODE_CONNECTED;
    g_connector.encoder_id = 2;
    g_connector.mm_width = (uint32_t)(width * 254 / 960);
    g_connector.mm_height = (uint32_t)(height * 254 / 960);

    g_encoder.encoder_id = 2;
    g_encoder.encoder_type = 1; /* DRM_MODE_ENCODER_NONE / DAC */
    g_encoder.crtc_id = 3;
    g_encoder.possible_crtcs = 1;

    g_crtc.crtc_id = 3;
    g_crtc.fb_id = 0;
    g_crtc.x = 0;
    g_crtc.y = 0;
    g_crtc.mode_valid = true;
    memcpy(&g_crtc.mode, &g_modes[0], sizeof(struct drm_mode_modeinfo));
    if (g_virtual && virtio_gpu_get_output(&g_output)) rebuild_virtual_modes();
}

/* A failed ring is permanently retired. Keep the last committed FB for
 * ShadowFB damage, but future probes and commits must use the fixed panel. */
static void refresh_backend(void) {
    virtio_gpu_output_t output;
    if (g_virtual && virtio_gpu_get_output(&output)) {
        if (g_output.version == output.version) return;
        bool interrupted = g_output.epoch != output.epoch;
        g_output = output;
        rebuild_virtual_modes();
        /* Even a disconnect/reconnect between two samples invalidates
         * outstanding targets. A size hint alone does not interrupt MSC. */
        if (interrupted) reset_timeline();
        return;
    }
    if (!g_virtual && !(g_intel && !i915_is_active())) return;
    /* Keep the committed source viewport until the next modeset. The fixed
     * panel clips the copy; its size need not fit inside the old BO. */
    g_shadow_view = g_virtual && g_crtc.mode_valid && g_crtc.fb_id && framebuffer_is_available();
    g_virtual = false;
    g_intel = false;
    if (!g_shadow_view) g_dpms = DRM_MODE_DPMS_ON;
    g_generation = 0;
    g_mode_count = 0;
    if (framebuffer_is_available()) {
        g_connector.connection = DRM_MODE_CONNECTED;
        add_mode(fb_get_width(), fb_get_height());
        g_connector.mm_width = fb_get_width() * 254 / 960;
        g_connector.mm_height = fb_get_height() * 254 / 960;
    } else {
        g_connector.connection = DRM_MODE_DISCONNECTED;
        g_connector.mm_width = g_connector.mm_height = 0;
    }
    if (!g_mode_count) g_crtc.mode_valid = false;
    else if (g_crtc.mode_valid && !g_shadow_view) g_crtc.mode = g_modes[0];
    reset_timeline();
}

void drm_backend_changed(void) {
    kms_lock();
    if (g_drm_initialized) refresh_backend();
    kms_unlock();
}

void drm_init(void) {
    wait_queue_init(&g_work);
    wait_queue_init(&g_modeset);
    wait_queue_init(&g_sync_wait);
    wait_queue_init(&g_exec_wait);
    spinlock_acquire(&g_drm_lock);
    memset(g_dumb_buffers, 0, sizeof(g_dumb_buffers));
    memset(g_framebuffers, 0, sizeof(g_framebuffers));


    drm_setup_default_mode();
    g_intel = i915_is_active();
    g_drm_initialized = true;
    spinlock_release(&g_drm_lock);
    reset_timeline();

    if (i915_is_active()) {
        klog_info("DRM/KMS: Initialized with Intel i915 hardware backend (Mode: %s, Connector ID: %u, CRTC ID: %u)",
                  g_modes[0].name, g_connector.connector_id, g_crtc.crtc_id);
    } else if (virtio_gpu_is_active()) {
        klog_info("DRM/KMS: Initialized with VirtIO-GPU hardware backend (Mode: %s, Connector ID: %u, CRTC ID: %u)",
                  g_modes[0].name, g_connector.connector_id, g_crtc.crtc_id);
    } else {
        klog_info("DRM/KMS: Initialized with Limine Framebuffer fallback (Mode: %s, Connector ID: %u, CRTC ID: %u)",
                  g_modes[0].name, g_connector.connector_id, g_crtc.crtc_id);
    }
}

static drm_dumb_bo_t *drm_find_bo(uint32_t handle) {
    if (handle == 0)
        return NULL;
    for (size_t i = 0; i < DRM_MAX_DUMB_BUFFERS; i++) {
        if (g_dumb_buffers[i].allocated && g_dumb_buffers[i].handle == handle) {
            return &g_dumb_buffers[i];
        }
    }

    return NULL;
}

static drm_dumb_bo_t *client_bo(drm_client_t *c, uint32_t handle) {
    drm_dumb_bo_t *bo = drm_find_bo(handle);
    return bo && c->handles[bo - g_dumb_buffers] ? bo : NULL;
}

/* Register the GEM handle with the creating file immediately. A client
 * exiting without GEM_CLOSE is then identical to explicit destruction. */
static int create_intel_bo(file_descriptor_t *file, void *user) {
    if (!i915_is_active()) return -19;
    struct drm_i915_gem_create req;
    if (!copy_from_user(&req, (uintptr_t)user, sizeof(req))) return -14;
    if (!req.size) return -22;
    i915_device_t *dev = i915_get_device();
    i915_gem_bo_t *gem = i915_gem_create(dev, req.size);
    if (!gem) return -12;
    spinlock_acquire(&g_drm_lock);
    for (unsigned i = 0; i < DRM_MAX_DUMB_BUFFERS; ++i) {
        drm_dumb_bo_t *bo = &g_dumb_buffers[i];
        if (bo->allocated) continue;
        *bo = (drm_dumb_bo_t){
            .allocated = true, .is_gem_wrapper = true, .refcount = 1,
            .handle = gem->handle, .size = gem->size, .num_pages = gem->num_pages,
            .phys_pages = gem->pages, .kernel_virt = gem->vaddr,
            .mmap_offset = gem->mmap_offset, .i915_gtt_offset = gem->gtt_offset
        };
        req.handle = gem->handle;
        req.size = gem->size;
        int ret = 0;
        if (!copy_to_user((uintptr_t)user, &req, sizeof(req))) {
            drm_bo_unref_locked(bo);
            ret = -14;
        } else client(file)->handles[i] = true;
        spinlock_release(&g_drm_lock);
        return ret;
    }
    spinlock_release(&g_drm_lock);
    i915_gem_destroy(dev, gem->handle);
    return -12;
}

static int intel_ioctl(file_descriptor_t *file, uint32_t cmd, void *user) {
    if (!i915_is_active()) return -19;
    uint64_t data[16] = {0};
    size_t size = (cmd >> 16) & 0x3fff;
    if (size > sizeof(data)) return -22;
    if (((cmd >> 30) & _IOC_WRITE) && !copy_from_user(data, (uintptr_t)user, size)) return -14;
    /* The supported object ioctls all start with a 32-bit GEM handle.
     * Hold a DRM reference while copying data outside the spinlock. */
    drm_dumb_bo_t *bo = NULL;
    if (cmd != DRM_IOCTL_I915_GETPARAM && cmd != DRM_IOCTL_I915_GEM_GET_APERTURE) {
        spinlock_acquire(&g_drm_lock);
        bo = drm_find_bo((uint32_t)data[0]);
        if (!bo || !client(file)->handles[bo - g_dumb_buffers] || !bo->i915_gtt_offset) {
            spinlock_release(&g_drm_lock);
            return -2;
        }
        ++bo->refcount;
        spinlock_release(&g_drm_lock);
    }
    int ret = i915_ioctl_dispatch(cmd, data);
    if (!ret && ((cmd >> 30) & _IOC_READ) && !copy_to_user((uintptr_t)user, data, size)) ret = -14;
    if (bo) {
        spinlock_acquire(&g_drm_lock);
        drm_bo_unref_locked(bo);
        spinlock_release(&g_drm_lock);
    }
    return ret;
}

static drm_fb_t *drm_find_fb(uint32_t fb_id) {
    if (fb_id == 0)
        return NULL;
    for (size_t i = 0; i < DRM_MAX_FBS; i++) {
        if (g_framebuffers[i].allocated && g_framebuffers[i].fb_id == fb_id) {
            return &g_framebuffers[i];
        }
    }
    return NULL;
}

static int drm_ioctl_version(struct drm_version *user_ver) {
    if (!user_ver)
        return -22; /* EINVAL */

    struct drm_version ver;
    if (!copy_from_user(&ver, (uintptr_t)user_ver, sizeof(ver)))
        return -14;

    const char *name;
    const char *date = "20260830";
    const char *desc;

    if (i915_is_active()) {
        ver.version_major = 1;
        ver.version_minor = 6;
        ver.version_patchlevel = 0;
        name = "i915";
        desc = "Intel Graphics";
        date = "20201103";
    } else if (virtio_gpu_is_active()) {
        ver.version_major = 0;
        ver.version_minor = virtio_gpu_has_virgl() ? 1 : 0;
        ver.version_patchlevel = 0;
        name = "virtio_gpu";
        desc = "SzpontOS VirtIO-GPU DRM Driver";
    } else {
        ver.version_major = 1;
        ver.version_minor = 0;
        ver.version_patchlevel = 0;
        name = "szpont-drm";
        desc = "SzpontOS Kernel Mode Setting & DRM Driver";
    }

    if (ver.name && ver.name_len > 0) {
        size_t n = strlen(name);
        if (n > ver.name_len)
            n = ver.name_len;
        copy_to_user((uintptr_t)ver.name, name, n);
        if (n < ver.name_len) {
            char zero = '\0';
            copy_to_user((uintptr_t)ver.name + n, &zero, 1);
        }
    }
    ver.name_len = strlen(name);

    if (ver.date && ver.date_len > 0) {
        size_t n = strlen(date);
        if (n > ver.date_len)
            n = ver.date_len;
        copy_to_user((uintptr_t)ver.date, date, n);
        if (n < ver.date_len) {
            char zero = '\0';
            copy_to_user((uintptr_t)ver.date + n, &zero, 1);
        }
    }
    ver.date_len = strlen(date);

    if (ver.desc && ver.desc_len > 0) {
        size_t n = strlen(desc);
        if (n > ver.desc_len)
            n = ver.desc_len;
        copy_to_user((uintptr_t)ver.desc, desc, n);
        if (n < ver.desc_len) {
            char zero = '\0';
            copy_to_user((uintptr_t)ver.desc + n, &zero, 1);
        }
    }
    ver.desc_len = strlen(desc);

    if (!copy_to_user((uintptr_t)user_ver, &ver, sizeof(ver)))
        return -14;

    return 0;
}

static int drm_ioctl_get_cap(struct drm_get_cap *user_cap) {
    if (!user_cap)
        return -22;

    struct drm_get_cap cap;
    if (!copy_from_user(&cap, (uintptr_t)user_cap, sizeof(cap)))
        return -14;

    switch (cap.capability) {
    case DRM_CAP_DUMB_BUFFER:
        cap.value = 1;
        break;
    case DRM_CAP_VBLANK_HIGH_CRTC:
        cap.value = 1;
        break;
    case DRM_CAP_DUMB_PREFERRED_DEPTH:
        cap.value = 32;
        break;
    case DRM_CAP_DUMB_PREFER_SHADOW:
        cap.value = 1;
        break;
    case DRM_CAP_PRIME:
        cap.value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
        break;
    case DRM_CAP_TIMESTAMP_MONOTONIC:
        cap.value = 1;
        break;
    case DRM_CAP_ASYNC_PAGE_FLIP:
        cap.value = !g_intel;
        break;
    case DRM_CAP_CURSOR_WIDTH:
    case DRM_CAP_CURSOR_HEIGHT:
        if (!g_virtual || !virtio_gpu_has_cursor()) return -95;
        cap.value = VIRTIO_GPU_CURSOR_SIZE;
        break;
    case DRM_CAP_ADDFB2_MODIFIERS:
        cap.value = 0;
        break;
    case DRM_CAP_PAGE_FLIP_TARGET:
        /* A single-buffer CPU copy cannot confirm a plane switch. */
        cap.value = (g_virtual && virtio_gpu_is_active()) ||
                    (g_intel && (!g_crtc.mode_valid || g_clock.hardware) && i915_target_supported());
        break;
    case DRM_CAP_CRTC_IN_VBLANK_EVENT:
        cap.value = 1;
        break;
    case DRM_CAP_SYNCOBJ:
        cap.value = 1;
        break;
    case DRM_CAP_SYNCOBJ_TIMELINE:
        cap.value = 0;
        break;
    default:
        cap.value = 0;
        copy_to_user((uintptr_t)user_cap, &cap, sizeof(cap));
        return -22;
    }

    if (!copy_to_user((uintptr_t)user_cap, &cap, sizeof(cap)))
        return -14;

    return 0;
}

static int drm_ioctl_get_resources(struct drm_mode_card_res *user_res) {
    if (!user_res)
        return -22;

    struct drm_mode_card_res res;
    if (!copy_from_user(&res, (uintptr_t)user_res, sizeof(res)))
        return -14;

    res.min_width = 320;
    res.max_width = g_virtual ? 3840 : (g_mode_count ? g_modes[0].hdisplay : 0);
    res.min_height = 200;
    res.max_height = g_virtual ? 2160 : (g_mode_count ? g_modes[0].vdisplay : 0);

    uint32_t ids[DRM_MAX_FBS], count = 0;
    spinlock_acquire(&g_drm_lock);
    for (size_t i = 0; i < DRM_MAX_FBS; i++)
        if (g_framebuffers[i].allocated) ids[count++] = g_framebuffers[i].fb_id;
    spinlock_release(&g_drm_lock);
    if ((res.count_connectors && !copy_to_user(res.connector_id_ptr, &g_connector.connector_id, 4)) ||
        (res.count_encoders && !copy_to_user(res.encoder_id_ptr, &g_encoder.encoder_id, 4)) ||
        (res.count_crtcs && !copy_to_user(res.crtc_id_ptr, &g_crtc.crtc_id, 4)) ||
        (count && res.count_fbs >= count && !copy_to_user(res.fb_id_ptr, ids, count * sizeof(*ids)))) return -14;
    res.count_fbs = count;
    res.count_connectors = res.count_encoders = res.count_crtcs = 1;

    if (!copy_to_user((uintptr_t)user_res, &res, sizeof(res)))
        return -14;

    return 0;
}

static int connector_properties(uint32_t *count, uintptr_t ids, uintptr_t values) {
    uint32_t capacity = *count;
    uint32_t props[] = {dpms_id, edid_id};
    uint64_t data[] = {g_dpms, edid_blob_id()};
    *count = g_virtual ? 2 : dpms_available();
    if (*count && capacity >= *count && (!copy_to_user(ids, props, *count * sizeof(props[0])) ||
                                        !copy_to_user(values, data, *count * sizeof(data[0])))) return -14;
    return 0;
}

static int drm_ioctl_get_connector(struct drm_mode_get_connector *user_conn) {
    if (!user_conn)
        return -22;

    struct drm_mode_get_connector conn;
    if (!copy_from_user(&conn, (uintptr_t)user_conn, sizeof(conn)))
        return -14;

    if (conn.connector_id != g_connector.connector_id) return -22;
    if (conn.count_encoders && !copy_to_user(conn.encoders_ptr, &g_encoder.encoder_id, sizeof(uint32_t))) return -14;
    if (g_mode_count && conn.count_modes >= g_mode_count && !copy_to_user(conn.modes_ptr, g_modes,
                                                          g_mode_count * sizeof(g_modes[0]))) return -14;
    conn.connector_type = g_connector.connector_type;
    conn.connector_type_id = 1;
    conn.connection = g_connector.connection;
    conn.mm_width = g_connector.mm_width;
    conn.mm_height = g_connector.mm_height;
    conn.subpixel = 0;

    conn.count_encoders = 1;
    conn.count_modes = g_mode_count;
    int ret = connector_properties(&conn.count_props, conn.props_ptr, conn.prop_values_ptr);
    if (ret) return ret;
    conn.encoder_id = g_crtc.mode_valid && conn.connection == DRM_MODE_CONNECTED ? g_connector.encoder_id : 0;

    if (!copy_to_user((uintptr_t)user_conn, &conn, sizeof(conn)))
        return -14;

    return 0;
}

static int drm_ioctl_get_encoder(struct drm_mode_get_encoder *user_enc) {
    if (!user_enc)
        return -22;

    struct drm_mode_get_encoder enc;
    if (!copy_from_user(&enc, (uintptr_t)user_enc, sizeof(enc)))
        return -14;

    if (enc.encoder_id != g_encoder.encoder_id) return -22;
    enc.encoder_type = g_encoder.encoder_type;
    enc.crtc_id = g_crtc.mode_valid && g_connector.connection == DRM_MODE_CONNECTED ? g_encoder.crtc_id : 0;
    enc.possible_crtcs = g_encoder.possible_crtcs;
    enc.possible_clones = 0;

    if (!copy_to_user((uintptr_t)user_enc, &enc, sizeof(enc)))
        return -14;

    return 0;
}

static int drm_ioctl_get_crtc(struct drm_mode_crtc *user_crtc) {
    if (!user_crtc)
        return -22;

    struct drm_mode_crtc crtc;
    if (!copy_from_user(&crtc, (uintptr_t)user_crtc, sizeof(crtc)))
        return -14;

    if (crtc.crtc_id != g_crtc.crtc_id) return -22;
    spinlock_acquire(&g_drm_lock);
    crtc.fb_id = g_crtc.fb_id;
    crtc.x = g_crtc.x;
    crtc.y = g_crtc.y;
    crtc.gamma_size = 0;
    crtc.mode_valid = g_crtc.mode_valid ? 1 : 0;
    crtc.mode = g_crtc.mode;
    spinlock_release(&g_drm_lock);

    if (!copy_to_user((uintptr_t)user_crtc, &crtc, sizeof(crtc)))
        return -14;

    return 0;
}

static void clear_crtc(void) {
    g_shadow_view = false;
    g_crtc.fb_id = g_crtc.x = g_crtc.y = 0;
    g_crtc.mode_valid = false;
    g_crtc.mode = (struct drm_mode_modeinfo){0};
    g_generation = 0;
}

static int disable_crtc(void) {
    if (g_intel && i915_blank()) return -5;
    if (g_virtual && virtio_gpu_disable(0)) return -5;
    g_dpms = DRM_MODE_DPMS_OFF;
    spinlock_acquire(&g_drm_lock);
    clear_crtc();
    spinlock_release(&g_drm_lock);
    if (g_virtual) rebuild_virtual_modes();
    reset_timeline();
    return 0;
}

static bool viewport_valid(const drm_fb_t *fb, const drm_dumb_bo_t *bo, const drm_crtc_state_t *state) {
    return state->mode_valid && drm_bo_matches_fb(fb, bo) && state->x <= fb->width && state->y <= fb->height &&
           state->mode.hdisplay <= fb->width - state->x && state->mode.vdisplay <= fb->height - state->y &&
           (g_virtual || (g_shadow_view && state->x == g_crtc.x && state->y == g_crtc.y) ||
            (!state->x && !state->y));
}

/* KMS ownership spans validation, device completion and publication. RMFB
 * and last close cannot invalidate the source while the queue sleeps. */
static drm_dumb_bo_t *pin_crtc_fb(file_descriptor_t *file, const drm_fb_t *fb, const drm_crtc_state_t *state) {
    if (!fb || fb->owner != file) return NULL;
    spinlock_acquire(&g_drm_lock);
    drm_dumb_bo_t *bo = drm_find_bo(fb->bo_handle);
    if (viewport_valid(fb, bo, state)) ++bo->refcount;
    else bo = NULL;
    spinlock_release(&g_drm_lock);
    return bo;
}

/* A PRIME importer can have a different client lock from the producer.
 * The caller pins the BO through a framebuffer or a serialized handle. */
static int virgl_drain_bo(drm_dumb_bo_t *bo) {
    spinlock_acquire(&g_drm_lock);
    while (bo->pending_jobs) {
        wait_node_t waiter;
        wait_queue_prepare(&g_sync_wait, &waiter, NULL);
        spinlock_release(&g_drm_lock);
        wait_queue_commit_timeout(&g_sync_wait, &waiter, 0, false);
        spinlock_acquire(&g_drm_lock);
    }
    int ret = bo->job_error;
    spinlock_release(&g_drm_lock);
    return ret;
}

static int present_virgl(drm_client_t *c, drm_dumb_bo_t *bo, size_t stride, virtio_gpu_rect_t view,
                         const virtio_gpu_rect_t *damage, uint64_t expected, uint64_t *generation) {
    if (!g_virtual || !virtio_gpu_has_virgl() || !bo->hw_res_handle) return -5;
    int drained = virgl_drain_bo(bo);
    if (drained) return drained;
    virgl_lock(c);
    /* A pinned FB can outlive GEM_CLOSE. Borrow the attachment only for
     * readback, keeping handle changes serialized through device completion. */
    bool temporary = !c->handles[bo - g_dumb_buffers];
    int ret = temporary ? virtio_gpu_context_resource(c->ctx_id, bo->hw_res_handle, true) : 0;
    if (!ret) {
        if (damage)
            ret = virtio_gpu_present_damage(bo->kernel_virt, stride, bo->size, view, *damage,
                                            c->ctx_id, bo->hw_res_handle, expected);
        else
            ret = virtio_gpu_present(bo->kernel_virt, stride, bo->size, view, c->ctx_id, bo->hw_res_handle,
                                     &g_output, expected, generation);
        if (temporary) {
            int detached = virtio_gpu_context_resource(c->ctx_id, bo->hw_res_handle, false);
            /* A completed surface swap must still publish its new generation. */
            if (damage && !ret) ret = detached;
        }
    }
    virgl_unlock(c);
    return ret;
}

static int commit_crtc(file_descriptor_t *file, const drm_crtc_state_t *state, bool flip,
                       i915_latch_t *completion) {
    drm_fb_t *fb = drm_find_fb(state->fb_id);
    drm_dumb_bo_t *bo = pin_crtc_fb(file, fb, state);
    if (!bo) return -22;
    size_t stride = fb->pitch / 4;
    const uint32_t *src = (const uint32_t *)bo->kernel_virt + state->y * stride + state->x;
    uint32_t w = state->mode.hdisplay, h = state->mode.vdisplay;
    uint64_t generation = 0;
    int ret = 0;
    bool dma_pending = false;
    if (g_virtual || bo->is_3d) {
        virtio_gpu_rect_t view = {state->x, state->y, w, h};
        uint64_t expected = flip ? g_generation : 0;
        ret = bo->is_3d ? present_virgl(client(file), bo, stride, view, NULL, expected, &generation)
                        : virtio_gpu_present(bo->kernel_virt, stride, bo->size, view, 0, 0,
                                             &g_output, expected, &generation);
    } else if (g_intel) {
        i915_device_t *dev = i915_get_device();
        bool was_wedged = dev->bcs.wedged;
        ret = i915_present(bo->i915_gtt_offset, fb->pitch, completion);
        /* Only a newly timed-out read can outlive this operation. The
         * plane itself always scans driver-owned memory, even on rollback. */
        dma_pending = !was_wedged && dev->bcs.wedged &&
                      __atomic_load_n(&dev->bcs.reading, __ATOMIC_ACQUIRE) == bo->i915_gtt_offset;
    } else if (!framebuffer_is_available() || (!(flip && g_shadow_view) &&
               (state->x || state->y || w > fb_get_width() || h > fb_get_height()))) {
        ret = -5;
    } else if (!bo->is_direct_vram) {
        ret = drm_blit_to_screen(src, stride, 0, 0, w, h);
    }
    spinlock_acquire(&g_drm_lock);
    if (!ret) {
        g_crtc = *state;
        if (!flip) g_shadow_view = false;
        g_dpms = DRM_MODE_DPMS_ON;
        g_generation = generation;
        g_master = file;
    }
    if (!dma_pending) drm_bo_unref_locked(bo);
    spinlock_release(&g_drm_lock);
    if (!ret && !flip) {
        if (g_virtual) rebuild_virtual_modes();
        reset_timeline();
    }
    if (!ret) fb_set_graphics_mode(true);
    return ret;
}

static int drm_ioctl_set_crtc(file_descriptor_t *file, struct drm_mode_crtc *user) {
    struct drm_mode_crtc c;
    if (!copy_from_user(&c, (uintptr_t)user, sizeof(c))) return -14;
    if (c.crtc_id != g_crtc.crtc_id) return -22;
    if (!c.mode_valid) {
        if (c.fb_id || c.count_connectors || c.x || c.y) return -22;
        return disable_crtc();
    }
    if (c.mode_valid != 1 || c.count_connectors != 1 || !c.fb_id) return -22;
    uint32_t connector;
    if (!copy_from_user(&connector, c.set_connectors_ptr, sizeof(connector))) return -14;
    const struct drm_mode_modeinfo *mode = lookup_mode(&c.mode);
    if (!mode || connector != g_connector.connector_id) return -22;
    drm_crtc_state_t state = { c.crtc_id, c.fb_id, c.x, c.y, true, *mode };
    return commit_crtc(file, &state, false, NULL);
}

static int drm_ioctl_create_dumb(file_descriptor_t *file, struct drm_mode_create_dumb *user_req) {
    if (!user_req)
        return -22;

    struct drm_mode_create_dumb req;
    if (!copy_from_user(&req, (uintptr_t)user_req, sizeof(req)))
        return -14;

    if (!req.width || !req.height || req.width > 16384 || req.height > 16384 || req.bpp > 64)
        return -22;

    if (req.bpp == 0)
        req.bpp = 32;

    uint32_t pitch = ALIGN_UP(req.width * ((req.bpp + 7) / 8), 64);
    size_t size = ALIGN_UP((size_t)pitch * req.height, PAGE_SIZE);
    size_t num_pages = size / PAGE_SIZE;

    spinlock_acquire(&g_drm_lock);

    drm_dumb_bo_t *bo = NULL;
    for (size_t i = 0; i < DRM_MAX_DUMB_BUFFERS; i++) {
        if (!g_dumb_buffers[i].allocated) {
            bo = &g_dumb_buffers[i];
            break;
        }
    }

    if (!bo) {
        spinlock_release(&g_drm_lock);
        return -12; /* ENOMEM */
    }

    struct limine_framebuffer *lfb = fb_get_limine();
    bool is_direct = false;
    uintptr_t phys = 0;
    void *virt = NULL;

    bool direct_already_claimed = false;
    for (size_t i = 0; i < DRM_MAX_DUMB_BUFFERS; i++) {
        if (g_dumb_buffers[i].allocated && g_dumb_buffers[i].is_direct_vram) {
            direct_already_claimed = true;
            break;
        }
    }

    if (!i915_is_active() && !virtio_gpu_is_active() && !direct_already_claimed && lfb && lfb->address && req.width == fb_get_width() && req.height == fb_get_height()) {
        uintptr_t fb_virt = (uintptr_t)lfb->address;
        uintptr_t fb_phys = vmm_virt_to_phys(&g_kernel_pagemap, fb_virt);
        if (!fb_phys) {
            fb_phys = VIRT_TO_PHYS(fb_virt);
        }
        phys = fb_phys;
        virt = (void *)fb_virt;
        pitch = (uint32_t)lfb->pitch;
        size = ALIGN_UP((size_t)pitch * req.height, PAGE_SIZE);
        num_pages = size / PAGE_SIZE;
        is_direct = true;
    } else {
        phys = (uintptr_t)pmm_alloc_pages(num_pages);
        if (!phys) {
            spinlock_release(&g_drm_lock);
            return -12; /* ENOMEM */
        }
        virt = (void *)PHYS_TO_VIRT(phys);
        memset(virt, 0, size);
    }

    bo->handle = g_next_bo_handle++;
    bo->width = req.width;
    bo->height = req.height;
    bo->bpp = req.bpp;
    bo->pitch = pitch;
    bo->size = size;
    bo->num_pages = num_pages;
    bo->phys_pages = (uintptr_t *)kmalloc(sizeof(uintptr_t) * num_pages);
    if (!bo->phys_pages) {
        if (!is_direct) pmm_free_pages(phys, num_pages);
        memset(bo, 0, sizeof(*bo));
        spinlock_release(&g_drm_lock);
        return -12;
    }
    for (size_t i = 0; i < num_pages; i++) {
        bo->phys_pages[i] = phys + i * PAGE_SIZE;
    }
    bo->kernel_virt = virt;
    bo->mmap_offset = ((uint64_t)bo->handle) << 12;
    bo->refcount = 1;
    bo->allocated = true;
    bo->is_direct_vram = is_direct;

    if (i915_is_active()) {
        i915_device_t *idev = i915_get_device();
        int64_t off = i915_gtt_alloc(idev, size, 256 * 1024);
        if (off < 0 || i915_gtt_bind_pages(idev, off, bo->phys_pages, num_pages, I915_CACHE_NONE) ||
            i915_gem_register_dumb_bo(idev, bo->handle, size, bo->phys_pages, num_pages,
                                      virt, off, bo->mmap_offset, I915_CACHE_NONE)) {
            if (off >= 0) {
                i915_gtt_unbind(idev, off, num_pages);
                i915_gtt_free(idev, off, size);
            }
            drm_bo_unref_locked(bo);
            spinlock_release(&g_drm_lock);
            return -12;
        }
        bo->i915_gtt_offset = off;
    }

    req.handle = bo->handle;
    req.pitch = pitch;
    req.size = size;
    if (!copy_to_user((uintptr_t)user_req, &req, sizeof(req))) {
        drm_bo_unref_locked(bo);
        spinlock_release(&g_drm_lock);
        return -14;
    }
    client(file)->handles[bo - g_dumb_buffers] = true;
    spinlock_release(&g_drm_lock);

    return 0;
}

static int drm_ioctl_map_dumb(drm_client_t *c, struct drm_mode_map_dumb *user_req) {
    if (!user_req)
        return -22;

    struct drm_mode_map_dumb req;
    if (!copy_from_user(&req, (uintptr_t)user_req, sizeof(req)))
        return -14;

    if (req.handle == 0)
        return -22;

    spinlock_acquire(&g_drm_lock);
    drm_dumb_bo_t *bo = client_bo(c, req.handle);
    if (!bo) {
        spinlock_release(&g_drm_lock);
        return -22;
    }

    req.offset = bo->mmap_offset;
    spinlock_release(&g_drm_lock);

    if (!copy_to_user((uintptr_t)user_req, &req, sizeof(req)))
        return -14;

    return 0;
}

static int drm_bo_unref_locked(drm_dumb_bo_t *bo) {
    if (!bo || !bo->allocated || bo->refcount <= 0)
        return -22;

    bo->refcount--;
    if (bo->refcount <= 0) {
        if (bo->is_3d) {
            /* Hide the last handle but keep the slot and DMA reserved until
             * the device has acknowledged UNREF or a reset. */
            bo->handle = 0;
            spinlock_release(&g_drm_lock);
            bool released = virtio_gpu_unref_resource(bo->hw_res_handle);
            spinlock_acquire(&g_drm_lock);
            if (!released) return -5;
        }
        if (bo->is_gem_wrapper) {
            if (bo->i915_gtt_offset) {
                i915_device_t *idev = i915_get_device();
                if (idev) {
                    i915_gem_destroy(idev, bo->handle);
                }
            }
            memset(bo, 0, sizeof(drm_dumb_bo_t));
            return 0;
        }

        if (bo->i915_gtt_offset) {
            i915_device_t *idev = i915_get_device();
            if (idev) {
                i915_gtt_unbind(idev, bo->i915_gtt_offset, bo->num_pages);
                i915_gtt_free(idev, bo->i915_gtt_offset, bo->size);
                i915_gem_unregister_dumb_bo(idev, bo->handle);
            }
            bo->i915_gtt_offset = 0;
        }
        if (bo->phys_pages) {
            if (!bo->is_direct_vram && bo->phys_pages[0]) {
                pmm_free_pages(bo->phys_pages[0], bo->num_pages);
            }
            kfree(bo->phys_pages);
        }
        memset(bo, 0, sizeof(drm_dumb_bo_t));
    }
    return 0;
}

static int close_handle(file_descriptor_t *file, uint32_t handle) {
    spinlock_acquire(&g_drm_lock);
    drm_dumb_bo_t *bo = drm_find_bo(handle);
    if (!bo || !client(file)->handles[bo - g_dumb_buffers]) {
        spinlock_release(&g_drm_lock);
        return -22;
    }
    if (bo->is_3d && virtio_gpu_has_virgl()) {
        spinlock_release(&g_drm_lock);
        int error = virtio_gpu_context_resource(client(file)->ctx_id, bo->hw_res_handle, false);
        if (error) return error;
        spinlock_acquire(&g_drm_lock);
    }
    client(file)->handles[bo - g_dumb_buffers] = false;
    int ret = drm_bo_unref_locked(bo);
    spinlock_release(&g_drm_lock);
    return ret;
}

static void remove_fb_locked(drm_fb_t *fb);

static int drm_ioctl_add_fb(file_descriptor_t *file, struct drm_mode_fb_cmd *user_cmd) {
    if (!user_cmd)
        return -22;

    struct drm_mode_fb_cmd cmd;
    if (!copy_from_user(&cmd, (uintptr_t)user_cmd, sizeof(cmd)))
        return -14;

    if (cmd.handle == 0)
        return -22;

    spinlock_acquire(&g_drm_lock);
    drm_dumb_bo_t *bo = client_bo(client(file), cmd.handle);
    if (!bo) {
        spinlock_release(&g_drm_lock);
        return -22;
    }

    drm_fb_t *fb = NULL;
    for (size_t i = 0; i < DRM_MAX_FBS; i++) {
        if (!g_framebuffers[i].allocated) {
            fb = &g_framebuffers[i];
            break;
        }
    }

    if (!fb) {
        spinlock_release(&g_drm_lock);
        return -12;
    }

    fb->fb_id = g_next_fb_id++;
    fb->width = cmd.width;
    fb->height = cmd.height;
    fb->pitch = cmd.pitch;
    fb->bpp = cmd.bpp;
    fb->depth = cmd.depth;
    fb->pixel_format = 0;
    fb->bo_handle = cmd.handle;
    fb->owner = file;
    bo->refcount++;
    fb->allocated = true;

    if (bo->width == 0) bo->width = cmd.width;
    if (bo->height == 0) bo->height = cmd.height;
    if (bo->pitch == 0) bo->pitch = cmd.pitch;
    if (bo->bpp == 0) bo->bpp = cmd.bpp;
    if (bo->is_gem_wrapper && i915_is_active()) {
        i915_device_t *idev = i915_get_device();
        if (idev) {
            i915_gem_bo_t *gbo = i915_gem_find(idev, bo->handle);
            if (gbo && !gbo->stride) gbo->stride = bo->pitch;
        }
    }

    cmd.fb_id = fb->fb_id;
    if (!copy_to_user((uintptr_t)user_cmd, &cmd, sizeof(cmd))) {
        remove_fb_locked(fb);
        spinlock_release(&g_drm_lock);
        return -14;
    }
    spinlock_release(&g_drm_lock);

    return 0;
}

static int drm_ioctl_add_fb2(file_descriptor_t *file, struct drm_mode_fb_cmd2 *user_cmd) {
    if (!user_cmd)
        return -22;

    struct drm_mode_fb_cmd2 cmd;
    if (!copy_from_user(&cmd, (uintptr_t)user_cmd, sizeof(cmd)))
        return -14;

    if (!cmd.handles[0] || !cmd.width || !cmd.height || !cmd.pitches[0] || cmd.offsets[0] ||
        cmd.modifier[0] || cmd.handles[1] || cmd.handles[2] || cmd.handles[3] || (cmd.flags & ~2U) ||
        (cmd.pixel_format != DRM_FORMAT_XRGB8888 && cmd.pixel_format != DRM_FORMAT_ARGB8888))
        return -22;

    uint32_t handle = cmd.handles[0];
    uint32_t pitch = cmd.pitches[0];
    uint32_t pixel_format = cmd.pixel_format;

    uint32_t bpp = 32;
    uint32_t depth = pixel_format == DRM_FORMAT_ARGB8888 ? 32 : 24;

    spinlock_acquire(&g_drm_lock);
    drm_dumb_bo_t *bo = client_bo(client(file), handle);
    if (!bo) {
        spinlock_release(&g_drm_lock);
        return -22;
    }

    drm_fb_t *fb = NULL;
    for (size_t i = 0; i < DRM_MAX_FBS; i++) {
        if (!g_framebuffers[i].allocated) {
            fb = &g_framebuffers[i];
            break;
        }
    }

    if (!fb) {
        spinlock_release(&g_drm_lock);
        return -12;
    }

    fb->fb_id = g_next_fb_id++;
    fb->width = cmd.width;
    fb->height = cmd.height;
    fb->pitch = pitch;
    fb->bpp = bpp;
    fb->depth = depth;
    fb->pixel_format = pixel_format;
    fb->bo_handle = handle;
    fb->owner = file;
    bo->refcount++;
    fb->allocated = true;

    if (bo->width == 0) bo->width = cmd.width;
    if (bo->height == 0) bo->height = cmd.height;
    if (bo->pitch == 0) bo->pitch = pitch;
    if (bo->bpp == 0) bo->bpp = bpp;
    if (bo->is_gem_wrapper && i915_is_active()) {
        i915_device_t *idev = i915_get_device();
        if (idev) {
            i915_gem_bo_t *gbo = i915_gem_find(idev, bo->handle);
            if (gbo && !gbo->stride) gbo->stride = bo->pitch;
        }
    }

    cmd.fb_id = fb->fb_id;
    if (!copy_to_user((uintptr_t)user_cmd, &cmd, sizeof(cmd))) {
        remove_fb_locked(fb);
        spinlock_release(&g_drm_lock);
        return -14;
    }
    spinlock_release(&g_drm_lock);

    return 0;
}

static void remove_fb_locked(drm_fb_t *fb) {
    if (g_crtc.fb_id == fb->fb_id) clear_crtc();
    drm_bo_unref_locked(drm_find_bo(fb->bo_handle));
    memset(fb, 0, sizeof(*fb));
}

static int drm_ioctl_rm_fb(file_descriptor_t *file, uint32_t *user) {
    uint32_t id;
    if (!copy_from_user(&id, (uintptr_t)user, sizeof(id))) return -14;
    drm_fb_t *fb = drm_find_fb(id);
    if (!fb || fb->owner != file) return -22;
    if (fb == g_queued_fb && id != g_crtc.fb_id) return -16;
    if (id == g_crtc.fb_id && disable_crtc()) return -5;
    spinlock_acquire(&g_drm_lock);
    remove_fb_locked(fb);
    spinlock_release(&g_drm_lock);
    return 0;
}

static int drm_ioctl_dirty_fb(file_descriptor_t *file, struct drm_mode_fb_dirty_cmd *user) {
    struct drm_mode_fb_dirty_cmd d;
    if (!copy_from_user(&d, (uintptr_t)user, sizeof(d))) return -14;
    if (d.num_clips > 4096 || d.flags) return -22;
    drm_fb_t *fb = drm_find_fb(d.fb_id);
    /* Xorg probes before the first modeset, when the front buffer ID can
     * still be zero. Match KMS lookup semantics: EINVAL would tell the
     * modesetting driver to disable damage updates for the whole session. */
    if (!fb || fb->owner != file) return -2; /* ENOENT */
    uint32_t left = 0, top = 0, right = fb->width, bottom = fb->height;
    if (d.num_clips) {
        left = fb->width;
        top = fb->height;
        right = bottom = 0;
        for (uint32_t i = 0; i < d.num_clips;) {
            struct drm_clip_rect clips[32];
            uint32_t n = MIN(32U, d.num_clips - i);
            if (d.clips_ptr > USER_ADDR_MAX || !copy_from_user(clips, d.clips_ptr + i * sizeof(*clips),
                                                               n * sizeof(*clips))) return -14;
            for (uint32_t j = 0; j < n; ++j) {
                if (clips[j].x1 >= clips[j].x2 || clips[j].y1 >= clips[j].y2) continue;
                left = MIN(left, clips[j].x1);
                top = MIN(top, clips[j].y1);
                right = MAX(right, clips[j].x2);
                bottom = MAX(bottom, clips[j].y2);
            }
            i += n;
        }
    }
    /* Xorg probes DIRTYFB before its first modeset. Non-visible buffers
     * already contain the updated pixels and need no scanout damage. */
    /* Resume snapshots the whole BO, including writes made while blanked. */
    if (!g_crtc.mode_valid || d.fb_id != g_crtc.fb_id || g_dpms == DRM_MODE_DPMS_OFF) return 0;
    left = MAX(left, g_crtc.x);
    top = MAX(top, g_crtc.y);
    right = MIN(right, g_crtc.x + g_crtc.mode.hdisplay);
    bottom = MIN(bottom, g_crtc.y + g_crtc.mode.vdisplay);
    if (left >= right || top >= bottom) return 0;
    drm_dumb_bo_t *bo = pin_crtc_fb(file, fb, &g_crtc);
    if (!bo) return -22;
    size_t stride = fb->pitch / 4;
    const uint32_t *src = (const uint32_t *)bo->kernel_virt + g_crtc.y * stride + g_crtc.x;
    int ret = 0;
    if (bo->is_3d) {
        virtio_gpu_rect_t view = {g_crtc.x, g_crtc.y, g_crtc.mode.hdisplay, g_crtc.mode.vdisplay};
        virtio_gpu_rect_t damage = {left - view.x, top - view.y, right - left, bottom - top};
        ret = present_virgl(client(file), bo, stride, view, &damage, g_generation, NULL);
    } else if (g_intel) {
        ret = i915_damage(bo->i915_gtt_offset, fb->pitch, left, top, right - left, bottom - top);
    } else if (!bo->is_direct_vram) {
        ret = drm_blit_to_screen(src, stride, left - g_crtc.x, top - g_crtc.y, right - left, bottom - top);
    }
    spinlock_acquire(&g_drm_lock);
    drm_bo_unref_locked(bo);
    spinlock_release(&g_drm_lock);
    return ret;
}

static void retire_flip(void) {
    g_flip_target = 0;
    g_queued_fb = NULL;
    if (!g_flip_pin) return;
    spinlock_acquire(&g_drm_lock);
    drm_bo_unref_locked(g_flip_pin);
    g_flip_pin = NULL;
    spinlock_release(&g_drm_lock);
}

/* KMS protects both the pending list and the worker's use of each client.
 * Unlink before notifying readers or dropping the final file reference. */
static void unlink_pending(drm_client_t **link) {
    drm_client_t *c = *link;
    *link = c->next;
    c->next = NULL;
    c->reserved = 0;
}

static void notify_cancelled(drm_client_t *c) {
    spinlock_acquire(&g_drm_lock);
    c->cancelled = true;
    ++c->cancel_generation;
    spinlock_release(&g_drm_lock);
    wait_queue_wake_all(&c->readers);
    vfs_poll_notify(c->node, POLLERR);
}

static void reset_timeline(void) {
    ++g_epoch;
    retire_flip();
    while (g_pending) {
        drm_client_t *c = g_pending;
        unlink_pending(&g_pending);
        notify_cancelled(c);
    }
    const struct drm_mode_modeinfo *m = &g_crtc.mode;
    bool running = g_crtc.mode_valid && g_connector.connection == DRM_MODE_CONNECTED;
    uint32_t frame;
    bool hw = running && g_intel && g_dpms == DRM_MODE_DPMS_ON && i915_display_frame(&frame);
    scanout_clock_start(&g_clock, rtc_get_monotonic_ns(), running ? m->clock : 0,
                        m->htotal, m->vtotal, hw ? &frame : NULL);
    wait_queue_wake_all(&g_modeset);
}

/* Publish the whole due prefix atomically. A reader awakened by this sample
 * can drain all its completions, including across a FIFO wrap. Immediate
 * submissions supply their own timestamp and already have a final target. */
static void complete_events(drm_client_t *c, const drm_pending_t *events, size_t count,
                            uint64_t timestamp, bool sampled) {
    spinlock_acquire(&g_drm_lock);
    drm_event_queue_t *q = &c->queue;
    for (size_t i = 0; i < count; ++i) {
        uint64_t target = events[i].target, ns = timestamp;
        if (sampled) {
            /* Hardware has no timestamp for skipped frame edges. */
            if (g_clock.hardware) target = g_clock.sequence;
            else ns -= (g_clock.sequence - target) * g_clock.period_ns;
        }
        drm_event_record_t *record = &q->events[q->tail];
        if (events[i].type == DRM_EVENT_CRTC_SEQUENCE) {
            record->sequence = (struct drm_event_crtc_sequence){
                .base = { DRM_EVENT_CRTC_SEQUENCE, sizeof(record->sequence) },
                .user_data = events[i].data, .time_ns = ns, .sequence = target
            };
        } else {
            record->vblank = (struct drm_event_vblank){
                .base = { events[i].type, sizeof(record->vblank) }, .user_data = events[i].data,
                .tv_sec = ns / 1000000000, .tv_usec = ns % 1000000000 / 1000,
                .sequence = (uint32_t)target, .crtc_id = g_crtc.crtc_id
            };
        }
        q->tail = (q->tail + 1) % DRM_MAX_EVENTS;
    }
    q->count += count;
    bool readable = !c->reading;
    if (!readable) c->notify_after_read = true;
    spinlock_release(&g_drm_lock);
    if (readable) {
        wait_queue_wake_all(&c->readers);
        vfs_poll_notify(c->node, POLLIN | POLLRDNORM);
    }
}

static bool intel_clock_active(void) {
    return g_intel && g_crtc.mode_valid && g_clock.period_ns && g_dpms == DRM_MODE_DPMS_ON &&
           g_connector.connection == DRM_MODE_CONNECTED && i915_is_active();
}

static uint64_t sample_timeline(void) {
    uint64_t now = rtc_get_monotonic_ns();
    uint32_t frame;
    bool hw = intel_clock_active() && (g_clock.hardware || now >= g_clock.probe_ns) &&
              i915_display_frame(&frame);
    return scanout_clock_sample(&g_clock, hw ? rtc_get_monotonic_ns() : now, hw ? &frame : NULL);
}

/* Only one flip may be outstanding. Resolve its reservation after the fence,
 * preserving unrelated vblank/sequence requests even on a failed swap. */
static uint64_t present_queued_fb(void) {
    file_descriptor_t *file = g_queued_fb->owner;
    drm_client_t *c = client(file);
    drm_crtc_state_t state = g_crtc;
    state.fb_id = g_queued_fb->fb_id;
    i915_latch_t latch;
    int ret = g_intel && !g_clock.hardware ? -5 :
              commit_crtc(file, &state, true, g_intel ? &latch : NULL);
    uint64_t delay;
    if (g_intel && !ret) {
        /* Use the sample taken at SURFLIVE confirmation, not a later poll
         * or the requested MSC. A discontinuity cannot prove completion. */
        delay = scanout_clock_sample(&g_clock, latch.timestamp_ns, &latch.frame);
        if (!g_clock.hardware || g_clock.sequence < g_flip_target) ret = -5;
    } else if (g_intel && g_clock.hardware) {
        /* A failed latch is not a new counter baseline. */
        delay = scanout_clock_sample(&g_clock, rtc_get_monotonic_ns(), NULL);
    } else {
        delay = sample_timeline();
    }
    for (size_t i = 0; i < c->reserved; ++i) {
        drm_pending_t ev = c->pending[i];
        if (ev.type != DRM_EVENT_FLIP_COMPLETE) continue;
        if (ret) {
            --c->reserved;
            memmove(c->pending + i, c->pending + i + 1, (c->reserved - i) * sizeof(ev));
        } else {
            /* A late worker or slow upload must not backdate presentation. */
            ev.target = g_clock.sequence;
            while (i + 1 < c->reserved && c->pending[i + 1].target < ev.target) {
                c->pending[i] = c->pending[i + 1];
                ++i;
            }
            c->pending[i] = ev;
        }
        break;
    }
    if (ret) notify_cancelled(c);
    return delay;
}

static void publish_due_events(void) {
    for (drm_client_t **link = &g_pending; *link;) {
        drm_client_t *c = *link;
        size_t n = 0;
        while (n < c->reserved && c->pending[n].target <= g_clock.sequence) ++n;
        if (n) complete_events(c, c->pending, n, g_clock.timestamp_ns, true);
        c->reserved -= n;
        if (c->reserved) {
            if (n) memmove(c->pending, c->pending + n, c->reserved * sizeof(*c->pending));
            link = &c->next;
        } else {
            unlink_pending(link);
        }
    }
}

static uint64_t service_timeline(void) {
    uint64_t delay = sample_timeline();
    /* IVB must prepare and arm the back buffer BEFORE the requested edge.
     * The driver waits for the latch; VirtIO still submits at the deadline. */
    if (g_flip_target && ((g_intel && g_queued_fb) || g_clock.sequence >= g_flip_target)) {
        if (g_queued_fb) delay = present_queued_fb();
        retire_flip();
        refresh_backend();
    }
    publish_due_events();
    return (delay + 999999) / 1000000;
}

static bool recovering_clock(void) {
    return g_master && intel_clock_active() && !g_clock.hardware;
}

static void presentation_worker(void) {
    for (;;) {
        wait_node_t waiter;
        kms_lock();
        refresh_backend();
        uint64_t delay = service_timeline();
        bool active = g_pending || g_flip_target || recovering_clock();
        wait_queue_prepare(&g_work, &waiter, NULL);
        kms_unlock();
        wait_queue_commit_timeout(&g_work, &waiter, delay, active);
    }
}

/* KMS serializes all producers through submission, including the device
 * fence. A failed transaction therefore consumes no slot or buffer pin. */
static bool ensure_presentation_worker(void) {
    if (!g_worker) g_worker = thread_create(process_get_by_pid(0), presentation_worker, false);
    return g_worker != NULL;
}

static int prepare_submission(drm_client_t *c, bool event, bool deferred) {
    if (event) {
        spinlock_acquire(&g_drm_lock);
        bool full = c->queue.count + c->reserved >= DRM_MAX_EVENTS;
        spinlock_release(&g_drm_lock);
        if (full) return -16;
    }
    if (deferred && !ensure_presentation_worker()) return -12;
    return 0;
}

static void schedule_event(file_descriptor_t *file, drm_pending_t event) {
    drm_client_t *c = client(file);
    if (event.target <= g_clock.sequence) {
        uint64_t ns = event.type == DRM_EVENT_FLIP_COMPLETE && !g_intel ?
                      rtc_get_monotonic_ns() : g_clock.timestamp_ns;
        complete_events(c, &event, 1, ns, false);
        return;
    }
    if (!c->reserved) {
        c->next = g_pending;
        g_pending = c;
    }
    size_t i = c->reserved++;
    while (i && c->pending[i - 1].target > event.target) {
        c->pending[i] = c->pending[i - 1];
        --i;
    }
    c->pending[i] = event;
    wait_queue_wake_one(&g_work);
}

static int drm_ioctl_page_flip(file_descriptor_t *file, void *user) {
    struct drm_mode_crtc_page_flip_target flip;
    _Static_assert(sizeof(flip) == sizeof(struct drm_mode_crtc_page_flip), "page flip ABI");
    if (!copy_from_user(&flip, (uintptr_t)user, sizeof(flip))) return -14;
    uint32_t target = flip.flags & DRM_MODE_PAGE_FLIP_TARGET;
    if (!g_crtc.mode_valid || !g_crtc.fb_id || flip.crtc_id != g_crtc.crtc_id ||
        (flip.flags & ~DRM_MODE_PAGE_FLIP_FLAGS) || (!target && flip.sequence) ||
        target == DRM_MODE_PAGE_FLIP_TARGET ||
        (target && (!g_clock.period_ns || (flip.flags & DRM_MODE_PAGE_FLIP_ASYNC)))) return -22;
    if (g_dpms == DRM_MODE_DPMS_OFF || (g_intel && g_flip_target)) return -16;
    bool event = flip.flags & DRM_MODE_PAGE_FLIP_EVENT;
    /* IVB commits already waited for the actual surface and frame edge. */
    bool sync = !g_intel && !(flip.flags & DRM_MODE_PAGE_FLIP_ASYNC);
    service_timeline();
    if (!g_clock.period_ns) return -5;
    if (g_flip_target) return -16;
    if (g_intel && !g_clock.hardware) return -11;
    if (target) {
        if (!g_virtual && !(g_intel && g_clock.hardware && i915_target_supported())) return -22;
        /* Subtract on the wire before extending: ffffffff -> 0 is +1. */
        uint32_t delta = flip.sequence;
        if (target == DRM_MODE_PAGE_FLIP_TARGET_ABSOLUTE) delta -= (uint32_t)g_clock.sequence;
        /* Current and next are the only legal KMS targets. Even an ASAP
         * Intel request needs a new, confirmed edge before publication. */
        if (delta > 1 || ((delta || g_intel) && g_clock.sequence == UINT64_MAX)) return -22;
        sync = g_intel || delta != 0;
    }
    int ret = prepare_submission(client(file), event, sync);
    if (ret) return ret;
    drm_fb_t *old = drm_find_fb(g_crtc.fb_id);
    drm_crtc_state_t state = g_crtc;
    state.fb_id = flip.fb_id;
    if (target && sync) {
        drm_fb_t *fb = drm_find_fb(state.fb_id);
        g_flip_pin = pin_crtc_fb(file, fb, &state);
        if (!g_flip_pin) return -22;
        if (g_intel && !i915_present_valid(g_flip_pin->i915_gtt_offset, fb->pitch)) {
            retire_flip();
            return -22;
        }
        g_queued_fb = fb;
        g_flip_target = g_clock.sequence + 1;
        if (event) schedule_event(file, (drm_pending_t){g_flip_target, flip.user_data, DRM_EVENT_FLIP_COMPLETE});
        else wait_queue_wake_one(&g_work);
        return 0;
    }
    uint64_t before = g_clock.sequence;
    i915_latch_t latch;
    bool double_buffered = g_intel && i915_target_supported();
    ret = commit_crtc(file, &state, true, double_buffered ? &latch : NULL);
    if (g_intel) {
        /* Legacy swaps are synchronous too. A single-buffer copy waits
         * for an edge before writing, so sample it only after the copy. */
        if (ret == -5) scanout_clock_sample(&g_clock, rtc_get_monotonic_ns(), NULL);
        else if (!ret && double_buffered) scanout_clock_sample(&g_clock, latch.timestamp_ns, &latch.frame);
        else sample_timeline();
        publish_due_events();
        if (ret) return ret;
        if (!g_clock.hardware || g_clock.sequence <= before) return -5;
        if (event) schedule_event(file, (drm_pending_t){g_clock.sequence, flip.user_data, DRM_EVENT_FLIP_COMPLETE});
        return 0;
    }
    if (ret) return ret;
    /* SET_SCANOUT + FLUSH fences (or the GOP copy) have completed. Keep the
     * previous FB pinned across RMFB until the first subsequent frame. */
    service_timeline();
    if (sync) {
        spinlock_acquire(&g_drm_lock);
        g_flip_pin = old ? drm_find_bo(old->bo_handle) : NULL;
        if (g_flip_pin) ++g_flip_pin->refcount;
        spinlock_release(&g_drm_lock);
        g_flip_target = g_clock.sequence + 1;
        wait_queue_wake_one(&g_work);
    }
    if (event) {
        drm_pending_t ev = { g_clock.sequence + sync, flip.user_data, DRM_EVENT_FLIP_COMPLETE };
        schedule_event(file, ev);
    }
    return 0;
}

static bool client_open(process_t *proc, file_descriptor_t *file) {
    if (!proc || proc->closing) return false;
    for (int i = 0; i < MAX_FD; ++i)
        if (__atomic_load_n(&proc->fds[i], __ATOMIC_ACQUIRE) == file) return true;
    return false;
}

static int drm_ioctl_crtc_get_sequence(struct drm_crtc_get_sequence *user) {
    struct drm_crtc_get_sequence req;
    if (!copy_from_user(&req, (uintptr_t)user, sizeof(req))) return -14;
    if (req.crtc_id != g_crtc.crtc_id) return -2;

    service_timeline();
    req.active = g_crtc.mode_valid && g_clock.period_ns;
    req.sequence = g_clock.sequence;
    req.sequence_ns = g_clock.timestamp_ns;
    return copy_to_user((uintptr_t)user, &req, sizeof(req)) ? 0 : -14;
}

static int drm_ioctl_crtc_queue_sequence(file_descriptor_t *file, struct drm_crtc_queue_sequence *user) {
    struct drm_crtc_queue_sequence req;
    if (!copy_from_user(&req, (uintptr_t)user, sizeof(req))) return -14;
    if (req.flags & ~(DRM_CRTC_SEQUENCE_RELATIVE | DRM_CRTC_SEQUENCE_NEXT_ON_MISS)) return -22;
    if (req.crtc_id != g_crtc.crtc_id) return -2;
    service_timeline();
    if (!g_crtc.mode_valid || !g_clock.period_ns) return -22;
    uint64_t current = g_clock.sequence;
    if (req.flags & DRM_CRTC_SEQUENCE_RELATIVE) {
        if (req.sequence > UINT64_MAX - current) return -22;
        req.sequence += current;
    }
    if (req.sequence <= current) {
        req.sequence = current;
        if (req.flags & DRM_CRTC_SEQUENCE_NEXT_ON_MISS) {
            if (current == UINT64_MAX) return -22;
            ++req.sequence;
        }
    }

    /* KMS excludes other producers until copyout and publication both finish. */
    int ret = prepare_submission(client(file), true, req.sequence > current);
    if (ret) return ret;
    if (!copy_to_user((uintptr_t)user, &req, sizeof(req))) return -14;
    schedule_event(file, (drm_pending_t){ req.sequence, req.user_data, DRM_EVENT_CRTC_SEQUENCE });
    return 0;
}

static int drm_ioctl_wait_vblank(file_descriptor_t *file, union drm_wait_vblank *user_vbl) {
    if (!user_vbl)
        return -22;

    union drm_wait_vblank vbl;
    if (!copy_from_user(&vbl, (uintptr_t)user_vbl, sizeof(vbl)))
        return -14;

    if (vbl.request.type & ~(_DRM_VBLANK_RELATIVE | _DRM_VBLANK_EVENT | _DRM_VBLANK_NEXTONMISS))
        return -22; /* only CRTC index zero exists */
    uint64_t delay = service_timeline();
    if (!g_clock.period_ns) return -22;
    uint64_t target = g_clock.sequence;
    if (vbl.request.type & _DRM_VBLANK_RELATIVE) target += vbl.request.sequence;
    else {
        int32_t delta = (int32_t)(vbl.request.sequence - (uint32_t)target);
        if (delta > 0) target += (uint32_t)delta;
    }
    if (target == g_clock.sequence && (vbl.request.type & _DRM_VBLANK_NEXTONMISS)) ++target;
    bool send_event = (vbl.request.type & _DRM_VBLANK_EVENT) != 0;
    uint64_t data = vbl.request.signal;
    if (send_event) {
        int ret = prepare_submission(client(file), true, target > g_clock.sequence);
        if (ret) return ret;
    } else {
        uint64_t epoch = g_epoch;
        process_t *proc = sched_get_current_process();
        while (target > g_clock.sequence) {
            wait_node_t waiter;
            wait_queue_prepare(&g_modeset, &waiter, NULL);
            /* Register before checking for a concurrent descriptor detach. */
            if (!client_open(proc, file)) {
                wait_queue_cancel(&g_modeset, &waiter);
                return -9;
            }
            kms_unlock();
            wait_queue_commit_timeout(&g_modeset, &waiter, delay, true);
            /* sys_ioctl pins the file until return, so last close cannot
             * reach drm_release while this syscall is sleeping. */
            bool open = client_open(proc, file);
            kms_lock();
            if (!open || proc->closing) return -9;
            thread_t *thread = sched_get_current_thread();
            if ((proc->pending_signals | thread->thread_pending) & ~thread->blocked_signals) return -4;
            refresh_backend();
            if (epoch != g_epoch) return -5;
            delay = service_timeline();
            if (epoch != g_epoch) return -5;
        }
    }
    uint64_t now_ns = g_clock.timestamp_ns;
    vbl.reply.sequence = (uint32_t)(send_event ? target : g_clock.sequence);
    vbl.reply.tval_sec = (long)(now_ns / 1000000000ULL);
    vbl.reply.tval_usec = (long)((now_ns % 1000000000ULL) / 1000ULL);
    if (!copy_to_user((uintptr_t)user_vbl, &vbl, sizeof(vbl)))
        return -14;
    if (send_event) schedule_event(file, (drm_pending_t){ target, data, DRM_EVENT_VBLANK });
    return 0;
}

static int drm_ioctl_get_plane_res(struct drm_mode_get_plane_res *user_res) {
    if (!user_res)
        return -22;

    struct drm_mode_get_plane_res res;
    if (!copy_from_user(&res, (uintptr_t)user_res, sizeof(res)))
        return -14;

    if (res.count_planes == 0 || res.plane_id_ptr == 0) {
        res.count_planes = 1;
        if (!copy_to_user((uintptr_t)user_res, &res, sizeof(res)))
            return -14;
        return 0;
    }

    uint32_t plane_id = 1;
    res.count_planes = 1;
    if (!copy_to_user((uintptr_t)res.plane_id_ptr, &plane_id, sizeof(uint32_t)))
        return -14;
    if (!copy_to_user((uintptr_t)user_res, &res, sizeof(res)))
        return -14;
    return 0;
}

static int drm_ioctl_get_plane(struct drm_mode_get_plane *user_p) {
    if (!user_p)
        return -22;

    struct drm_mode_get_plane p;
    if (!copy_from_user(&p, (uintptr_t)user_p, sizeof(p)))
        return -14;

    p.plane_id = 1;
    p.crtc_id = g_crtc.crtc_id;
    p.fb_id = g_crtc.fb_id;
    p.possible_crtcs = 1;
    p.gamma_size = 0;

    if (p.count_format_types < 2) {
        p.count_format_types = 2;
        if (!copy_to_user((uintptr_t)user_p, &p, sizeof(p)))
            return -14;
        return 0;
    }

    uint32_t formats[2] = {DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888};
    p.count_format_types = 2;
    if (!copy_to_user((uintptr_t)p.format_type_ptr, formats, sizeof(formats)))
        return -14;
    if (!copy_to_user((uintptr_t)user_p, &p, sizeof(p)))
        return -14;
    return 0;
}

static int drm_ioctl_set_plane(file_descriptor_t *file, struct drm_mode_set_plane *user) {
    struct drm_mode_set_plane plane;
    if (!copy_from_user(&plane, (uintptr_t)user, sizeof(plane))) return -14;
    if (plane.plane_id != 1) return -22;
    if (!plane.fb_id) return disable_crtc();
    if (g_dpms == DRM_MODE_DPMS_OFF) return -16;
    if (!g_crtc.mode_valid || plane.crtc_id != g_crtc.crtc_id || plane.crtc_x || plane.crtc_y ||
        plane.crtc_w != g_crtc.mode.hdisplay || plane.crtc_h != g_crtc.mode.vdisplay ||
        plane.src_w != plane.crtc_w << 16 || plane.src_h != plane.crtc_h << 16 ||
        ((plane.src_x | plane.src_y) & 0xffff)) return -22;
    drm_crtc_state_t state = g_crtc;
    state.fb_id = plane.fb_id;
    state.x = plane.src_x >> 16;
    state.y = plane.src_y >> 16;
    service_timeline();
    if (g_flip_target) return -16;
    return commit_crtc(file, &state, true, NULL);
}

static int drm_ioctl_obj_get_properties(struct drm_mode_obj_get_properties *user_p) {
    if (!user_p)
        return -22;
    struct drm_mode_obj_get_properties p;
    if (!copy_from_user(&p, (uintptr_t)user_p, sizeof(p)))
        return -14;
    if (p.obj_type == DRM_MODE_OBJECT_CONNECTOR && p.obj_id == g_connector.connector_id) {
        int ret = connector_properties(&p.count_props, p.props_ptr, p.prop_values_ptr);
        if (ret) return ret;
    } else if ((p.obj_type == DRM_MODE_OBJECT_CRTC && p.obj_id == g_crtc.crtc_id) ||
               (p.obj_type == DRM_MODE_OBJECT_PLANE && p.obj_id == 1)) {
        p.count_props = 0;
    } else return -2;
    if (!copy_to_user((uintptr_t)user_p, &p, sizeof(p)))
        return -14;
    return 0;
}

static int set_connector_property(file_descriptor_t *file, uint32_t connector, uint32_t id, uint64_t value) {
    if (connector == g_connector.connector_id && g_virtual && id == edid_id) return -22;
    if (connector != g_connector.connector_id || id != dpms_id) return -2;
    if (!dpms_available()) return -95;
    if (value != DRM_MODE_DPMS_ON && value != DRM_MODE_DPMS_OFF) return -22;
    if (value == g_dpms) return 0;
    if (!g_crtc.mode_valid || !g_crtc.fb_id) return -22;
    if (value == DRM_MODE_DPMS_ON) {
        /* Reuse the pinned full-frame path (including Virgl readback),
         * preserving the vblank epoch and pending sequence requests. */
        drm_crtc_state_t state = g_crtc;
        return commit_crtc(file, &state, true, NULL);
    }

    /* Both queued targets and retiring pins are at most one edge away.
     * Service them here since the worker also needs KMS ownership. */
    if (g_flip_target) {
        uint64_t delay = service_timeline();
        if (g_flip_target && delay && delay <= 100) {
            thread_sleep(delay);
            service_timeline();
        }
        if (g_flip_target) return -16;
        if (!g_virtual && !g_intel) return -5;
    }
    int ret = g_virtual ? virtio_gpu_disable(g_generation) : i915_blank();
    if (!ret) {
        g_dpms = DRM_MODE_DPMS_OFF;
        if (g_intel) {
            /* Preserve software vblanks but never qualify across blanking. */
            g_clock.observations = 0;
            g_clock.probe_ns = 0;
            service_timeline();
        }
    }
    return ret;
}

static int drm_ioctl_obj_set_property(file_descriptor_t *file, void *user) {
    struct drm_mode_obj_set_property p;
    if (!copy_from_user(&p, (uintptr_t)user, sizeof(p))) return -14;
    if (p.obj_type != DRM_MODE_OBJECT_CONNECTOR) return -22;
    return set_connector_property(file, p.obj_id, p.prop_id, p.value);
}

static int drm_ioctl_cursor(file_descriptor_t *file, void *user, bool cursor2) {
    struct drm_mode_cursor2 c = {0};
    if (g_master != file) return -13;
    size_t size = cursor2 ? sizeof(c) : sizeof(struct drm_mode_cursor);
    if (!copy_from_user(&c, (uintptr_t)user, size)) return -14;
    if (!c.flags || (c.flags & ~(DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE))) return -22;
    if (c.crtc_id != g_crtc.crtc_id) return -2;
    if (!g_virtual || !virtio_gpu_has_cursor()) return -6; /* Xorg: disable HW cursor */

    bool update = c.flags & DRM_MODE_CURSOR_BO;
    bool move = c.flags & DRM_MODE_CURSOR_MOVE;
    drm_dumb_bo_t *bo = NULL;
    if (update && c.handle) {
        if (!g_crtc.mode_valid || !g_crtc.fb_id ||
            c.width != VIRTIO_GPU_CURSOR_SIZE || c.height != VIRTIO_GPU_CURSOR_SIZE ||
            (uint32_t)c.hot_x >= c.width || (uint32_t)c.hot_y >= c.height) return -22;
        spinlock_acquire(&g_drm_lock);
        bo = client_bo(client(file), c.handle);
        /* GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE uses a linear dumb BO.
         * Never interpret a host-rendered Virgl resource as CPU pixels. */
        if (!bo || !bo->kernel_virt || bo->is_3d || bo->is_direct_vram || bo->is_gem_wrapper ||
            bo->width != c.width || bo->height != c.height || bo->bpp != 32 ||
            bo->pitch != c.width * 4 || bo->size < (size_t)bo->pitch * c.height) {
            spinlock_release(&g_drm_lock);
            return bo ? -22 : -2;
        }
        ++bo->refcount;
        spinlock_release(&g_drm_lock);
    }
    int ret = virtio_gpu_cursor(update, bo ? bo->kernel_virt : NULL, c.hot_x, c.hot_y,
                                move, c.x, c.y);
    if (bo) {
        spinlock_acquire(&g_drm_lock);
        drm_bo_unref_locked(bo);
        spinlock_release(&g_drm_lock);
    }
    return ret;
}

#define DRM_MAX_BLOBS 64

typedef struct {
    uint32_t blob_id;
    uint32_t length;
    void *data;
    bool allocated;
} drm_blob_t;

static drm_blob_t g_drm_blobs[DRM_MAX_BLOBS];
static uint32_t g_next_blob_id = 1;

static int drm_ioctl_create_blob(struct drm_mode_create_blob *user_blob) {
    if (!user_blob)
        return -22;

    struct drm_mode_create_blob blob;
    if (!copy_from_user(&blob, (uintptr_t)user_blob, sizeof(blob)))
        return -14;

    if (blob.length == 0 || blob.data == 0)
        return -22;

    spinlock_acquire(&g_drm_lock);
    drm_blob_t *slot = NULL;
    for (size_t i = 0; i < DRM_MAX_BLOBS; i++) {
        if (!g_drm_blobs[i].allocated) {
            slot = &g_drm_blobs[i];
            break;
        }
    }
    if (!slot || g_next_blob_id >= DRM_DRIVER_BLOB_BASE) {
        spinlock_release(&g_drm_lock);
        return -12; /* ENOMEM */
    }

    void *kdata = kmalloc(blob.length);
    if (!kdata) {
        spinlock_release(&g_drm_lock);
        return -12;
    }

    if (!copy_from_user(kdata, (uintptr_t)blob.data, blob.length)) {
        kfree(kdata);
        spinlock_release(&g_drm_lock);
        return -14;
    }

    slot->blob_id = g_next_blob_id++;
    slot->length = blob.length;
    slot->data = kdata;
    slot->allocated = true;
    blob.blob_id = slot->blob_id;

    spinlock_release(&g_drm_lock);

    if (!copy_to_user((uintptr_t)user_blob, &blob, sizeof(blob)))
        return -14;
    return 0;
}

static int drm_ioctl_get_prop_blob(struct drm_mode_get_blob *user_blob) {
    if (!user_blob)
        return -22;

    struct drm_mode_get_blob blob;
    if (!copy_from_user(&blob, (uintptr_t)user_blob, sizeof(blob)))
        return -14;

    if (blob.blob_id == 0)
        return -22;

    if (blob.blob_id >= DRM_DRIVER_BLOB_BASE) {
        if (blob.blob_id != edid_blob_id()) return -2;
        if (blob.length >= g_output.edid_len &&
            !copy_to_user(blob.data, g_output.edid, g_output.edid_len)) return -14;
        blob.length = g_output.edid_len;
        return copy_to_user((uintptr_t)user_blob, &blob, sizeof(blob)) ? 0 : -14;
    }

    spinlock_acquire(&g_drm_lock);
    drm_blob_t *found = NULL;
    for (size_t i = 0; i < DRM_MAX_BLOBS; i++) {
        if (g_drm_blobs[i].allocated && g_drm_blobs[i].blob_id == blob.blob_id) {
            found = &g_drm_blobs[i];
            break;
        }
    }
    if (!found) {
        spinlock_release(&g_drm_lock);
        return -22;
    }

    if (blob.data != 0 && blob.length >= found->length) {
        if (!copy_to_user((uintptr_t)blob.data, found->data, found->length)) {
            spinlock_release(&g_drm_lock);
            return -14;
        }
    }
    blob.length = found->length;
    spinlock_release(&g_drm_lock);

    if (!copy_to_user((uintptr_t)user_blob, &blob, sizeof(blob)))
        return -14;
    return 0;
}

static int drm_ioctl_destroy_blob(struct drm_mode_destroy_blob *user_blob) {
    if (!user_blob)
        return -22;

    struct drm_mode_destroy_blob blob;
    if (!copy_from_user(&blob, (uintptr_t)user_blob, sizeof(blob)))
        return -14;

    if (blob.blob_id >= DRM_DRIVER_BLOB_BASE) return -13;
    if (blob.blob_id == 0)
        return -22;

    spinlock_acquire(&g_drm_lock);
    for (size_t i = 0; i < DRM_MAX_BLOBS; i++) {
        if (g_drm_blobs[i].allocated && g_drm_blobs[i].blob_id == blob.blob_id) {
            if (g_drm_blobs[i].data) {
                kfree(g_drm_blobs[i].data);
            }
            memset(&g_drm_blobs[i], 0, sizeof(drm_blob_t));
            spinlock_release(&g_drm_lock);
            return 0;
        }
    }
    spinlock_release(&g_drm_lock);
    return -22;
}

static int drm_ioctl_set_gamma(struct drm_mode_crtc_lut *lut) {
    if (!lut)
        return -22;
    return -95;
}

static int drm_ioctl_get_property(struct drm_mode_get_property *user) {
    static const uint64_t values[] = {DRM_MODE_DPMS_ON, DRM_MODE_DPMS_OFF};
    static const struct drm_mode_property_enum states[] = {
        {DRM_MODE_DPMS_ON, "On"}, {DRM_MODE_DPMS_OFF, "Off"}
    };
    struct drm_mode_get_property p;
    if (!copy_from_user(&p, (uintptr_t)user, sizeof(p))) return -14;
    if (p.prop_id == edid_id && g_virtual) {
        p.flags = DRM_MODE_PROP_IMMUTABLE | DRM_MODE_PROP_BLOB;
        memset(p.name, 0, sizeof(p.name));
        memcpy(p.name, "EDID", 4);
        p.count_values = p.count_enum_blobs = 0;
        return copy_to_user((uintptr_t)user, &p, sizeof(p)) ? 0 : -14;
    }
    if (p.prop_id != dpms_id || !dpms_available()) return -2;
    if ((p.count_values >= 2 && !copy_to_user(p.values_ptr, values, sizeof(values))) ||
        (p.count_enum_blobs >= 2 && !copy_to_user(p.enum_blob_ptr, states, sizeof(states)))) return -14;
    p.flags = DRM_MODE_PROP_ENUM;
    memset(p.name, 0, sizeof(p.name));
    memcpy(p.name, "DPMS", 4);
    p.count_values = p.count_enum_blobs = 2;
    return copy_to_user((uintptr_t)user, &p, sizeof(p)) ? 0 : -14;
}

static int drm_ioctl_set_property(file_descriptor_t *file, void *user) {
    struct drm_mode_connector_set_property p;
    if (!copy_from_user(&p, (uintptr_t)user, sizeof(p))) return -14;
    return set_connector_property(file, p.connector_id, p.prop_id, p.value);
}

static int drm_ioctl_create_lease(struct drm_mode_create_lease *lease) {
    if (!lease)
        return -22;
    return -38; /* ENOSYS */
}

static int drm_ioctl_list_lessees(struct drm_mode_list_lessees *list) {
    if (!list)
        return -22;
    list->count_lessees = 0;
    return 0;
}

static int drm_ioctl_revoke_lease(struct drm_mode_revoke_lease *lease) {
    if (!lease)
        return -22;
    return -38; /* ENOSYS */
}

/* sys_read pins the description, so final release cannot wake a sleeping
 * reader. Serialize detach with the fd check and waiter registration. */
void drm_detach(file_descriptor_t *file) {
    spinlock_acquire(&g_drm_lock);
    drm_client_t *c = client(file);
    spinlock_release(&g_drm_lock);
    if (c) {
        wait_queue_wake_all(&c->readers);
        wait_queue_wake_all(&g_modeset);
        wait_queue_wake_all(&g_sync_wait);
    }
    vfs_poll_notify(file->node, 0); /* Recheck fd numbers, not a data edge. */
}

ssize_t drm_read(file_descriptor_t *file, void *buffer, size_t size) {
    _Static_assert(sizeof(struct drm_event_vblank) == 32 && sizeof(struct drm_event_crtc_sequence) == 32 &&
                   sizeof(drm_event_record_t) == 32, "DRM reads require equal, unpadded ABI records");
    const size_t length = sizeof(drm_event_record_t);
    if (size < length) return -22;
    drm_client_t *c = get_client(file);
    if (!c) return -12;
    process_t *proc = sched_get_current_process();
    thread_t *thread = sched_get_current_thread();
    drm_event_queue_t *queue = &c->queue;
    spinlock_acquire(&g_drm_lock);
    uint64_t generation = c->cancel_generation;
    for (;;) {
        int error = 0;
        bool ready = !c->reading && queue->count;
        if (!client_open(proc, file)) error = -9;
        /* A reset ends every outstanding wait, even if a new completion
         * raced the wakeup. Fresh reads can still drain the completed FIFO. */
        else if (generation != c->cancel_generation || (c->cancelled && !ready)) {
            c->cancelled = false;
            error = -5;
        } else if (ready) break;
        else if (file->flags & 0x0800 /* O_NONBLOCK */) error = -11;
        else if ((proc->pending_signals | thread->thread_pending) & ~thread->blocked_signals) error = -4;
        if (error) {
            spinlock_release(&g_drm_lock);
            return error;
        }
        wait_node_t waiter;
        wait_queue_prepare(&c->readers, &waiter, NULL);
        spinlock_release(&g_drm_lock);
        wait_queue_commit_timeout(&c->readers, &waiter, 0, false);
        spinlock_acquire(&g_drm_lock);
    }

    /* Reserve the current prefix in place. Producers append only, and the
     * occupied slots still count against capacity during usercopy. */
    c->reading = true;
    size_t head = queue->head, count = queue->count;
    if (count > size / length) count = size / length;
    spinlock_release(&g_drm_lock);
    size_t copied = 0;
    while (copied < count) {
        if (!copy_to_user((uintptr_t)buffer + copied * length, &queue->events[head], length)) break;
        head = (head + 1) % DRM_MAX_EVENTS;
        ++copied;
    }
    spinlock_acquire(&g_drm_lock);
    queue->head = head;
    queue->count -= copied;
    c->reading = false;
    bool readable = queue->count != 0;
    bool notify = c->notify_after_read || copied < count;
    c->notify_after_read = false;
    spinlock_release(&g_drm_lock);
    if (readable) {
        wait_queue_wake_all(&c->readers);
        if (notify) vfs_poll_notify(c->node, POLLIN | POLLRDNORM);
    }
    return copied ? (ssize_t)(copied * length) : -14;
}

short drm_poll(file_descriptor_t *file, short events) {
    spinlock_acquire(&g_drm_lock);
    drm_client_t *c = client(file);
    bool ready = c && !c->reading && c->queue.count;
    if (c && c->reading && (events & (POLLIN | POLLRDNORM))) c->notify_after_read = true;
    bool cancelled = c && c->cancelled;
    spinlock_release(&g_drm_lock);
    return (cancelled ? POLLERR : 0) |
           (events & (POLLOUT | POLLWRNORM | (ready ? POLLIN | POLLRDNORM : 0)));
}

/* ==============================================================================
 * PRIME Subsystem (dma-buf Buffer Sharing)
 * ============================================================================== */

static int drm_mmap_bo_locked(drm_dumb_bo_t *bo, void *addr, size_t length, int prot, int flags, void **out_vaddr) {
    (void)prot;
    (void)flags;

    process_t *proc = sched_get_current_process();
    if (!proc || !out_vaddr || length == 0 || length > VMM_USER_END - PAGE_SIZE)
        return -22;

    if (proc->mmap_current == 0) {
        proc->mmap_current = 0x0000600000000000ULL;
    }

    size_t pages = (length + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages > bo->num_pages)
        return -22;

    uintptr_t vaddr = (uintptr_t)addr;
    if (vaddr == 0) {
        vaddr = proc->mmap_current;
    }
    if ((vaddr & (PAGE_SIZE - 1)) || !vmm_user_range(vaddr, pages * PAGE_SIZE)) {
        return -22;
    }

    uint64_t map_flags = VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_USER | VMM_FLAG_BORROWED;
    if (bo->is_direct_vram) {
        map_flags |= VMM_FLAG_WRITE_COMBINING;
    }

    for (size_t i = 0; i < pages; i++) {
        uintptr_t phys = bo->phys_pages[i];
        vmm_release_user_page(proc->pagemap, vaddr + i * PAGE_SIZE);
        if (!vmm_map_page(proc->pagemap, vaddr + i * PAGE_SIZE, phys, map_flags)) {
            for (size_t j = 0; j < i; j++)
                vmm_release_user_page(proc->pagemap, vaddr + j * PAGE_SIZE);
            return -12;
        }
    }

    if (vaddr + pages * PAGE_SIZE > proc->mmap_current)
        proc->mmap_current = vaddr + pages * PAGE_SIZE;

    /* Invalidate TLB if mapping into current address space */
    if (proc == sched_get_current_process()) {
        write_cr3(read_cr3());
    }

    *out_vaddr = (void *)vaddr;
    return 0;
}

static int dmabuf_mmap(vfs_node_t *node, void *addr, size_t length, int prot, int flags, off_t offset, void **out_vaddr) {
    (void)offset;
    if (!node || !node->device_data)
        return -22;

    spinlock_acquire(&g_drm_lock);
    drm_dumb_bo_t *bo = (drm_dumb_bo_t *)node->device_data;
    if (!bo || !bo->allocated) {
        spinlock_release(&g_drm_lock);
        return -22;
    }

    int ret = drm_mmap_bo_locked(bo, addr, length, prot, flags, out_vaddr);
    spinlock_release(&g_drm_lock);
    return ret;
}

static int dmabuf_close(vfs_node_t *node) {
    if (!node || !node->device_data)
        return 0;

    spinlock_acquire(&g_drm_lock);
    drm_dumb_bo_t *bo = (drm_dumb_bo_t *)node->device_data;
    drm_bo_unref_locked(bo);
    spinlock_release(&g_drm_lock);

    kfree(node);
    return 0;
}

static vfs_ops_t g_dmabuf_ops = {
    .read = NULL,
    .write = NULL,
    .open = NULL,
    .close = dmabuf_close,
    .readdir = NULL,
    .finddir = NULL,
    .create = NULL,
    .mkdir = NULL,
    .chmod = NULL,
    .chown = NULL,
    .unlink = NULL,
    .ioctl = NULL,
    .rename = NULL,
    .rmdir = NULL,
    .truncate = NULL,
    .symlink = NULL,
    .readlink = NULL,
    .link = NULL,
    .access = NULL,
    .mmap = dmabuf_mmap,
};

bool drm_is_dmabuf_node(vfs_node_t *node) {
    return node && node->ops == &g_dmabuf_ops;
}

static int drm_ioctl_prime_handle_to_fd(file_descriptor_t *file, struct drm_prime_handle *user_req) {
    if (!user_req)
        return -22;

    struct drm_prime_handle req;
    if (!copy_from_user(&req, (uintptr_t)user_req, sizeof(req)))
        return -14;

    if (req.handle == 0)
        return -22;

    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;

    vfs_node_t *node = kzalloc(sizeof(*node));
    file_descriptor_t *fdesc = kzalloc(sizeof(*fdesc));
    if (!node || !fdesc) {
        kfree(node);
        kfree(fdesc);
        return -12;
    }
    spinlock_acquire(&g_drm_lock);
    drm_dumb_bo_t *bo = client_bo(client(file), req.handle);
    if (!bo || (bo->is_3d && !virtio_gpu_has_virgl())) {
        spinlock_release(&g_drm_lock);
        kfree(node);
        kfree(fdesc);
        return bo ? -5 : -22;
    }
    bo->refcount++;
    spinlock_release(&g_drm_lock);

    strcpy(node->name, "dmabuf");
    node->flags = VFS_TYPE_CHARDEVICE;
    node->permissions = 0666;
    node->ops = &g_dmabuf_ops;
    node->device_data = bo;
    node->length = bo->size;

    fdesc->node = node;
    fdesc->flags = O_RDWR | (req.flags & 0x80000);
    fdesc->refcount = 1;

    for (req.fd = 0; req.fd < MAX_FD; ++req.fd) {
        if (__atomic_load_n(&proc->fds[req.fd], __ATOMIC_ACQUIRE)) continue;
        if (!copy_to_user((uintptr_t)user_req, &req, sizeof(req))) {
            fd_release(fdesc);
            return -14;
        }
        if (fd_install_at(proc, req.fd, fdesc, (req.flags & 0x80000) != 0)) return 0;
    }
    fd_release(fdesc);
    return -24;
}

static int drm_ioctl_prime_fd_to_handle(file_descriptor_t *file, struct drm_prime_handle *user_req) {
    if (!user_req)
        return -22;

    struct drm_prime_handle req;
    if (!copy_from_user(&req, (uintptr_t)user_req, sizeof(req)))
        return -14;

    if (req.fd < 0)
        return -22;

    process_t *proc = sched_get_current_process();
    if (!proc || req.fd >= MAX_FD) return -9;
    file_descriptor_t *fd = fd_get(proc, req.fd);
    if (!fd) return -9;
    int ret = -22;
    if (drm_is_dmabuf_node(fd->node)) {
        drm_client_t *c = client(file);
        virgl_lock(c);
        spinlock_acquire(&g_drm_lock);
        drm_dumb_bo_t *bo = fd->node->device_data;
        if (bo && bo->allocated && bo->handle) {
            req.handle = bo->handle;
            bool owned = c->handles[bo - g_dumb_buffers];
            /* fd_get pins the dma-buf while the device queue sleeps. */
            spinlock_release(&g_drm_lock);
            ret = bo->is_3d ? ensure_context(c, 0) : 0;
            if (!ret && bo->is_3d && !owned)
                ret = virtio_gpu_context_resource(c->ctx_id, bo->hw_res_handle, true);
            if (!ret && !copy_to_user((uintptr_t)user_req, &req, sizeof(req))) {
                if (bo->is_3d && !owned) virtio_gpu_context_resource(c->ctx_id, bo->hw_res_handle, false);
                ret = -14;
            }
            spinlock_acquire(&g_drm_lock);
            if (!ret && !owned) {
                c->handles[bo - g_dumb_buffers] = true;
                bo->refcount++;
            }
        }
        spinlock_release(&g_drm_lock);
        virgl_unlock(c);
    }
    fd_release(fd);
    return ret;
}

/* ==============================================================================
 * Syncobj Subsystem
 * ============================================================================== */

/* g_drm_lock protects references and links. A binary syncobj is a replaceable
 * slot; a sync_file and a started wait retain the operation itself. */
typedef struct drm_fence {
    uint64_t id;
    size_t refs;
    int status; /* pending = 0, complete = 1, failed = negative errno */
    drm_syncobj_t *objects;
    struct drm_sync_export *exports;
} drm_fence_t;

static drm_fence_t g_signaled = { .refs = 1, .status = 1 };

typedef struct drm_capture {
    drm_fence_t *fence;
    struct drm_capture *next;
} drm_capture_t;

typedef struct drm_sync_export {
    vfs_node_t node;
    drm_syncobj_t *obj;
    drm_fence_t *fence;
    struct drm_sync_export *next;
} drm_sync_export_t;

static void fence_put(drm_fence_t *f) {
    if (f && !--f->refs) kfree(f);
}

static void sync_notify(drm_sync_export_t *e, int status) {
    for (; e; e = e->next)
        vfs_poll_notify(&e->node, POLLIN | POLLRDNORM | (status < 0 ? POLLERR : 0));
}

static void sync_replace(drm_syncobj_t *obj, drm_fence_t *f) {
    if (obj->fence == f) return;
    if (obj->fence) {
        *obj->prev = obj->next;
        if (obj->next) obj->next->prev = obj->prev;
        fence_put(obj->fence);
    }
    obj->fence = f;
    if (!f) return;
    ++f->refs;
    obj->next = f->objects;
    obj->prev = &f->objects;
    if (obj->next) obj->next->prev = &obj->next;
    f->objects = obj;
    /* Bind empty-slot waits now, even if RESET wins the wakeup race. */
    while (obj->captures) {
        drm_capture_t *capture = obj->captures;
        obj->captures = capture->next;
        capture->fence = f;
        ++f->refs;
    }
    if (f->status) sync_notify(obj->exports, f->status);
}

static void sync_put(drm_syncobj_t *obj) {
    if (!--obj->refs) {
        sync_replace(obj, NULL);
        kfree(obj);
    }
}

static drm_syncobj_t *sync_lookup(drm_client_t *c, uint32_t id) {
    for (size_t i = 0; i < DRM_MAX_SYNCOBJS; ++i)
        if (c->sync[i].id == id) return c->sync[i].obj;
    return NULL;
}

/* Publish only after successful copyout. IDs are never used as global keys. */
static int sync_install(drm_client_t *c, drm_syncobj_t *obj, uint32_t *id,
                        uintptr_t user, const void *req, size_t size) {
    size_t i = 0;
    while (i < DRM_MAX_SYNCOBJS && c->sync[i].obj) ++i;
    if (i == DRM_MAX_SYNCOBJS) return -28;
    do *id = g_next_syncobj_handle++; while (!*id || sync_lookup(c, *id));
    if (!copy_to_user(user, req, size)) return -14;
    c->sync[i].id = *id;
    c->sync[i].obj = obj;
    ++obj->refs;
    return 0;
}

static int drm_ioctl_syncobj_create(drm_client_t *c, uintptr_t user) {
    struct drm_syncobj_create req;
    if (!copy_from_user(&req, user, sizeof(req))) return -14;
    if (req.flags & ~DRM_SYNCOBJ_CREATE_SIGNALED) return -22;
    drm_syncobj_t *obj = kzalloc(sizeof(*obj));
    if (!obj) return -12;
    spinlock_acquire(&g_drm_lock);
    int ret = sync_install(c, obj, &req.handle, user, &req, sizeof(req));
    if (!ret && req.flags) sync_replace(obj, &g_signaled);
    spinlock_release(&g_drm_lock);
    if (ret) kfree(obj);
    return ret;
}

static int drm_ioctl_syncobj_destroy(drm_client_t *c, uintptr_t user) {
    struct drm_syncobj_destroy req;
    if (!copy_from_user(&req, user, sizeof(req))) return -14;
    if (req.pad || !req.handle) return -22;
    spinlock_acquire(&g_drm_lock);
    for (size_t i = 0; i < DRM_MAX_SYNCOBJS; ++i) {
        if (c->sync[i].id != req.handle) continue;
        sync_put(c->sync[i].obj);
        c->sync[i].obj = NULL;
        c->sync[i].id = 0;
        spinlock_release(&g_drm_lock);
        wait_queue_wake_all(&g_sync_wait);
        return 0;
    }
    spinlock_release(&g_drm_lock);
    return -2;
}

static int sync_copy_ids(uint32_t *ids, uintptr_t user, uint32_t count) {
    if (!count || count > DRM_MAX_SYNCOBJS) return -22;
    return copy_from_user(ids, user, count * sizeof(*ids)) ? 0 : -14;
}

static int drm_ioctl_syncobj_array(drm_client_t *c, uintptr_t user, bool signal) {
    struct drm_syncobj_array req;
    uint32_t ids[DRM_MAX_SYNCOBJS];
    drm_syncobj_t *objects[DRM_MAX_SYNCOBJS];
    if (!copy_from_user(&req, user, sizeof(req))) return -14;
    if (req.pad) return -22;
    int ret = sync_copy_ids(ids, req.handles, req.count_handles);
    if (ret) return ret;
    spinlock_acquire(&g_drm_lock);
    /* Validate the entire batch before modifying even the first fence. */
    for (uint32_t i = 0; i < req.count_handles; ++i) {
        objects[i] = sync_lookup(c, ids[i]);
        if (!objects[i]) {
            spinlock_release(&g_drm_lock);
            return -2;
        }
    }
    for (uint32_t i = 0; i < req.count_handles; ++i)
        sync_replace(objects[i], signal ? &g_signaled : NULL);
    spinlock_release(&g_drm_lock);
    if (signal) wait_queue_wake_all(&g_sync_wait);
    return 0;
}

static int sync_sleep(file_descriptor_t *file, uint64_t ms, bool finite) {
    process_t *proc = sched_get_current_process();
    thread_t *thread = sched_get_current_thread();
    if (!client_open(proc, file)) return -9;
    if (process_exit_pending() || ((proc->pending_signals | thread->thread_pending) &
                                  ~thread->blocked_signals)) return -4;
    wait_node_t waiter;
    wait_queue_prepare(&g_sync_wait, &waiter, NULL);
    spinlock_release(&g_drm_lock);
    wait_queue_commit_timeout(&g_sync_wait, &waiter, ms, finite);
    spinlock_acquire(&g_drm_lock);
    return 0;
}

static int drm_ioctl_syncobj_wait(file_descriptor_t *file, uintptr_t user, size_t size) {
    struct drm_syncobj_wait req = {0};
    uint32_t ids[DRM_MAX_SYNCOBJS];
    drm_capture_t captures[DRM_MAX_SYNCOBJS] = {0};
    drm_syncobj_t *objects[DRM_MAX_SYNCOBJS];
    if (!copy_from_user(&req, user, size)) return -14;
    if (req.pad || (req.flags & ~(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL |
                                  DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT))) return -22;
    int ret = sync_copy_ids(ids, req.handles, req.count_handles);
    if (ret) return ret;
    drm_client_t *c = client(file);
    process_t *proc = sched_get_current_process();
    bool all = req.flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
    bool finite = req.timeout_nsec >= 0 && req.timeout_nsec != 0x7fffffffffffffffLL;
    spinlock_acquire(&g_drm_lock);
    uint32_t count = 0;
    for (; count < req.count_handles; ++count) {
        drm_syncobj_t *obj = sync_lookup(c, ids[count]);
        if (!obj) { ret = -2; break; }
        objects[count] = obj;
        ++obj->refs;
        if (obj->fence) {
            captures[count].fence = obj->fence;
            ++obj->fence->refs;
        } else {
            captures[count].next = obj->captures;
            obj->captures = &captures[count];
        }
    }
    while (!ret) {
        if (!client_open(proc, file)) { ret = -9; break; }
        uint32_t ready = 0;
        for (uint32_t i = 0; i < req.count_handles; ++i) {
            drm_fence_t *f = captures[i].fence;
            if (!f && sync_lookup(c, ids[i]) != objects[i]) { ret = -2; break; }
            if (f && f->status) {
                if (f->status < 0) { ret = f->status; break; }
                if (!ready) req.first_signaled = i;
                ++ready;
                if (!all) break;
            }
        }
        if (ret || (all ? ready == req.count_handles : ready != 0)) break;
        uint64_t now = rtc_get_monotonic_ns();
        if (finite && now >= (uint64_t)req.timeout_nsec) { ret = -62; break; }
        uint64_t ms = finite ? ((uint64_t)req.timeout_nsec - now + 999999) / 1000000 : 0;
        ret = sync_sleep(file, ms, finite);
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (captures[i].fence) fence_put(captures[i].fence);
        else {
            drm_capture_t **link = &objects[i]->captures;
            while (*link != &captures[i]) link = &(*link)->next;
            *link = captures[i].next;
        }
        sync_put(objects[i]);
    }
    spinlock_release(&g_drm_lock);
    if (!ret && !copy_to_user(user, &req, size)) return -14;
    return ret;
}

static short sync_poll(file_descriptor_t *file, short events) {
    drm_sync_export_t *e = file->node->device_data;
    spinlock_acquire(&g_drm_lock);
    drm_fence_t *f = e->obj ? e->obj->fence : e->fence;
    int status = f ? f->status : 0;
    spinlock_release(&g_drm_lock);
    return status ? (events & (POLLIN | POLLRDNORM)) | (status < 0 ? POLLERR : 0) : 0;
}

static int sync_close(vfs_node_t *node) {
    drm_sync_export_t *e = node->device_data;
    spinlock_acquire(&g_drm_lock);
    drm_sync_export_t **link = e->obj ? &e->obj->exports : &e->fence->exports;
    while (*link != e) link = &(*link)->next;
    *link = e->next;
    if (e->obj) sync_put(e->obj);
    else fence_put(e->fence);
    spinlock_release(&g_drm_lock);
    kfree(e);
    return 0;
}

static void sync_detach(file_descriptor_t *file) {
    vfs_poll_notify(file->node, 0);
}

static vfs_ops_t g_syncfile_ops = { .close = sync_close, .poll = sync_poll, .file_detach = sync_detach };
static vfs_ops_t g_syncobj_ops = { .close = sync_close, .poll = sync_poll, .file_detach = sync_detach };

static int sync_export(drm_client_t *c, uint32_t handle, bool snapshot, drm_fence_t *f,
                       uintptr_t user, void *req, size_t size, int32_t *number) {
    drm_sync_export_t *e = kzalloc(sizeof(*e));
    file_descriptor_t *fd = kzalloc(sizeof(*fd));
    if (!e || !fd) {
        kfree(e);
        kfree(fd);
        return -12;
    }
    strcpy(e->node.name, snapshot ? "sync_file" : "syncobj");
    e->node.flags = VFS_TYPE_CHARDEVICE;
    e->node.permissions = 0400;
    e->node.ops = snapshot ? &g_syncfile_ops : &g_syncobj_ops;
    e->node.device_data = e;
    fd->node = &e->node;
    fd->flags = O_RDONLY;
    fd->refcount = 1;
    spinlock_acquire(&g_drm_lock);
    drm_syncobj_t *obj = f ? NULL : sync_lookup(c, handle);
    if (snapshot && obj) f = obj->fence;
    if ((!obj && !f) || (snapshot && !f)) {
        spinlock_release(&g_drm_lock);
        kfree(fd);
        kfree(e);
        return obj ? -22 : -2;
    }
    if (snapshot) {
        ++f->refs;
        e->fence = f;
        e->next = f->exports;
        f->exports = e;
    } else {
        ++obj->refs;
        e->obj = obj;
        e->next = obj->exports;
        obj->exports = e;
    }
    spinlock_release(&g_drm_lock);
    process_t *proc = sched_get_current_process();
    /* Never expose a descriptor that may have to be revoked after EFAULT. */
    for (*number = 0; *number < MAX_FD; ++*number) {
        if (__atomic_load_n(&proc->fds[*number], __ATOMIC_ACQUIRE)) continue;
        if (!copy_to_user(user, req, size)) {
            fd_release(fd);
            return -14;
        }
        if (fd_install_at(proc, *number, fd, true)) return 0;
    }
    fd_release(fd);
    return -24;
}

static int drm_ioctl_syncobj_handle_to_fd(drm_client_t *c, uintptr_t user, size_t size) {
    struct drm_syncobj_handle req = {0};
    if (!copy_from_user(&req, user, size)) return -14;
    if (req.pad || req.point || (req.flags & ~DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE))
        return -22;
    return sync_export(c, req.handle, req.flags != 0, NULL, user, &req, size, &req.fd);
}

static int drm_ioctl_syncobj_fd_to_handle(drm_client_t *c, uintptr_t user, size_t size) {
    struct drm_syncobj_handle req = {0};
    if (!copy_from_user(&req, user, size)) return -14;
    if (req.pad || req.point || (req.flags & ~DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE))
        return -22;
    bool snapshot = req.flags != 0;
    file_descriptor_t *fd = fd_get(sched_get_current_process(), req.fd);
    if (!fd) return -9;
    int ret = -22;
    if (fd->node && fd->node->ops == (snapshot ? &g_syncfile_ops : &g_syncobj_ops)) {
        drm_sync_export_t *e = fd->node->device_data;
        spinlock_acquire(&g_drm_lock);
        if (snapshot) {
            drm_syncobj_t *obj = sync_lookup(c, req.handle);
            if (!obj) ret = -2;
            else if (!copy_to_user(user, &req, size)) ret = -14;
            else {
                sync_replace(obj, e->fence);
                ret = 0;
            }
        } else {
            ret = sync_install(c, e->obj, &req.handle, user, &req, size);
        }
        spinlock_release(&g_drm_lock);
        if (!ret && snapshot) wait_queue_wake_all(&g_sync_wait);
    }
    fd_release(fd);
    return ret;
}

/* ==============================================================================
 * VirtIO-GPU / Virgl 3D Acceleration IOCTLs
 * ============================================================================== */

static int drm_ioctl_virtgpu_map(drm_client_t *c, struct drm_virtgpu_map *user_req) {
    if (!user_req)
        return -22;

    struct drm_virtgpu_map req;
    if (!copy_from_user(&req, (uintptr_t)user_req, sizeof(req)))
        return -14;

    if (req.handle == 0)
        return -22;

    spinlock_acquire(&g_drm_lock);
    drm_dumb_bo_t *bo = client_bo(c, req.handle);
    if (!bo) {
        spinlock_release(&g_drm_lock);
        return -22;
    }

    req.offset = bo->mmap_offset;
    spinlock_release(&g_drm_lock);

    if (!copy_to_user((uintptr_t)user_req, &req, sizeof(req)))
        return -14;

    return 0;
}

static int drm_ioctl_virtgpu_getparam(struct drm_virtgpu_getparam *param) {
    if (!param)
        return -22;

    struct drm_virtgpu_getparam kparam;
    if (!copy_from_user(&kparam, (uintptr_t)param, sizeof(kparam)))
        return -14;

    int value = 0;
    switch (kparam.param) {
    case VIRTGPU_PARAM_3D_FEATURES:
        value = virtio_gpu_has_virgl() ? 1 : 0;
        break;
    case VIRTGPU_PARAM_CAPSET_QUERY_FIX:
        value = virtio_gpu_has_virgl();
        break;
    case VIRTGPU_PARAM_CONTEXT_INIT:
        value = virtio_gpu_has_context_init();
        break;
    case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs:
        value = (int)virtio_gpu_get_supported_capsets();
        break;
    case VIRTGPU_PARAM_RESOURCE_BLOB:
    case VIRTGPU_PARAM_HOST_VISIBLE:
    case VIRTGPU_PARAM_CROSS_DEVICE:
    case VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME:
        value = 0;
        break;
    default:
        return -22;
    }

    uint64_t val64 = (uint64_t)value;
    if (!copy_to_user((uintptr_t)kparam.value, &val64, sizeof(uint64_t)))
        return -14; /* EFAULT */

    return 0;
}

static int drm_ioctl_virtgpu_resource_create(file_descriptor_t *file, struct drm_virtgpu_resource_create *user_rc) {
    if (!user_rc)
        return -22;

    struct drm_virtgpu_resource_create rc;
    if (!copy_from_user(&rc, (uintptr_t)user_rc, sizeof(rc)))
        return -14;

    if (rc.width == 0) rc.width = 1;
    if (rc.height == 0) rc.height = 1;

    if (rc.stride == 0) {
        rc.stride = ALIGN_UP(rc.width * 4, 64);
    }
    if (rc.size == 0) {
        rc.size = (uint32_t)ALIGN_UP((size_t)rc.stride * rc.height, PAGE_SIZE);
    }
    if (rc.size == 0) {
        rc.size = PAGE_SIZE;
    }

    size_t size = ALIGN_UP((size_t)rc.size, PAGE_SIZE);
    if (size > UINT32_MAX) return -22;
    drm_client_t *c = client(file);
    bool virgl = virtio_gpu_has_virgl();
    if (virgl || c->ctx_id) {
        int error = ensure_context(c, 0);
        if (error) return error;
    }
    size_t num_pages = size / PAGE_SIZE;

    spinlock_acquire(&g_drm_lock);

    drm_dumb_bo_t *bo = NULL;
    for (size_t i = 0; i < DRM_MAX_DUMB_BUFFERS; i++) {
        if (!g_dumb_buffers[i].allocated) {
            bo = &g_dumb_buffers[i];
            break;
        }
    }

    if (!bo) {
        spinlock_release(&g_drm_lock);
        return -12; /* ENOMEM */
    }

    uintptr_t phys = (uintptr_t)pmm_alloc_pages(num_pages);
    if (!phys) {
        spinlock_release(&g_drm_lock);
        return -12; /* ENOMEM */
    }

    void *virt = (void *)PHYS_TO_VIRT(phys);
    memset(virt, 0, size);

    uint32_t res_id = virtio_gpu_alloc_resource_id();

    bo->handle = g_next_bo_handle++;
    bo->width = rc.width;
    bo->height = rc.height;
    bo->bpp = 32;
    bo->pitch = rc.stride;
    bo->size = size;
    bo->num_pages = num_pages;
    bo->phys_pages = (uintptr_t *)kmalloc(sizeof(uintptr_t) * num_pages);
    if (!bo->phys_pages) {
        if (!bo->is_direct_vram) pmm_free_pages(phys, num_pages);
        memset(bo, 0, sizeof(*bo));
        spinlock_release(&g_drm_lock);
        return -12;
    }
    for (size_t i = 0; i < num_pages; i++) {
        bo->phys_pages[i] = phys + (i * PAGE_SIZE);
    }
    bo->kernel_virt = virt;
    bo->mmap_offset = ((uint64_t)bo->handle) << 12;
    bo->refcount = 1;
    bo->allocated = true;
    bo->is_direct_vram = false;
    bo->hw_res_handle = res_id;
    bo->is_3d = virgl;

    rc.res_handle = res_id;
    rc.bo_handle = bo->handle;
    rc.size = (uint32_t)size;
    bo->handle = 0;
    spinlock_release(&g_drm_lock);
    int ret = bo->is_3d ? virtio_gpu_create_3d_resource(c->ctx_id, res_id, rc.target, rc.format, rc.bind,
                            rc.width, rc.height, rc.depth, rc.array_size, rc.last_level,
                            rc.nr_samples, rc.flags, phys, size) : 0;
    spinlock_acquire(&g_drm_lock);
    if (ret) {
        bo->is_3d = ret == -16; /* retry unconfirmed retirement before freeing */
        drm_bo_unref_locked(bo);
    } else {
        bo->handle = rc.bo_handle;
        if (!copy_to_user((uintptr_t)user_rc, &rc, sizeof(rc))) {
            drm_bo_unref_locked(bo);
            ret = -14;
        } else client(file)->handles[bo - g_dumb_buffers] = true;
    }
    spinlock_release(&g_drm_lock);
    return ret;
}

static int drm_ioctl_virtgpu_resource_info(drm_client_t *c, struct drm_virtgpu_resource_info *user_ri) {
    if (!user_ri)
        return -22;

    struct drm_virtgpu_resource_info ri;
    if (!copy_from_user(&ri, (uintptr_t)user_ri, sizeof(ri)))
        return -14;

    if (ri.bo_handle == 0)
        return -22;

    spinlock_acquire(&g_drm_lock);
    drm_dumb_bo_t *bo = client_bo(c, ri.bo_handle);
    if (!bo) {
        spinlock_release(&g_drm_lock);
        return -2; /* ENOENT */
    }

    if (bo->is_3d && !virtio_gpu_has_virgl()) {
        spinlock_release(&g_drm_lock);
        return -5;
    }
    ri.res_handle = bo->hw_res_handle ? bo->hw_res_handle : bo->handle;
    ri.size = (uint32_t)bo->size;
    ri.blob_mem = 0;
    spinlock_release(&g_drm_lock);

    if (!copy_to_user((uintptr_t)user_ri, &ri, sizeof(ri)))
        return -14;

    return 0;
}

static int drm_ioctl_virtgpu_transfer(drm_client_t *c, uintptr_t user, bool upload) {
    /* Both ioctls use the same wire layout. */
    _Static_assert(sizeof(struct drm_virtgpu_3d_transfer_to_host) ==
                   sizeof(struct drm_virtgpu_3d_transfer_from_host), "transfer ABI");
    struct drm_virtgpu_3d_transfer_to_host args;
    if (!copy_from_user(&args, user, sizeof(args))) return -14;
    if (!args.bo_handle || !args.box.w || !args.box.h) return -22;
    spinlock_acquire(&g_drm_lock);
    drm_dumb_bo_t *bo = client_bo(c, args.bo_handle);
    spinlock_release(&g_drm_lock);
    if (!bo) return -2;
    if (args.offset >= bo->size) return -22;
    if (!bo->is_3d) {
        if (virtio_gpu_has_virgl()) return -22;
        if (upload) virtio_gpu_flush(args.box.x, args.box.y, args.box.w, args.box.h);
        return 0;
    }
    int drained = virgl_drain_bo(bo);
    if (drained) return drained;
    virtio_gpu_box_t box = {args.box.x, args.box.y, args.box.z, args.box.w, args.box.h,
                            args.box.d ? args.box.d : 1};
    return (upload ? virtio_gpu_transfer_to_host_3d : virtio_gpu_transfer_from_host_3d)(
        c->ctx_id, bo->hw_res_handle, args.offset, args.level, args.stride, args.layer_stride, &box);
}

typedef struct virgl_job {
    struct virgl_job *next;
    drm_client_t *client;
    drm_fence_t *fence;
    uint64_t buffers;
    size_t size;
    void *command;
} virgl_job_t;

static virgl_job_t *g_exec_head, **g_exec_tail = &g_exec_head;

/* The submitter hands off client ownership with the job. This keeps every
 * attachment and the context alive through DMA, including on last close.
 * No dependency waits or KMS operations may run on this worker. */
static int virgl_execute(virgl_job_t *job) {
    drm_fence_t *f = job->fence;
    int ret = virtio_gpu_submit_3d(job->client->ctx_id, job->command, job->size, f->id);
    spinlock_acquire(&g_drm_lock);
    for (unsigned i = 0; i < DRM_MAX_DUMB_BUFFERS; ++i) {
        if (!(job->buffers & (1ULL << i))) continue;
        --g_dumb_buffers[i].pending_jobs;
        if (ret) g_dumb_buffers[i].job_error = ret;
    }
    f->status = ret ? ret : 1;
    sync_notify(f->exports, f->status);
    for (drm_syncobj_t *obj = f->objects; obj; obj = obj->next)
        sync_notify(obj->exports, f->status);
    fence_put(f);
    spinlock_release(&g_drm_lock);
    virgl_unlock(job->client);
    wait_queue_wake_all(&g_sync_wait);
    kfree(job->command);
    kfree(job);
    return ret;
}

static void virgl_worker(void) {
    for (;;) {
        spinlock_acquire(&g_drm_lock);
        virgl_job_t *job = g_exec_head;
        if (!job) {
            wait_node_t waiter;
            wait_queue_prepare(&g_exec_wait, &waiter, NULL);
            spinlock_release(&g_drm_lock);
            wait_queue_commit_timeout(&g_exec_wait, &waiter, 0, false);
            continue;
        }
        g_exec_head = job->next;
        if (!g_exec_head) g_exec_tail = &g_exec_head;
        spinlock_release(&g_drm_lock);
        virgl_execute(job);
    }
}

static int virgl_start_worker(void) {
    static bool starting;
    static thread_t *worker;
    while (__atomic_test_and_set(&starting, __ATOMIC_ACQUIRE)) thread_sleep(1);
    if (!worker) worker = thread_create(process_get_by_pid(0), virgl_worker, false);
    int ret = worker ? 0 : -12;
    __atomic_clear(&starting, __ATOMIC_RELEASE);
    return ret;
}

typedef struct {
    drm_syncobj_t *obj;
    drm_fence_t *dependency;
    bool reset;
} virgl_sync_t;

static int virgl_sync_array(drm_client_t *c, virgl_sync_t *slots, uintptr_t base,
                            uint32_t count, uint32_t stride, bool input) {
    for (uint32_t i = 0; i < count; ++i) {
        struct drm_virtgpu_execbuffer_syncobj entry;
        uint64_t offset = (uint64_t)i * stride;
        if (base + offset < base || !copy_from_user(&entry, base + offset, sizeof(entry))) return -14;
        if (entry.point || (entry.flags & ~(input ? VIRTGPU_EXECBUF_SYNCOBJ_FLAGS : 0))) return -22;
        spinlock_acquire(&g_drm_lock);
        drm_syncobj_t *obj = sync_lookup(c, entry.handle);
        if (obj) {
            ++obj->refs;
            slots[i].obj = obj;
            slots[i].reset = entry.flags & VIRTGPU_EXECBUF_SYNCOBJ_RESET;
            if (input && obj->fence) {
                slots[i].dependency = obj->fence;
                ++obj->fence->refs;
            }
        }
        spinlock_release(&g_drm_lock);
        if (!obj) return -2;
        if (input && !slots[i].dependency) return -22;
    }
    return 0;
}

static int virgl_dependencies(file_descriptor_t *file, struct drm_virtgpu_execbuffer *req,
                              virgl_sync_t *slots) {
    drm_client_t *c = client(file);
    int ret = virgl_sync_array(c, slots, req->in_syncobjs, req->num_in_syncobjs, req->syncobj_stride, true);
    if (!ret && req->num_out_syncobjs)
        ret = virgl_sync_array(c, slots + req->num_in_syncobjs, req->out_syncobjs,
                               req->num_out_syncobjs, req->syncobj_stride, false);
    if (ret) return ret;
    drm_fence_t *in = NULL;
    if (req->flags & VIRTGPU_EXECBUF_FENCE_FD_IN) {
        file_descriptor_t *fd = fd_get(sched_get_current_process(), req->fence_fd);
        if (!fd) return -9;
        if (fd->node && fd->node->ops == &g_syncfile_ops) {
            drm_sync_export_t *e = fd->node->device_data;
            spinlock_acquire(&g_drm_lock);
            in = e->fence;
            ++in->refs;
            spinlock_release(&g_drm_lock);
        }
        fd_release(fd);
        if (!in) return -22;
    }
    /* No client, KMS or control-queue ownership while waiting. */
    spinlock_acquire(&g_drm_lock);
    for (uint32_t i = 0; !ret && i <= req->num_in_syncobjs; ++i) {
        drm_fence_t *f = i == req->num_in_syncobjs ? in : slots[i].dependency;
        if (!f) continue;
        while (!ret && !f->status) ret = sync_sleep(file, 0, false);
        if (!ret && f->status < 0) ret = f->status;
    }
    fence_put(in);
    spinlock_release(&g_drm_lock);
    return ret;
}

static int virgl_buffers(virgl_job_t *job, uint32_t *handles, uint32_t count) {
    spinlock_acquire(&g_drm_lock);
    _Static_assert(DRM_MAX_DUMB_BUFFERS <= 64, "BO slot bitmap");
    for (uint32_t i = 0; i < count; ++i) {
        drm_dumb_bo_t *bo = client_bo(job->client, handles[i]);
        if (!bo || !bo->is_3d || !bo->hw_res_handle || (job->buffers & (1ULL << (bo - g_dumb_buffers)))) {
            spinlock_release(&g_drm_lock);
            return bo ? -22 : -2;
        }
        job->buffers |= 1ULL << (bo - g_dumb_buffers);
    }
    spinlock_release(&g_drm_lock);

    return 0;
}

static int drm_ioctl_virtgpu_execbuffer(file_descriptor_t *file, uintptr_t user) {
    struct drm_virtgpu_execbuffer req;
    if (!copy_from_user(&req, user, sizeof(req))) return -14;
    if (!req.size || !req.command || req.size > 512 * 1024 || (req.size & 3) ||
        (req.flags & ~(VIRTGPU_EXECBUF_FENCE_FD_IN | VIRTGPU_EXECBUF_FENCE_FD_OUT)) || req.ring_idx ||
        req.num_bo_handles > DRM_MAX_DUMB_BUFFERS || req.num_in_syncobjs > DRM_MAX_SYNCOBJS ||
        req.num_out_syncobjs > DRM_MAX_SYNCOBJS) return -22;
    uint32_t count = req.num_in_syncobjs + req.num_out_syncobjs;
    if (count && req.syncobj_stride < sizeof(struct drm_virtgpu_execbuffer_syncobj)) return -22;
    uint32_t handles[DRM_MAX_DUMB_BUFFERS];
    if (req.num_bo_handles && !copy_from_user(handles, req.bo_handles, req.num_bo_handles * sizeof(*handles)))
        return -14;

    drm_client_t *c = client(file);
    bool output = req.flags & VIRTGPU_EXECBUF_FENCE_FD_OUT;
    bool async = output || req.num_out_syncobjs;
    virgl_job_t *job = kzalloc(sizeof(*job));
    if (!job) return -12;
    job->client = c;
    job->size = req.size;
    job->command = kmalloc(req.size);
    job->fence = kzalloc(sizeof(*job->fence));
    virgl_sync_t *slots = count ? kzalloc(count * sizeof(*slots)) : NULL;
    int ret = -12;
    if (!job->command || !job->fence || (count && !slots)) goto fail;
    job->fence->refs = 1;
    if (!copy_from_user(job->command, req.command, req.size)) { ret = -14; goto fail; }
    if (count || (req.flags & VIRTGPU_EXECBUF_FENCE_FD_IN)) {
        ret = virgl_dependencies(file, &req, slots);
        if (ret) goto cleanup;
    }

    virgl_lock(c);
    ret = virgl_buffers(job, handles, req.num_bo_handles);
    if (!ret) ret = ensure_context(c, 0);
    if (!ret && async) ret = virgl_start_worker();
    if (!ret) {
        job->fence->id = virtio_gpu_alloc_fence_id();
        /* Last fallible step. Once an fd escapes we must retire its fence. */
        if (output) ret = sync_export(c, 0, true, job->fence, user, &req, sizeof(req), &req.fence_fd);
    }
    if (ret) virgl_unlock(c);
cleanup:
    spinlock_acquire(&g_drm_lock);
    for (uint32_t i = 0; i < count; ++i) {
        virgl_sync_t *s = &slots[i];
        if (!s->obj) continue;
        if (!ret) {
            if (i >= req.num_in_syncobjs) sync_replace(s->obj, job->fence);
            else if (s->reset && s->obj->fence == s->dependency) sync_replace(s->obj, NULL);
        }
        fence_put(s->dependency);
        sync_put(s->obj);
    }
    if (!ret) {
        for (unsigned i = 0; i < DRM_MAX_DUMB_BUFFERS; ++i) {
            if (!(job->buffers & (1ULL << i))) continue;
            if (!g_dumb_buffers[i].pending_jobs++) g_dumb_buffers[i].job_error = 0;
        }
        if (async) {
            *g_exec_tail = job;
            g_exec_tail = &job->next;
        }
    }
    spinlock_release(&g_drm_lock);
    if (!ret) {
        kfree(slots);
        if (!async) return virgl_execute(job);
        wait_queue_wake_one(&g_exec_wait);
        return 0;
    }
fail:
    kfree(slots);
    kfree(job->fence);
    kfree(job->command);
    kfree(job);
    return ret;
}

static int drm_ioctl_virtgpu_wait(file_descriptor_t *file, struct drm_virtgpu_3d_wait *user_args) {
    if (!user_args)
        return -22;

    struct drm_virtgpu_3d_wait args;
    if (!copy_from_user(&args, (uintptr_t)user_args, sizeof(args)))
        return -14;

    if (!args.handle || (args.flags & ~VIRTGPU_WAIT_NOWAIT))
        return -22;

    spinlock_acquire(&g_drm_lock);
    int ret = 0;
    while (!ret) {
        drm_dumb_bo_t *bo = client_bo(client(file), args.handle);
        if (!bo) ret = -2;
        else if (bo->is_3d && !virtio_gpu_has_virgl()) ret = -5;
        else if (!bo->pending_jobs) { ret = bo->job_error; break; }
        else if (args.flags & VIRTGPU_WAIT_NOWAIT) ret = -16;
        else ret = sync_sleep(file, 0, false);
    }
    spinlock_release(&g_drm_lock);
    return ret;
}

static int drm_ioctl_virtgpu_get_caps(struct drm_virtgpu_get_caps *user_args) {
    if (!user_args)
        return -22;

    struct drm_virtgpu_get_caps args;
    if (!copy_from_user(&args, (uintptr_t)user_args, sizeof(args)))
        return -14;

    if (args.size == 0 || args.addr == 0)
        return -22;

    if (!virtio_gpu_has_virgl())
        return -38; /* ENOSYS */

    void *kbuf = kmalloc(args.size);
    if (!kbuf)
        return -12;

    int ret_size = virtio_gpu_get_caps(args.cap_set_id, args.cap_set_ver, kbuf, args.size);
    if (ret_size < 0) {
        kfree(kbuf);
        return -22;
    }

    if (!copy_to_user((uintptr_t)args.addr, kbuf, (size_t)ret_size)) {
        kfree(kbuf);
        return -14; /* EFAULT */
    }

    kfree(kbuf);
    return 0;
}

static int drm_ioctl_virtgpu_context_init(drm_client_t *c, uintptr_t user) {
    struct drm_virtgpu_context_init init;
    if (!copy_from_user(&init, user, sizeof(init))) return -14;
    if (c->ctx_id) return virtio_gpu_has_virgl() ? -17 : -5;
    if (!virtio_gpu_has_context_init()) return -95;
    /* Only capset selection is negotiated. A second parameter would be
     * a duplicate or require rings, polling or explicit naming support. */
    if (init.pad || init.num_params > 1) return -22;
    if (!init.num_params) return ensure_context(c, 0);
    struct drm_virtgpu_context_set_param p;
    if (!copy_from_user(&p, init.ctx_set_params, sizeof(p))) return -14;
    if (p.param != VIRTGPU_CONTEXT_PARAM_CAPSET_ID || p.value >= 32 ||
        !(virtio_gpu_get_supported_capsets() & (1U << p.value))) return -22;
    return ensure_context(c, (uint32_t)p.value);
}

/* ==============================================================================
 * DRM Ioctl Dispatchers
 * ============================================================================== */

static void release_display(file_descriptor_t *file) {
    if (g_master != file) return;
    if (g_virtual) virtio_gpu_cursor_release();
    g_master = NULL;
    spinlock_acquire(&g_drm_lock);
    clear_crtc();
    spinlock_release(&g_drm_lock);
    reset_timeline();
    /* Populate the console before re-enabling a blanked plane. */
    fb_set_graphics_mode(false);
    if (g_intel && i915_console_restore()) refresh_backend();
    if (g_virtual && virtio_gpu_is_active()) virtio_gpu_resume_console();
    if (g_virtual) rebuild_virtual_modes();
    g_dpms = DRM_MODE_DPMS_ON;
}

static int drm_dispatch(file_descriptor_t *file, uint64_t request, void *argp) {
    if (!g_drm_initialized) {
        drm_init();
    }

    switch (request) {
    case DRM_IOCTL_VERSION:
        return drm_ioctl_version((struct drm_version *)argp);

    case DRM_IOCTL_GET_CAP:
        return drm_ioctl_get_cap((struct drm_get_cap *)argp);

    case DRM_IOCTL_SET_CLIENT_CAP: {
        struct drm_set_client_cap cap;
        if (!copy_from_user(&cap, (uintptr_t)argp, sizeof(cap))) return -14;
        /* Legacy KMS only: do not let modesetting select atomic commits. */
        return (cap.capability == 1 || cap.capability == 2) && cap.value <= 1 ? 0 : -22;
    }
    case DRM_IOCTL_SET_MASTER:
        if (g_master && g_master != file) return -16;
        g_master = file;
        fb_set_graphics_mode(true);
        return 0;

    case DRM_IOCTL_DROP_MASTER:
        if (g_master != file) return -13;
        release_display(file);
        return 0;

    case DRM_IOCTL_MODE_GETRESOURCES:
        return drm_ioctl_get_resources((struct drm_mode_card_res *)argp);

    case DRM_IOCTL_MODE_GETCONNECTOR:
        return drm_ioctl_get_connector((struct drm_mode_get_connector *)argp);

    case DRM_IOCTL_MODE_GETENCODER:
        return drm_ioctl_get_encoder((struct drm_mode_get_encoder *)argp);

    case DRM_IOCTL_MODE_GETCRTC:
        return drm_ioctl_get_crtc((struct drm_mode_crtc *)argp);

    case DRM_IOCTL_MODE_SETCRTC:
        return drm_ioctl_set_crtc(file, (struct drm_mode_crtc *)argp);

    case DRM_IOCTL_MODE_CREATE_DUMB:
        return drm_ioctl_create_dumb(file, (struct drm_mode_create_dumb *)argp);

    case DRM_IOCTL_MODE_MAP_DUMB:
        return drm_ioctl_map_dumb(client(file), argp);

    case DRM_IOCTL_MODE_DESTROY_DUMB:
    case DRM_IOCTL_GEM_CLOSE: {
        uint32_t handle;
        if (!copy_from_user(&handle, (uintptr_t)argp, sizeof(handle))) return -14;
        return close_handle(file, handle);
    }

    case DRM_IOCTL_MODE_ADDFB:
        return drm_ioctl_add_fb(file, (struct drm_mode_fb_cmd *)argp);

    case DRM_IOCTL_MODE_ADDFB2:
        return drm_ioctl_add_fb2(file, (struct drm_mode_fb_cmd2 *)argp);

    case DRM_IOCTL_MODE_RMFB:
        return drm_ioctl_rm_fb(file, (uint32_t *)argp);

    case DRM_IOCTL_MODE_PAGE_FLIP:
        return drm_ioctl_page_flip(file, argp);

    case DRM_IOCTL_MODE_DIRTYFB:
        return drm_ioctl_dirty_fb(file, (struct drm_mode_fb_dirty_cmd *)argp);

    case DRM_IOCTL_PRIME_HANDLE_TO_FD:
        return drm_ioctl_prime_handle_to_fd(file, (struct drm_prime_handle *)argp);

    case DRM_IOCTL_PRIME_FD_TO_HANDLE:
        return drm_ioctl_prime_fd_to_handle(file, (struct drm_prime_handle *)argp);

    case DRM_IOCTL_WAIT_VBLANK:
        return drm_ioctl_wait_vblank(file, (union drm_wait_vblank *)argp);
    case DRM_IOCTL_CRTC_GET_SEQUENCE:
        return drm_ioctl_crtc_get_sequence(argp);
    case DRM_IOCTL_CRTC_QUEUE_SEQUENCE:
        return drm_ioctl_crtc_queue_sequence(file, argp);

    case DRM_IOCTL_SYNCOBJ_CREATE:
        return drm_ioctl_syncobj_create(client(file), (uintptr_t)argp);

    case DRM_IOCTL_SYNCOBJ_DESTROY:
        return drm_ioctl_syncobj_destroy(client(file), (uintptr_t)argp);

    case DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD_V1:
    case DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD:
        return drm_ioctl_syncobj_handle_to_fd(client(file), (uintptr_t)argp, (request >> 16) & 0x3fff);

    case DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE_V1:
    case DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE:
        return drm_ioctl_syncobj_fd_to_handle(client(file), (uintptr_t)argp, (request >> 16) & 0x3fff);

    case DRM_IOCTL_SYNCOBJ_WAIT_V1:
    case DRM_IOCTL_SYNCOBJ_WAIT:
        return drm_ioctl_syncobj_wait(file, (uintptr_t)argp, (request >> 16) & 0x3fff);

    case DRM_IOCTL_SYNCOBJ_SIGNAL:
    case DRM_IOCTL_SYNCOBJ_RESET:
        return drm_ioctl_syncobj_array(client(file), (uintptr_t)argp, request == DRM_IOCTL_SYNCOBJ_SIGNAL);

    case DRM_IOCTL_MODE_GETPLANERESOURCES:
        return drm_ioctl_get_plane_res((struct drm_mode_get_plane_res *)argp);

    case DRM_IOCTL_MODE_GETPLANE:
        return drm_ioctl_get_plane((struct drm_mode_get_plane *)argp);

    case DRM_IOCTL_MODE_SETPLANE:
        return drm_ioctl_set_plane(file, (struct drm_mode_set_plane *)argp);

    case DRM_IOCTL_MODE_OBJ_GETPROPERTIES:
        return drm_ioctl_obj_get_properties((struct drm_mode_obj_get_properties *)argp);

    case DRM_IOCTL_MODE_OBJ_SETPROPERTY:
        return drm_ioctl_obj_set_property(file, argp);

    case DRM_IOCTL_MODE_CURSOR:
    case DRM_IOCTL_MODE_CURSOR2:
        return drm_ioctl_cursor(file, argp, request == DRM_IOCTL_MODE_CURSOR2);

    case DRM_IOCTL_MODE_ATOMIC:
        return -95; /* Only legacy KMS commits are supported. */

    case DRM_IOCTL_MODE_CREATEPROPBLOB:
        return drm_ioctl_create_blob((struct drm_mode_create_blob *)argp);

    case DRM_IOCTL_MODE_GETPROPBLOB:
        return drm_ioctl_get_prop_blob((struct drm_mode_get_blob *)argp);

    case DRM_IOCTL_MODE_DESTROYPROPBLOB:
        return drm_ioctl_destroy_blob((struct drm_mode_destroy_blob *)argp);

    case DRM_IOCTL_MODE_GETPROPERTY:
        return drm_ioctl_get_property((struct drm_mode_get_property *)argp);

    case DRM_IOCTL_MODE_SETPROPERTY:
        return drm_ioctl_set_property(file, argp);

    case DRM_IOCTL_MODE_SETGAMMA:
        return drm_ioctl_set_gamma((struct drm_mode_crtc_lut *)argp);

    case DRM_IOCTL_MODE_CREATE_LEASE:
        return drm_ioctl_create_lease((struct drm_mode_create_lease *)argp);

    case DRM_IOCTL_MODE_LIST_LESSEES:
        return drm_ioctl_list_lessees((struct drm_mode_list_lessees *)argp);

    case DRM_IOCTL_MODE_REVOKE_LEASE:
        return drm_ioctl_revoke_lease((struct drm_mode_revoke_lease *)argp);

    case DRM_IOCTL_VIRTGPU_MAP:
        return drm_ioctl_virtgpu_map(client(file), argp);

    case DRM_IOCTL_VIRTGPU_GETPARAM:
        return drm_ioctl_virtgpu_getparam((struct drm_virtgpu_getparam *)argp);

    case DRM_IOCTL_VIRTGPU_RESOURCE_CREATE:
        return drm_ioctl_virtgpu_resource_create(file, (struct drm_virtgpu_resource_create *)argp);

    case DRM_IOCTL_VIRTGPU_RESOURCE_INFO:
        return drm_ioctl_virtgpu_resource_info(client(file), argp);

    case DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST:
    case DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST:
        return drm_ioctl_virtgpu_transfer(client(file), (uintptr_t)argp, request == DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST);

    case DRM_IOCTL_VIRTGPU_EXECBUFFER:
        return drm_ioctl_virtgpu_execbuffer(file, (uintptr_t)argp);

    case DRM_IOCTL_VIRTGPU_WAIT:
        return drm_ioctl_virtgpu_wait(file, argp);

    case DRM_IOCTL_VIRTGPU_GET_CAPS:
        return drm_ioctl_virtgpu_get_caps((struct drm_virtgpu_get_caps *)argp);

    case DRM_IOCTL_VIRTGPU_CONTEXT_INIT:
        return drm_ioctl_virtgpu_context_init(client(file), (uintptr_t)argp);

    /* Intel i915 Graphics Driver IOCTLs */
    case DRM_IOCTL_I915_GEM_EXECBUFFER:
    case DRM_IOCTL_I915_GEM_EXECBUFFER2:
        return -25; /* Kernel-only BCS, no isolated user contexts. */
    case DRM_IOCTL_I915_GEM_CREATE:
        return create_intel_bo(file, argp);
    case DRM_IOCTL_I915_GETPARAM:
    case DRM_IOCTL_I915_GEM_PREAD:
    case DRM_IOCTL_I915_GEM_PWRITE:
    case DRM_IOCTL_I915_GEM_MMAP:
    case DRM_IOCTL_I915_GEM_MMAP_GTT:
    case DRM_IOCTL_I915_GEM_MMAP_OFFSET:
    case DRM_IOCTL_I915_GEM_SET_TILING:
    case DRM_IOCTL_I915_GEM_GET_TILING:
    case DRM_IOCTL_I915_GEM_GET_APERTURE:
    case DRM_IOCTL_I915_GEM_SET_DOMAIN:
    case DRM_IOCTL_I915_GEM_BUSY:
    case DRM_IOCTL_I915_GEM_MADVISE:
    case DRM_IOCTL_I915_GEM_WAIT:
    case DRM_IOCTL_I915_GEM_SET_CACHING:
    case DRM_IOCTL_I915_GEM_GET_CACHING:
        return intel_ioctl(file, (uint32_t)request, argp);

    default:
        klog_warn("DRM: Unsupported ioctl 0x%lx", request);
        return -22; /* EINVAL */
    }
}

int drm_ioctl(file_descriptor_t *file, uint64_t request, void *argp) {
    drm_client_t *c = get_client(file);
    if (!c) return -12;
    switch (request) {
    case DRM_IOCTL_MODE_DESTROY_DUMB:
    case DRM_IOCTL_GEM_CLOSE:
    case DRM_IOCTL_VIRTGPU_CONTEXT_INIT:
    case DRM_IOCTL_VIRTGPU_RESOURCE_CREATE:
    case DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST:
    case DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST: {
        virgl_lock(c);
        int result = drm_dispatch(file, request, argp);
        virgl_unlock(c);
        return result;
    }
    case DRM_IOCTL_GET_CAP:
    case DRM_IOCTL_MODE_GETRESOURCES:
    case DRM_IOCTL_MODE_GETPROPERTY:
    case DRM_IOCTL_MODE_GETPROPBLOB:
    case DRM_IOCTL_MODE_OBJ_GETPROPERTIES:
    case DRM_IOCTL_MODE_SETPROPERTY:
    case DRM_IOCTL_MODE_OBJ_SETPROPERTY:
    case DRM_IOCTL_MODE_GETCONNECTOR:
    case DRM_IOCTL_MODE_GETENCODER:
    case DRM_IOCTL_MODE_GETCRTC:
    case DRM_IOCTL_MODE_CURSOR:
    case DRM_IOCTL_MODE_CURSOR2:
    case DRM_IOCTL_MODE_SETCRTC:
    case DRM_IOCTL_MODE_SETPLANE:
    case DRM_IOCTL_MODE_PAGE_FLIP:
    case DRM_IOCTL_SET_MASTER:
    case DRM_IOCTL_DROP_MASTER:
    case DRM_IOCTL_MODE_ADDFB:
    case DRM_IOCTL_MODE_ADDFB2:
    case DRM_IOCTL_MODE_RMFB:
    case DRM_IOCTL_MODE_DIRTYFB:
    case DRM_IOCTL_WAIT_VBLANK:
    case DRM_IOCTL_CRTC_GET_SEQUENCE:
    case DRM_IOCTL_CRTC_QUEUE_SEQUENCE:
    case DRM_IOCTL_MODE_GETPLANE:
        break;
    default:
        return drm_dispatch(file, request, argp);
    }
    kms_lock();
    if (g_virtual && (request == DRM_IOCTL_MODE_GETCONNECTOR || request == DRM_IOCTL_MODE_GETRESOURCES ||
                      request == DRM_IOCTL_MODE_SETCRTC))
        virtio_gpu_probe_output();
    refresh_backend();
    bool display = request == DRM_IOCTL_MODE_SETCRTC || request == DRM_IOCTL_MODE_SETPLANE ||
                   request == DRM_IOCTL_MODE_PAGE_FLIP;
    bool property = request == DRM_IOCTL_MODE_SETPROPERTY || request == DRM_IOCTL_MODE_OBJ_SETPROPERTY;
    bool recovering = recovering_clock();
    int ret = (property || (display && g_master)) && g_master != file ? -13 : drm_dispatch(file, request, argp);
    if (display && !ret && !g_master) g_master = file;
    /* Keep probing even if the last pending vblank just completed and
     * userspace stopped submitting flips. Allocation failure still leaves
     * demand-driven sampling available to subsequent ioctls. */
    if (recovering_clock() && (!recovering || !g_worker) && ensure_presentation_worker())
        wait_queue_wake_one(&g_work);
    if (g_virtual) refresh_backend();
    kms_unlock();
    return ret;
}

int drm_render_ioctl(file_descriptor_t *file, uint64_t request, void *argp) {
    switch (request) {
    /* Render nodes explicitly forbid mode setting and master ioctls */
    case DRM_IOCTL_MODE_CURSOR:
    case DRM_IOCTL_MODE_CURSOR2:
    case DRM_IOCTL_MODE_SETPROPERTY:
    case DRM_IOCTL_MODE_OBJ_SETPROPERTY:
    case DRM_IOCTL_CRTC_GET_SEQUENCE:
    case DRM_IOCTL_CRTC_QUEUE_SEQUENCE:
    case DRM_IOCTL_SET_MASTER:
    case DRM_IOCTL_DROP_MASTER:
    case DRM_IOCTL_MODE_SETPLANE:
    case DRM_IOCTL_MODE_ATOMIC:
    case DRM_IOCTL_MODE_SETCRTC:
    case DRM_IOCTL_MODE_PAGE_FLIP:
        return -13; /* EACCES */

    default:
        return drm_ioctl(file, request, argp);
    }
}

int drm_mmap(void *addr, size_t length, int prot, int flags, off_t offset, void **out_vaddr) {
    if (!out_vaddr || length == 0)
        return -22;

    uint32_t handle = (uint32_t)(offset >> 12);
    if (i915_get_device() && (uint64_t)offset >= 0x200000000ULL)
        handle = (uint32_t)(((uint64_t)offset - 0x200000000ULL) >> 16);
    spinlock_acquire(&g_drm_lock);
    drm_dumb_bo_t *bo = drm_find_bo(handle);
    if (!bo || !bo->allocated || ((g_intel || bo->i915_gtt_offset) && bo->mmap_offset != (uint64_t)offset)) {
        spinlock_release(&g_drm_lock);
        return -22;
    }

    int ret = drm_mmap_bo_locked(bo, addr, length, prot, flags, out_vaddr);
    spinlock_release(&g_drm_lock);
    return ret;
}

void drm_release(file_descriptor_t *file) {
    kms_lock();
    /* All syscall pins are gone. Remove KMS work before draining Virgl. */
    drm_client_t *c = __atomic_exchange_n(&file->private_data, NULL, __ATOMIC_ACQ_REL);
    if (c && c->reserved) {
        drm_client_t **link = &g_pending;
        while (*link && *link != c) link = &(*link)->next;
        if (*link) unlink_pending(link);
    }
    release_display(file);
    spinlock_acquire(&g_drm_lock);
    for (size_t i = 0; i < DRM_MAX_FBS; ++i)
        if (g_framebuffers[i].allocated && g_framebuffers[i].owner == file)
            remove_fb_locked(&g_framebuffers[i]);
    spinlock_release(&g_drm_lock);
    kms_unlock();
    if (c) {
        /* A queued job owns virgl_busy until its last access to c. */
        virgl_lock(c);
        /* CTX_DESTROY releases this file's attachments, not the resources
         * still referenced by dma-bufs or other clients. */
        if (c->ctx_id && virtio_gpu_has_virgl() && virtio_gpu_destroy_context(c->ctx_id))
            klog_warn("DRM: failed to destroy Virgl context %u", c->ctx_id);
        spinlock_acquire(&g_drm_lock);
        for (size_t i = 0; i < DRM_MAX_DUMB_BUFFERS; ++i)
            if (c->handles[i]) drm_bo_unref_locked(&g_dumb_buffers[i]);
        for (size_t i = 0; i < DRM_MAX_SYNCOBJS; ++i)
            if (c->sync[i].obj) sync_put(c->sync[i].obj);
        spinlock_release(&g_drm_lock);
        pmm_free_page(VIRT_TO_PHYS(c));
    }
}
