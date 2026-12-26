/* Kernel-owned Gen7 linear XRGB8888 blits. No user batches on the KMS ring. */
#include <drivers/i915/i915_drv.h>

#define XY_COLOR_BLT ((2u << 29) | (0x50u << 22) | (3u << 20) | 4)
#define XY_SRC_COPY_BLT ((2u << 29) | (0x53u << 22) | (3u << 20) | 6)
#define BR13_8888 (3u << 24)

int i915_fill(i915_device_t *dev, uint32_t dst, uint32_t color) {
    uint32_t cmd[] = {
        XY_COLOR_BLT, BR13_8888 | (0xf0 << 16) | dev->pitch,
        0, ((uint32_t)dev->mode.vdisplay << 16) | dev->mode.hdisplay, dst, color
    };
    return i915_submit(dev, cmd, 6);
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
    __atomic_store_n(&dev->bcs.reading, src, __ATOMIC_RELEASE);
    int ret = i915_submit(dev, cmd, 8);
    if (!dev->bcs.wedged) __atomic_store_n(&dev->bcs.reading, 0, __ATOMIC_RELEASE);
    return ret;
}
