/* Ivy Bridge fixed-link takeover. (C) Copyright by Szpont Industries. */
#include <drivers/i915/i915_drv.h>
#include <drivers/framebuffer.h>
#include <drivers/rtc.h>
#include <kernel/kprint.h>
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

bool i915_display_frame(uint32_t *frame) {
    i915_device_t *dev = i915_get_device();
    if (!dev || !dev->active || !running(dev)) return false;
    *frame = i915_read32(PIPE_REG(FRAMECOUNT));
    return true;
}

static bool next_frame(i915_device_t *dev, uint32_t frame, uint32_t surface) {
    uint64_t start = rtc_get_monotonic_ns();
    do {
        if (!running(dev)) return false;
        if (i915_read32(PIPE_REG(FRAMECOUNT)) != frame &&
            (i915_read32(PIPE_REG(SURFLIVE)) & ADDRESS) == (surface & ADDRESS)) return true;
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
    if (!next_frame(dev, i915_read32(PIPE_REG(FRAMECOUNT)), old->surface)) return false;
    uint64_t start = rtc_get_monotonic_ns();
    for (unsigned i = 0; i < 3; ++i)
        if (!next_frame(dev, i915_read32(PIPE_REG(FRAMECOUNT)), old->surface)) return false;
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

static bool latch(i915_device_t *dev, plane_t state) {
    __asm__ volatile("mfence" ::: "memory");
    i915_write32(PIPE_REG(DSPSTRIDE), state.stride);
    i915_write32(PIPE_REG(DSPALINOFF), state.linear);
    i915_write32(PIPE_REG(TILEOFF), state.tile);
    i915_write32(PIPE_REG(DSPACNTR), state.control);
    /* The surface write arms all double-buffered plane registers. */
    i915_write32(PIPE_REG(DSPASURF), state.surface);
    i915_posting_read(PIPE_REG(DSPASURF));
    if (!next_frame(dev, i915_read32(PIPE_REG(FRAMECOUNT)), state.surface)) return false;
    dev->live = state.surface;
    dev->live_pitch = state.stride;
    dev->uncertain = false;
    return true;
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
        !i915_buffer_alloc(dev, &dev->shadow, bytes, I915_CACHE_NONE) || !i915_ring_init(dev)) return false;
    /* Require real memory results in addition to the HW status breadcrumb. */
    if (i915_fill(dev, dev->shadow.offset, FB_COLOR_BG) ||
        i915_copy(dev, dev->console.offset, dev->shadow.offset, dev->pitch, 0, 0, w, h)) return false;
    i915_flush_range(dev->console.cpu, bytes);
    if (dev->console.cpu[0] != FB_COLOR_BG || dev->console.cpu[(h - 1) * dev->pitch / 4 + w - 1] != FB_COLOR_BG)
        return false;
    if (!latch(dev, (plane_t){dev->control, dev->pitch, 0, 0, dev->console.offset})) {
        dev->uncertain = !latch(dev, old);
        return false;
    }
    framebuffer_takeover(dev->console.cpu, w, h, dev->pitch);
    return true;
}

int i915_present(uint32_t offset, uint32_t pitch) {
    i915_device_t *dev = i915_get_device();
    if (!dev || !dev->active || !offset || (offset & 4095) || (pitch & 63) ||
        pitch < dev->pitch || pitch > 16384 ||
        (uint64_t)offset + pitch * dev->mode.vdisplay > dev->gtt_total_size) return -22;
    plane_t previous = {dev->control, dev->live_pitch, 0, 0, dev->live};
    if (latch(dev, (plane_t){dev->control, pitch, 0, 0, offset})) return 0;
    dev->uncertain = !latch(dev, previous);
    return -110;
}

int i915_console_restore(void) {
    i915_device_t *dev = i915_get_device();
    return i915_present(dev->console.offset, dev->pitch);
}

int i915_damage(uint32_t offset, uint32_t pitch, unsigned x, unsigned y, unsigned w, unsigned h) {
    i915_device_t *dev = i915_get_device();
    if (!offset || dev->uncertain) return -5;
    /* First damage after a direct flip seeds the entire private frontbuffer.
     * Subsequent DIRTYFB updates only touch the damaged rectangle. */
    bool seed = dev->live != dev->shadow.offset;
    if (seed) {
        x = y = 0;
        w = dev->mode.hdisplay;
        h = dev->mode.vdisplay;
    }
    int ret = i915_copy(dev, dev->shadow.offset, offset, pitch, x, y, w, h);
    if (ret || !seed) return ret;
    return i915_present(dev->shadow.offset, dev->pitch);
}
