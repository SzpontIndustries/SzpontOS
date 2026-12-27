/* Ivy Bridge fixed-link takeover. (C) Copyright by Szpont Industries. */
#include <drivers/i915/i915_drv.h>
#include <drivers/framebuffer.h>
#include <drivers/rtc.h>
#include <kernel/kprint.h>
#include <kernel/string.h>
#include <sched/thread.h>

#define PIPECONF 0x70008
#define FRAMECOUNT 0x70040
#define TILEOFF 0x701a4
#define SURFLIVE 0x701ac
#define ADDRESS 0xfffff000u
#define PIPE_RUNNING (3u << 30)
#define FORMAT_MASK (15u << 26)
#define TRICKLE_FEED_DISABLE (1u << 14)
#define PIPE_REG(reg) ((reg) + dev->pipe * 0x1000)

typedef struct {
    uint32_t control, stride, linear, tile, surface;
} plane_t;

static bool running(i915_device_t *dev) {
    uint32_t conf = i915_read32(PIPE_REG(PIPECONF));
    return (conf & (PIPE_RUNNING | (7u << 21))) == PIPE_RUNNING;
}

static bool next_frame(i915_device_t *dev, uint32_t frame, uint32_t surface, i915_latch_t *completion) {
    uint64_t start = rtc_get_monotonic_ns();
    do {
        if (!running(dev)) return false;
        uint32_t current = i915_read32(PIPE_REG(FRAMECOUNT));
        if (current != frame && (i915_read32(PIPE_REG(SURFLIVE)) & ADDRESS) == (surface & ADDRESS)) {
            if (!completion) return true;
            /* Bracket the live address and its observation time with the same MSC. */
            uint64_t now = rtc_get_monotonic_ns();
            if (current == i915_read32(PIPE_REG(FRAMECOUNT)) && running(dev) &&
                (i915_read32(PIPE_REG(DSPACNTR)) & DISPPLANE_ENABLE)) {
                *completion = (i915_latch_t){current, now};
                return true;
            }
        }
        /* During boot the scheduler has not started yet. */
        if (dev->active) thread_sleep(1);
        else __asm__ volatile("pause");
    } while (rtc_get_monotonic_ns() - start < 100000000);
    return false;
}

