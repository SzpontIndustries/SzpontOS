/*
 * SzpontOS - Intel i915 DRM IOCTL Dispatcher
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/i915/i915_drv.h>
#include <mm/usercopy.h>
#include <mm/heap.h>
#include <kernel/kprint.h>
#include <kernel/string.h>

static int i915_ioctl_getparam(i915_device_t *dev, struct drm_i915_getparam *param) {
    if (!dev || !param || !param->value)
        return -1;

    int value = 0;
    switch (param->param) {
        case I915_PARAM_CHIPSET_ID:
            value = dev->device_id;
            break;
        case I915_PARAM_HAS_GEM:
        case I915_PARAM_MMAP_GTT_VERSION:
        case I915_PARAM_MMAP_VERSION:
            value = 1;
            break;
        case I915_PARAM_HAS_LLC:
            value = (dev->gen >= INTEL_GEN6) ? 1 : 0;
            break;
        /* Only linear GEM objects and kernel-generated BCS blits. drm.c
         * rejects both user execbuffer ioctls; no user tiling fences. */
        case I915_PARAM_NUM_FENCES_AVAIL:
        case I915_PARAM_ALLOW_BATCHBUFFER:
        case I915_PARAM_HAS_BLT:
        case I915_PARAM_HAS_EXECBUF2:
        case I915_PARAM_HAS_EXEC_NO_RELOC:
        case I915_PARAM_HAS_EXEC_HANDLE_LUT:
        case I915_PARAM_HAS_EXEC_BATCH_FIRST:
        case I915_PARAM_HAS_EXEC_FENCE_ARRAY:
        case I915_PARAM_HAS_EXEC_FENCE:
        case I915_PARAM_HAS_CONTEXT_ISOLATION:
        case I915_PARAM_HAS_ALIASING_PPGTT:
        case I915_PARAM_CMD_PARSER_VERSION:
        case I915_PARAM_EXEC_ASYNC:
            value = 0;
            break;
        case I915_PARAM_SUBSLICE_TOTAL:
            value = dev->device_id & 0x20 ? 2 : 1;
            break;
        case I915_PARAM_SLICE_MASK:
            value = 1;
            break;
        case I915_PARAM_SUBSLICE_MASK:
            value = dev->device_id & 0x20 ? 3 : 1;
            break;
        case I915_PARAM_EU_TOTAL:
            value = dev->device_id & 0x20 ? 16 : 6;
            break;
        case I915_PARAM_REVISION:
            value = 0;
            break;
        case I915_PARAM_HAS_USERPTR_PROBE:
            value = 0;
            break;
        case I915_PARAM_CS_TIMESTAMP_FREQUENCY:
            value = 12500000; /* 12.5 MHz */
            break;
        default:
            return -1;
    }

    if (!copy_to_user((uintptr_t)param->value, &value, sizeof(int)))
        return -1;

    return 0;
}

