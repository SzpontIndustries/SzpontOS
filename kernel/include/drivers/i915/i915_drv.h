/*
 * SzpontOS - Intel i915 DRM/KMS Graphics Driver Main Header
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#ifndef SZPONTOS_DRIVERS_I915_DRV_H
#define SZPONTOS_DRIVERS_I915_DRV_H

#include <kernel/types.h>
#include <kernel/spinlock.h>
#include <sched/waitqueue.h>
#include <drivers/pci.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/i915_drm.h>
#include <drivers/i915/i915_pciids.h>
#include <drivers/i915/i915_reg.h>

#define I915_MAX_BOS 512
#define I915_RING_BUFFER_SIZE (128 * 1024)

typedef struct {
    uintptr_t phys;
    uint32_t offset, size;
    uint32_t *cpu;
} i915_buffer_t;

typedef struct {
    i915_buffer_t storage;
    uint32_t tail, reading; /* reading retains DRM's pin on unconfirmed stop */
    uint64_t seqno;
    wait_queue_t completion;
    uint32_t saved[7];
    bool programmed, wedged;
} i915_ring_t;

/*
 * Graphics Execution Manager (GEM) Buffer Object
 */
typedef struct i915_gem_bo {
    uint32_t handle;
    uint64_t size;
    uint64_t gtt_offset;
    uintptr_t *pages;
    size_t num_pages;
    void *vaddr;
    uint32_t tiling_mode;
    uint32_t stride;
    uint32_t read_domains;
    uint32_t write_domain;
    uint32_t cache_level;
    uint64_t mmap_offset;
    bool is_dumb;
    bool is_batch;
    /* Last BCS request, protected by dev->lock. */
    uint64_t blt_seqno, blt_end_ns;
    uint32_t blt_busy;
    bool blt_failed;
    int refcount;
} i915_gem_bo_t;

/*
 * Master Intel GPU Device State
 */
typedef struct i915_device {
    pci_device_t *pci_dev;
    uint16_t device_id;
    intel_gen_t gen;
    const char *name;

    volatile uint8_t *mmio_base;
    uint16_t saved_command;
    uint32_t wake_reg;
    uint64_t aperture_size, gtt_total_size, gtt_free_bytes;
    uint32_t *original_ptes;
    uint64_t occupied[8192]; /* up to 2 GiB / 4 KiB */
    i915_ring_t bcs;

    /* GEM Buffer Objects */
    i915_gem_bo_t *bos[I915_MAX_BOS];
    size_t num_bos;
    uint32_t next_bo_handle;

    /* Lock & Status */
    spinlock_t lock;
    bool active;

    /* Display Subsystem */
    struct drm_mode_modeinfo mode;
    uint32_t pipe, control, pitch, live, live_pitch;
    i915_buffer_t console, shadow;
    bool uncertain;
    bool blanked;
} i915_device_t;

/* =========================================================================
 * Core Driver Prototypes
 * ========================================================================= */
bool i915_pci_probe(pci_device_t *pci_dev);
bool i915_init(pci_device_t *pci_dev);
bool i915_is_active(void);
i915_device_t *i915_get_device(void);

uint32_t i915_read32(uint32_t reg);
void i915_write32(uint32_t reg, uint32_t val);
void i915_posting_read(uint32_t reg);
void i915_pci_release(i915_device_t *dev);
bool i915_wait_bits(uint32_t reg, uint32_t mask, uint32_t value);

/* =========================================================================
 * Global GTT (GGTT) Prototypes
 * ========================================================================= */
int i915_gtt_init(i915_device_t *dev);
int64_t i915_gtt_alloc(i915_device_t *dev, size_t size, size_t alignment);
void i915_gtt_free(i915_device_t *dev, uint64_t offset, size_t size);
int i915_gtt_bind_pages(i915_device_t *dev, uint64_t offset, uintptr_t *pages, size_t num_pages, uint32_t cache_level);
void i915_gtt_unbind(i915_device_t *dev, uint64_t offset, size_t num_pages);
void i915_gtt_fini(i915_device_t *dev);
bool i915_buffer_alloc(i915_device_t *dev, i915_buffer_t *buf, size_t size, uint32_t cache);
void i915_buffer_free(i915_device_t *dev, i915_buffer_t *buf);
void i915_flush_range(void *ptr, size_t bytes);

/* =========================================================================
 * GEM Subsystem Prototypes
 * ========================================================================= */
int i915_gem_init(i915_device_t *dev);
i915_gem_bo_t *i915_gem_create(i915_device_t *dev, size_t size);
i915_gem_bo_t *i915_gem_find(i915_device_t *dev, uint32_t handle);
void i915_gem_destroy(i915_device_t *dev, uint32_t handle);
int i915_gem_mmap_gtt(i915_device_t *dev, uint32_t handle, uint64_t *offset_out);
int i915_gem_set_tiling(i915_device_t *dev, struct drm_i915_gem_set_tiling *args);
int i915_gem_get_tiling(i915_device_t *dev, struct drm_i915_gem_get_tiling *args);
int i915_gem_set_domain(i915_device_t *dev, struct drm_i915_gem_set_domain *args);
int i915_gem_wait(i915_device_t *dev, struct drm_i915_gem_wait *args);
int i915_gem_busy(i915_device_t *dev, struct drm_i915_gem_busy *args);
int i915_gem_madvise(i915_device_t *dev, struct drm_i915_gem_madvise *args);
int i915_gem_register_dumb_bo(i915_device_t *dev, uint32_t handle, size_t size, uintptr_t *pages, size_t num_pages, void *vaddr, uint64_t gtt_offset, uint64_t mmap_offset, uint32_t cache_level);
void i915_gem_unregister_dumb_bo(i915_device_t *dev, uint32_t handle);
int i915_gem_mmap_user(i915_gem_bo_t *bo, void *addr, size_t length, void **out_vaddr);
int i915_gem_mmap_user_full(i915_gem_bo_t *bo, void *addr, size_t length, uint64_t offset, uint64_t flags, void **out_vaddr);

/* =========================================================================
 * Ring Buffer & Command Streamer Prototypes
 * ========================================================================= */
bool i915_ring_init(i915_device_t *dev);
bool i915_ring_stop(i915_device_t *dev);
int i915_submit(i915_device_t *dev, const uint32_t *commands, unsigned count,
                uint32_t src, uint32_t dst);
void i915_blt_publish(i915_device_t *dev, uint64_t seq, uint32_t src, uint32_t dst);
void i915_blt_finish(i915_device_t *dev, uint64_t seq, bool failed);
int i915_fill(i915_device_t *dev, uint32_t dst, uint32_t color);
int i915_copy(i915_device_t *dev, uint32_t dst, uint32_t src, uint32_t stride,
              unsigned x, unsigned y, unsigned w, unsigned h);

bool i915_display_init(i915_device_t *dev);
bool i915_display_frame(uint32_t *frame);
typedef struct {
    uint32_t frame;
    uint64_t timestamp_ns;
} i915_latch_t;

bool i915_target_supported(void);
bool i915_present_valid(uint32_t offset, uint32_t pitch);
int i915_present(uint32_t offset, uint32_t pitch, i915_latch_t *completion);
int i915_damage(uint32_t offset, uint32_t pitch, unsigned x, unsigned y, unsigned w, unsigned h);
int i915_blank(void);
int i915_console_restore(void);

/* =========================================================================
 * Top-Level DRM IOCTL Dispatcher
 * ========================================================================= */
int i915_ioctl_dispatch(uint32_t cmd, void *arg);

#endif /* SZPONTOS_DRIVERS_I915_DRV_H */
