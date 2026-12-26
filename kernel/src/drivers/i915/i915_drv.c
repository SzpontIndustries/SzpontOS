/* SzpontOS - Intel Ivy Bridge fixed-link display and blitter. */
#include <drivers/i915/i915_drv.h>
#include <kernel/kprint.h>

bool i915_init(pci_device_t *pci_dev) {
    if (!i915_pci_probe(pci_dev)) return false;
    i915_device_t *dev = i915_get_device();
    if (i915_gtt_init(dev) || i915_gem_init(dev) || !i915_display_init(dev)) {
        /* A failed stop or unconfirmed plane rollback can leave DMA live.
         * Quarantine those pages rather than returning them to the PMM. */
        if (i915_ring_stop(dev)) {
            i915_buffer_free(dev, &dev->shadow);
            if (!dev->uncertain) i915_buffer_free(dev, &dev->console);
        } else {
            klog_err("i915: BCS stop timed out; retaining DMA buffers");
        }
        i915_gtt_fini(dev);
        i915_pci_release(dev);
        return false;
    }
    __atomic_store_n(&dev->active, true, __ATOMIC_RELEASE);
    klog_info("i915: %s, pipe %c, %s @ %u Hz, GGTT %lu MiB, %s",
              dev->name, 'A' + dev->pipe, dev->mode.name, dev->mode.vrefresh,
              dev->gtt_total_size >> 20,
              dev->bcs.programmed && !dev->bcs.wedged ? "CPU + BLT" : "CPU scanout");
    return true;
}