int i915_ioctl_dispatch(uint32_t cmd, void *arg) {
    i915_device_t *dev = i915_get_device();
    if (!dev || !i915_is_active()) return -19;

    switch (cmd) {
        case DRM_IOCTL_I915_GETPARAM: {
            struct drm_i915_getparam *param = (struct drm_i915_getparam *)arg;
            return i915_ioctl_getparam(dev, param);
        }

        case DRM_IOCTL_I915_GEM_PREAD: {
            struct drm_i915_gem_pread *pread = (struct drm_i915_gem_pread *)arg;
            if (!pread || pread->size == 0)
                return -1;

            i915_gem_bo_t *bo = i915_gem_find(dev, pread->handle);
            if (!bo || pread->offset > bo->size || pread->size > bo->size - pread->offset || !bo->vaddr)
                return -1;

            if (!copy_to_user((uintptr_t)pread->data_ptr, (uint8_t *)bo->vaddr + pread->offset, pread->size))
                return -1;
            return 0;
        }

        case DRM_IOCTL_I915_GEM_PWRITE: {
            struct drm_i915_gem_pwrite *pwrite = (struct drm_i915_gem_pwrite *)arg;
            if (!pwrite || pwrite->size == 0)
                return -1;

            i915_gem_bo_t *bo = i915_gem_find(dev, pwrite->handle);
            if (!bo || pwrite->offset > bo->size || pwrite->size > bo->size - pwrite->offset || !bo->vaddr)
                return -1;

            if (!copy_from_user((uint8_t *)bo->vaddr + pwrite->offset, (uintptr_t)pwrite->data_ptr, pwrite->size))
                return -1;

            i915_flush_range((uint8_t *)bo->vaddr + pwrite->offset, pwrite->size);
            return 0;
        }

        case DRM_IOCTL_I915_GEM_MMAP: {
            struct drm_i915_gem_mmap *m = (struct drm_i915_gem_mmap *)arg;
            if (!m || m->handle == 0 || m->size == 0)
                return -22;

            i915_gem_bo_t *bo = i915_gem_find(dev, m->handle);
            if (!bo)
                return -2; /* -ENOENT */

            void *vaddr = NULL;
            int ret = i915_gem_mmap_user_full(bo, NULL, m->size, m->offset, m->flags, &vaddr);
            if (ret != 0)
                return ret;

            m->addr_ptr = (uint64_t)(uintptr_t)vaddr;
            return 0;
        }

        case DRM_IOCTL_I915_GEM_MMAP_OFFSET: {
            struct drm_i915_gem_mmap_offset *mmo = (struct drm_i915_gem_mmap_offset *)arg;
            if (!mmo || mmo->handle == 0)
                return -22;

            i915_gem_bo_t *bo = i915_gem_find(dev, mmo->handle);
            if (!bo)
                return -2;

            mmo->offset = bo->mmap_offset;
            return 0;
        }

        case DRM_IOCTL_I915_GEM_MMAP_GTT: {
            struct drm_i915_gem_mmap_gtt *mmap_gtt = (struct drm_i915_gem_mmap_gtt *)arg;
            if (!mmap_gtt)
                return -1;
            return i915_gem_mmap_gtt(dev, mmap_gtt->handle, &mmap_gtt->offset);
        }

        case DRM_IOCTL_I915_GEM_SET_TILING:
            return i915_gem_set_tiling(dev, (struct drm_i915_gem_set_tiling *)arg);

        case DRM_IOCTL_I915_GEM_GET_TILING:
            return i915_gem_get_tiling(dev, (struct drm_i915_gem_get_tiling *)arg);

        case DRM_IOCTL_I915_GEM_GET_APERTURE: {
            struct drm_i915_gem_get_aperture *aper = (struct drm_i915_gem_get_aperture *)arg;
            if (!aper)
                return -1;
            spinlock_acquire(&dev->lock);
            aper->aper_size = dev->gtt_total_size;
            aper->aper_available_size = dev->gtt_free_bytes;
            spinlock_release(&dev->lock);
            return 0;
        }

        case DRM_IOCTL_I915_GEM_SET_DOMAIN:
            return i915_gem_set_domain(dev, (struct drm_i915_gem_set_domain *)arg);

        case DRM_IOCTL_I915_GEM_BUSY:
            return i915_gem_busy(dev, (struct drm_i915_gem_busy *)arg);

        case DRM_IOCTL_I915_GEM_WAIT:
            return i915_gem_wait(dev, (struct drm_i915_gem_wait *)arg);

        case DRM_IOCTL_I915_GEM_MADVISE:
            return i915_gem_madvise(dev, (struct drm_i915_gem_madvise *)arg);

        case DRM_IOCTL_I915_GEM_SET_CACHING: {
            struct drm_i915_gem_caching *c = (struct drm_i915_gem_caching *)arg;
            if (!c || c->handle == 0)
                return -22;

            i915_gem_bo_t *bo = i915_gem_find(dev, c->handle);
            if (!bo)
                return -2;

            if (bo->cache_level != c->caching) return -22;
            return 0;
        }

        case DRM_IOCTL_I915_GEM_GET_CACHING: {
            struct drm_i915_gem_caching *c = (struct drm_i915_gem_caching *)arg;
            if (!c || c->handle == 0)
                return -22;

            i915_gem_bo_t *bo = i915_gem_find(dev, c->handle);
            if (!bo)
                return -2;

            c->caching = bo->cache_level;
            return 0;
        }

        default:
            /* No PPGTT isolation: BCS accepts kernel-generated blits only. */
            return -25;
    }
}