static bool read_pipe(i915_device_t *dev, plane_t *old) {
    if (!running(dev)) return false;
    old->control = i915_read32(PIPE_REG(DSPACNTR));
    unsigned format = (old->control & FORMAT_MASK) >> 26;
    if (!(old->control & DISPPLANE_ENABLE) || (format != 6 && format != 7 && format != 14 && format != 15))
        return false;
    old->stride = i915_read32(PIPE_REG(DSPSTRIDE));
    old->linear = i915_read32(PIPE_REG(DSPALINOFF));
    old->tile = i915_read32(PIPE_REG(TILEOFF));
    old->surface = i915_read32(PIPE_REG(DSPASURF));
    uint32_t src = i915_read32(PIPE_REG(PIPEASRC));
    uint32_t ht = i915_read32(PIPE_REG(HTOTAL_A)), hs = i915_read32(PIPE_REG(HSYNC_A));
    uint32_t vt = i915_read32(PIPE_REG(VTOTAL_A)), vs = i915_read32(PIPE_REG(VSYNC_A));
    struct drm_mode_modeinfo *m = &dev->mode;
    *m = (struct drm_mode_modeinfo){
        .hdisplay = (ht & 0xffff) + 1, .htotal = (ht >> 16) + 1,
        .hsync_start = (hs & 0xffff) + 1, .hsync_end = (hs >> 16) + 1,
        .vdisplay = (vt & 0xffff) + 1, .vtotal = (vt >> 16) + 1,
        .vsync_start = (vs & 0xffff) + 1, .vsync_end = (vs >> 16) + 1,
        .type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED
    };
    if (m->hdisplay < 320 || m->hdisplay > 4096 || m->vdisplay < 200 || m->vdisplay > 4096 ||
        (src >> 16) + 1 != m->hdisplay || (src & 0xffff) + 1 != m->vdisplay ||
        m->hdisplay > m->hsync_start || m->hsync_start >= m->hsync_end || m->hsync_end > m->htotal ||
        m->vdisplay > m->vsync_start || m->vsync_start >= m->vsync_end || m->vsync_end > m->vtotal ||
        old->stride < 4u * m->hdisplay || old->stride > 32768 ||
        (old->surface & ADDRESS) + (uint64_t)old->linear + (uint64_t)old->stride * m->vdisplay > dev->aperture_size)
        return false;
    /* Measure the inherited dot clock without changing PLL, FDI or ports. */
    if (!next_frame(dev, i915_read32(PIPE_REG(FRAMECOUNT)), old->surface, NULL)) return false;
    uint64_t start = rtc_get_monotonic_ns();
    for (unsigned i = 0; i < 3; ++i)
        if (!next_frame(dev, i915_read32(PIPE_REG(FRAMECOUNT)), old->surface, NULL)) return false;
    uint64_t elapsed = rtc_get_monotonic_ns() - start;
    if (elapsed < 10000000 || elapsed > 150000000) return false;
    m->clock = ((uint64_t)m->htotal * m->vtotal * 3000000 + elapsed / 2) / elapsed;
    m->vrefresh = (3000000000ULL + elapsed / 2) / elapsed;
    ksnprintf(m->name, sizeof(m->name), "%ux%u", m->hdisplay, m->vdisplay);
    dev->pitch = (m->hdisplay * 4u + 63) & ~63u;
    dev->control = (old->control & ((1u << 30) | (1u << 24))) | DISPPLANE_ENABLE |
                   DISPPLANE_PIXFORMAT_BGRX8888 | TRICKLE_FEED_DISABLE;
    return true;
}

static bool latch(i915_device_t *dev, plane_t state, i915_latch_t *completion) {
    __asm__ volatile("mfence" ::: "memory");
    i915_write32(PIPE_REG(DSPSTRIDE), state.stride);
    i915_write32(PIPE_REG(DSPALINOFF), state.linear);
    i915_write32(PIPE_REG(TILEOFF), state.tile);
    i915_write32(PIPE_REG(DSPACNTR), state.control);
    /* A distinct back buffer can go live during the posting read. */
    uint32_t frame = completion ? i915_read32(PIPE_REG(FRAMECOUNT)) : 0;
    i915_write32(PIPE_REG(DSPASURF), state.surface);
    i915_posting_read(PIPE_REG(DSPASURF));
    if (!completion) frame = i915_read32(PIPE_REG(FRAMECOUNT));
    if (!next_frame(dev, frame, state.surface, completion)) return false;
    dev->live = state.surface;
    dev->live_pitch = state.stride;
    dev->uncertain = false;
    dev->blanked = false;
    return true;
}

static bool valid_surface(i915_device_t *dev, uint32_t offset, uint32_t pitch, size_t size) {
    unsigned w = dev->mode.hdisplay, h = dev->mode.vdisplay;
    uint64_t bytes = (uint64_t)pitch * h;
    return w && h && w <= 4096 && h <= 4096 && pitch >= 4 * w && pitch <= 16384 &&
           !(pitch & 63) && offset && !(offset & 4095) && offset >= dev->aperture_size &&
           bytes <= size && (uint64_t)offset + bytes <= dev->gtt_total_size;
}

/* DRM holds the source reference across the entire KMS operation. Resolve
 * only the base of an actual linear BO, never an arbitrary GGTT address. */
static const uint32_t *source(i915_device_t *dev, uint32_t offset, uint32_t pitch) {
    const uint32_t *pixels = NULL;
    spinlock_acquire(&dev->lock);
    for (unsigned i = 0; i < I915_MAX_BOS; ++i) {
        i915_gem_bo_t *bo = dev->bos[i];
        if (!bo || bo->gtt_offset != offset) continue;
        if (bo->tiling_mode == I915_TILING_NONE && valid_surface(dev, offset, pitch, bo->size) &&
            bo->num_pages >= ((size_t)pitch * dev->mode.vdisplay + 4095) / 4096)
            pixels = bo->vaddr;
        break;
    }
    spinlock_release(&dev->lock);
    return pixels;
}

