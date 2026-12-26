/* Kernel-owned Gen7 linear XRGB8888 blits. No user batches on the KMS ring. */
#include <drivers/i915/i915_drv.h>
#include <drivers/rtc.h>

#define XY_COLOR_BLT ((2u << 29) | (0x50u << 22) | (3u << 20) | 4)
#define XY_SRC_COPY_BLT ((2u << 29) | (0x53u << 22) | (3u << 20) | 6)
#define BR13_8888 (3u << 24)

/* GEM_BUSY: COPY is class 1. Writers also count as readers. */
#define COPY_READER (1u << 17)
#define COPY_WRITER 2u

/* KMS serializes the single outstanding request and pins its GEM storage.
 * Console and shadow have no GEM handle, so only tag registered objects. */
void i915_blt_publish(i915_device_t *dev, uint64_t seq, uint32_t src, uint32_t dst) {
    spinlock_acquire(&dev->lock);
    for (size_t i = 0; i < I915_MAX_BOS; ++i) {
        i915_gem_bo_t *bo = dev->bos[i];
        if (!bo || (bo->gtt_offset != src && bo->gtt_offset != dst)) continue;
        bo->blt_seqno = seq;
        bo->blt_busy = COPY_READER | (bo->gtt_offset == dst ? COPY_WRITER : 0);
        bo->blt_failed = false;
    }
    __atomic_store_n(&dev->bcs.reading, src, __ATOMIC_RELEASE);
    spinlock_release(&dev->lock);
}

void i915_blt_finish(i915_device_t *dev, uint64_t seq, bool failed) {
    spinlock_acquire(&dev->lock);
    uint64_t end = rtc_get_monotonic_ns();
    for (size_t i = 0; i < I915_MAX_BOS; ++i) {
        i915_gem_bo_t *bo = dev->bos[i];
        if (!bo || bo->blt_seqno != seq) continue;
        bo->blt_end_ns = end;
        bo->blt_failed = failed;
        if (!dev->bcs.wedged) bo->blt_busy = 0;
    }
    if (!dev->bcs.wedged) __atomic_store_n(&dev->bcs.reading, 0, __ATOMIC_RELEASE);
    spinlock_release(&dev->lock);
    wait_queue_wake_all(&dev->bcs.completion);
}

int i915_fill(i915_device_t *dev, uint32_t dst, uint32_t color) {
    uint32_t cmd[] = {
        XY_COLOR_BLT, BR13_8888 | (0xf0 << 16) | dev->pitch,
        0, ((uint32_t)dev->mode.vdisplay << 16) | dev->mode.hdisplay, dst, color
    };
    return i915_submit(dev, cmd, 6, 0, dst);
}

int i915_copy(i915_device_t *dev, uint32_t dst, uint32_t src, uint32_t stride,
              unsigned x, unsigned y, unsigned w, unsigned h) {
    if (!w || !h || x >= dev->mode.hdisplay || y >= dev->mode.vdisplay ||
        w > dev->mode.hdisplay - x || h > dev->mode.vdisplay - y ||
        stride < 4 * (x + w) || stride > 32767 || (stride & 3)) return -22;
    uint32_t origin = (y << 16) | x;
    uint32_t cmd[] = {
        XY_SRC_COPY_BLT, BR13_8888 | (0xcc << 16) | dev->pitch,
        origin, ((y + h) << 16) | (x + w), dst, origin, stride, src
    };
    return i915_submit(dev, cmd, 8, src, dst);
}
