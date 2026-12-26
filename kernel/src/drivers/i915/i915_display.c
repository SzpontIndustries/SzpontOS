/*
 * SzpontOS - Intel i915 Display Engine & KMS Modesetting Subsystem
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/i915/i915_drv.h>
#include <drivers/i915/i915_reg.h>
#include <drivers/framebuffer.h>
#include <kernel/kprint.h>
#include <kernel/string.h>

/* GOP owns pipe configuration and interrupt acknowledgement. Observe the
 * Gen5+ 32-bit frame counter only for a running pipe matching the GOP image.
 * Valleyview/Cherryview have a different display MMIO base. */
bool i915_display_frame(uint32_t *frame) {
    i915_device_t *dev = i915_get_device();
    if (!dev || !dev->active || !dev->mmio_base || dev->gen < INTEL_GEN5 ||
        dev->mmio_size < 0x70044 || (dev->device_id & 0xfff0) == 0x0f30 ||
        (dev->device_id & 0xfff0) == 0x22b0) return false;
    uint32_t conf = i915_read32(0x70008); /* PIPEACONF */
    if (conf == UINT32_MAX || !(conf & (1U << 31))) return false;
    uint32_t src = i915_read32(PIPEASRC);
    if ((src >> 16) + 1 != dev->display_width || (src & 0xffff) + 1 != dev->display_height)
        return false;
    *frame = i915_read32(0x70040); /* PIPEAFRAMECOUNT */
    return true;
}

int i915_display_init(i915_device_t *dev) {
    if (!dev)
        return -1;

    /* Get initial resolution from Limine/GOP or fallback */
    dev->display_width = (uint32_t)fb_get_width();
    dev->display_height = (uint32_t)fb_get_height();
    dev->display_bpp = fb_get_bpp() ? fb_get_bpp() : 32;
    dev->display_pitch = (uint32_t)fb_get_pitch();

    if (dev->display_width == 0 || dev->display_height == 0) {
        dev->display_width = 1280;
        dev->display_height = 960;
        dev->display_bpp = 32;
        dev->display_pitch = dev->display_width * 4;
    }

    klog_info("i915: Display engine initialized (%ux%u @ %u bpp, pitch=%u)",
              dev->display_width, dev->display_height, dev->display_bpp, dev->display_pitch);

    return 0;
}

void i915_get_resolution(uint32_t *w, uint32_t *h) {
    i915_device_t *dev = i915_get_device();
    if (dev && dev->display_width && dev->display_height) {
        if (w) *w = dev->display_width;
        if (h) *h = dev->display_height;
    } else {
        if (w) *w = (uint32_t)fb_get_width();
        if (h) *h = (uint32_t)fb_get_height();
    }
}

int i915_display_set_mode(i915_device_t *dev, uint32_t width, uint32_t height, uint32_t gtt_offset, uint32_t pitch) {
    if (!dev || !dev->active || !width || !height || width > 8192 || height > 8192 ||
        width > UINT32_MAX / 4 || (pitch && pitch < width * 4) || !gtt_offset)
        return -22;

    uint32_t old_w = dev->display_width, old_h = dev->display_height;
    uint32_t old_pitch = dev->display_pitch, old_surface = dev->current_fb_gtt_offset;
    uint32_t new_pitch = pitch ? pitch : width * 4;

    /*
     * NOTE: We preserve UEFI GOP display plane registers (DSPSTRIDE / DSPASURF)
     * on bare metal to prevent desynchronizing the panel pipeline or scanning
     * out un-snooped DRAM. Screen updates are flushed synchronously to the
     * GOP scanout framebuffer via fb_blit_from_buffer.
     */
    dev->display_width = width;
    dev->display_height = height;
    dev->display_pitch = new_pitch;
    dev->current_fb_gtt_offset = gtt_offset;
    if (!dev->display_width || !dev->display_height) {
        dev->display_width = old_w; dev->display_height = old_h;
        dev->display_pitch = old_pitch; dev->current_fb_gtt_offset = old_surface;
        return -5;
    }
    return 0;
}

int i915_display_page_flip(i915_device_t *dev, uint32_t gtt_offset) {
    if (!dev || !dev->active || !gtt_offset)
        return -22;

    uint32_t old = dev->current_fb_gtt_offset;
    dev->current_fb_gtt_offset = gtt_offset;
    if (!dev->current_fb_gtt_offset) {
        dev->current_fb_gtt_offset = old;
        return -5;
    }
    return 0;
}

void i915_display_blit(const uint32_t *src, size_t pitch_pixels, size_t dst_x, size_t dst_y, size_t w, size_t h) {
    /* Flush damaged rectangle directly to physical UEFI GOP scanout buffer */
    fb_blit_from_buffer(src, pitch_pixels, dst_x, dst_y, w, h);
    __asm__ volatile("sfence" ::: "memory"); /* drain write-combined GOP stores */
}