static bool valid_buffer(i915_device_t *dev, const i915_buffer_t *buf) {
    return buf->cpu && valid_surface(dev, buf->offset, dev->pitch, buf->size);
}

static void copy_rect(i915_device_t *dev, i915_buffer_t *dst, const uint32_t *src,
                      unsigned pitch, unsigned x, unsigned y, unsigned w, unsigned h) {
    for (unsigned row = y; row < y + h; ++row) {
        uint32_t *line = dst->cpu + row * (dev->pitch / 4) + x;
        memcpy(line, src + row * (pitch / 4) + x, w * 4);
        i915_flush_range(line, w * 4);
    }
}

static void init_blitter(i915_device_t *dev, size_t bytes) {
    if (!i915_buffer_alloc(dev, &dev->shadow, bytes, I915_CACHE_NONE) ||
        !valid_buffer(dev, &dev->shadow)) return;
    /* Check the actual copy command against a distinct background. Neither
     * a false breadcrumb nor a late write can clobber the CPU console. */
    if (i915_ring_init(dev) && !i915_fill(dev, dev->shadow.offset, FB_COLOR_WHITE) &&
        !i915_copy(dev, dev->shadow.offset, dev->console.offset, dev->pitch,
                   0, 0, dev->mode.hdisplay, dev->mode.vdisplay)) {
        i915_flush_range(dev->shadow.cpu, bytes);
        size_t last = (dev->mode.vdisplay - 1) * dev->pitch / 4 + dev->mode.hdisplay - 1;
        if (dev->shadow.cpu[0] == FB_COLOR_BG && dev->shadow.cpu[last] == FB_COLOR_BG) return;
    }
    /* Never reuse the destination of a potentially outstanding command. */
    if (!dev->bcs.wedged) dev->bcs.wedged = !i915_ring_stop(dev);
}

bool i915_display_init(i915_device_t *dev) {
    /* Firmware compression/fences require a separate modeset. Do not
     * repoint a compressed primary at a linear buffer. */
    if (i915_read32(0x43208) & (1u << 31)) return false;
    plane_t old;
    for (dev->pipe = 0; dev->pipe < 3; ++dev->pipe)
        if (read_pipe(dev, &old)) break;
    if (dev->pipe == 3) return false;
    unsigned w = dev->mode.hdisplay, h = dev->mode.vdisplay;
    size_t bytes = dev->pitch * h;
    if (!i915_buffer_alloc(dev, &dev->console, bytes, I915_CACHE_NONE) ||
        !valid_buffer(dev, &dev->console)) return false;
    for (size_t i = 0; i < bytes / 4; ++i) dev->console.cpu[i] = FB_COLOR_BG;
    i915_flush_range(dev->console.cpu, bytes);
    if (dev->console.cpu[0] != FB_COLOR_BG || dev->console.cpu[(h - 1) * dev->pitch / 4 + w - 1] != FB_COLOR_BG)
        return false;
    init_blitter(dev, bytes);
    if (!latch(dev, (plane_t){dev->control, dev->pitch, 0, 0, dev->console.offset}, NULL)) {
        dev->uncertain = !latch(dev, old, NULL);
        return false;
    }
    framebuffer_takeover(dev->console.cpu, w, h, dev->pitch);
    return true;
}

static i915_buffer_t *front(i915_device_t *dev) {
    if (dev->live == dev->console.offset) return &dev->console;
    if (dev->live == dev->shadow.offset) return &dev->shadow;
    return NULL;
}

/* Only the two permanent kernel buffers can be latched. Restore the last
 * committed pixels to both possible surfaces before retiring hardware KMS.
 * If the console latch can't be confirmed, software flushes mirror both. */
static int retire_display(i915_device_t *dev) {
    i915_buffer_t *old = front(dev);
    if (old && valid_buffer(dev, old) && valid_buffer(dev, &dev->console) &&
        valid_buffer(dev, &dev->shadow) && !dev->bcs.wedged) {
        i915_buffer_t *other = old == &dev->console ? &dev->shadow : &dev->console;
        copy_rect(dev, other, old->cpu, dev->pitch, 0, 0, dev->mode.hdisplay, dev->mode.vdisplay);
    }
    dev->uncertain = !valid_buffer(dev, &dev->console) ||
                     !latch(dev, (plane_t){dev->control, dev->pitch, 0, 0, dev->console.offset}, NULL);
    __atomic_store_n(&dev->active, false, __ATOMIC_RELEASE);
    klog_err("i915: scanout lost; switching to software framebuffer");
    return -5;
}

static bool scanout_ready(i915_device_t *dev) {
    i915_buffer_t *buf = front(dev);
    return !dev->blanked && buf && valid_buffer(dev, buf) && dev->live_pitch == dev->pitch && !dev->uncertain &&
           running(dev) && (i915_read32(PIPE_REG(DSPACNTR)) & DISPPLANE_ENABLE) &&
           (i915_read32(PIPE_REG(SURFLIVE)) & ADDRESS) == dev->live;
}

bool i915_display_frame(uint32_t *frame) {
    i915_device_t *dev = i915_get_device();
    if (!dev || !i915_is_active() || !scanout_ready(dev)) return false;
    *frame = i915_read32(PIPE_REG(FRAMECOUNT));
    return true;
}

/* Keep the firmware link and pipe timing alive. DSPASURF arms the plane
 * control change; SURFLIVE is not meaningful while the plane is off. */
int i915_blank(void) {
    i915_device_t *dev = i915_get_device();
    if (!dev || !i915_is_active()) return -19;
    if (dev->blanked) return 0;
    if (!scanout_ready(dev)) return -5;
    i915_write32(PIPE_REG(DSPACNTR), dev->control & ~DISPPLANE_ENABLE);
    i915_write32(PIPE_REG(DSPASURF), dev->live);
    i915_posting_read(PIPE_REG(DSPASURF));
    uint32_t frame = i915_read32(PIPE_REG(FRAMECOUNT));
    uint64_t start = rtc_get_monotonic_ns();
    while (running(dev) && rtc_get_monotonic_ns() - start < 100000000) {
        if (i915_read32(PIPE_REG(FRAMECOUNT)) != frame &&
            !(i915_read32(PIPE_REG(DSPACNTR)) & DISPPLANE_ENABLE)) {
            dev->blanked = true;
            return 0;
        }
        thread_sleep(1);
    }
    /* Cancel an unconfirmed disable even if the counter is still stuck. */
    i915_write32(PIPE_REG(DSPACNTR), dev->control);
    i915_write32(PIPE_REG(DSPASURF), dev->live);
    i915_posting_read(PIPE_REG(DSPASURF));
    return -5;
}

bool i915_target_supported(void) {
    i915_device_t *dev = i915_get_device();
    return dev && i915_is_active() && !dev->bcs.wedged && valid_buffer(dev, &dev->console) &&
           valid_buffer(dev, &dev->shadow) && dev->console.offset != dev->shadow.offset && scanout_ready(dev);
}

bool i915_present_valid(uint32_t offset, uint32_t pitch) {
    i915_device_t *dev = i915_get_device();
    return dev && i915_is_active() && source(dev, offset, pitch);
}

int i915_present(uint32_t offset, uint32_t pitch, i915_latch_t *completion) {
    i915_device_t *dev = i915_get_device();
    if (!dev || !i915_is_active()) return -19;
    const uint32_t *src = source(dev, offset, pitch);
    if (!src) return -22;
    if (dev->blanked) {
        if (completion || !running(dev) || !valid_buffer(dev, &dev->console)) return -5;
        copy_rect(dev, &dev->console, src, pitch, 0, 0, dev->mode.hdisplay, dev->mode.vdisplay);
        if (latch(dev, (plane_t){dev->control, dev->pitch, 0, 0, dev->console.offset}, NULL)) return 0;
        /* Keep DPMS off and permit a later resume attempt. */
        i915_write32(PIPE_REG(DSPACNTR), dev->control & ~DISPPLANE_ENABLE);
        i915_write32(PIPE_REG(DSPASURF), dev->live);
        i915_posting_read(PIPE_REG(DSPASURF));
        return -5;
    }
    if (!scanout_ready(dev)) return -5;
    if (completion && !i915_target_supported()) return -5;
    unsigned w = dev->mode.hdisplay, h = dev->mode.vdisplay;
    i915_buffer_t *dst = &dev->console;
    bool copied = false;
    if (front(dev) == &dev->console && valid_buffer(dev, &dev->shadow) && !dev->bcs.wedged) {
        dst = &dev->shadow;
        if (dev->bcs.programmed) {
            i915_flush_range((void *)src, (size_t)pitch * h);
            i915_flush_range(dst->cpu, (size_t)dev->pitch * h);
            if (!i915_copy(dev, dst->offset, offset, pitch, 0, 0, w, h)) {
                i915_flush_range(dst->cpu, (size_t)dev->pitch * h);
                copied = true;
            } else {
                /* Only a confirmed stop makes the shadow safe to overwrite. */
                if (dev->bcs.wedged) dst = &dev->console;
                klog_err("i915: BLT failed; using CPU scanout%s",
                         dev->bcs.wedged ? " with quarantined shadow" : "");
            }
        }
    }
    if (!valid_buffer(dev, dst)) return retire_display(dev);
    /* With a single safe buffer, finish every fallible step before writing. */
    if (completion && (dst == front(dev) || dev->bcs.wedged)) return -5;
    if (dst == front(dev) && !next_frame(dev, i915_read32(PIPE_REG(FRAMECOUNT)), dst->offset, NULL))
        return -5;
    if (!copied) copy_rect(dev, dst, src, pitch, 0, 0, w, h);
    if (dst == front(dev) || latch(dev, (plane_t){dev->control, dev->pitch, 0, 0, dst->offset}, completion)) return 0;
    /* A timeout doesn't tell us which permanent buffer is visible. Undo
     * even a late latch: mirror the committed pixels, then re-arm the old
     * address. No further swap is allowed until SURFLIVE agrees again. */
    copy_rect(dev, dst, front(dev)->cpu, dev->pitch, 0, 0, w, h);
    __asm__ volatile("mfence" ::: "memory");
    i915_write32(PIPE_REG(DSPASURF), dev->live);
    i915_posting_read(PIPE_REG(DSPASURF));
    return -5;
}

int i915_console_restore(void) {
    i915_device_t *dev = i915_get_device();
    if (!dev || !i915_is_active()) return -19;
    if (valid_buffer(dev, &dev->console) && ((scanout_ready(dev) && front(dev) == &dev->console) ||
        latch(dev, (plane_t){dev->control, dev->pitch, 0, 0, dev->console.offset}, NULL))) return 0;
    return retire_display(dev);
}

int i915_damage(uint32_t offset, uint32_t pitch, unsigned x, unsigned y, unsigned w, unsigned h) {
    i915_device_t *dev = i915_get_device();
    if (!dev || !i915_is_active()) return -19;
    if (!w || !h || x >= dev->mode.hdisplay || y >= dev->mode.vdisplay ||
        w > dev->mode.hdisplay - x || h > dev->mode.vdisplay - y) return -22;
    const uint32_t *src = source(dev, offset, pitch);
    if (!src) return -22;
    if (!scanout_ready(dev)) return -5;
    copy_rect(dev, front(dev), src, pitch, x, y, w, h);
    return 0;
}
