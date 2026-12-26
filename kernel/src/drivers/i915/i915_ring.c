/* Ivy Bridge legacy BCS submission. (C) Copyright by Szpont Industries. */
#include <drivers/i915/i915_drv.h>
#include <drivers/rtc.h>
#include <sched/thread.h>
#include <kernel/string.h>

#define BCS_CTL RING_CTL(BCS_RING_BASE)
#define BCS_START RING_START(BCS_RING_BASE)
#define BCS_HEAD RING_HEAD(BCS_RING_BASE)
#define BCS_TAIL RING_TAIL(BCS_RING_BASE)
#define BCS_MODE (BCS_RING_BASE + 0x29c)
#define PPGTT_ENABLE (1u << 9)
#define BCS_MI_MODE (BCS_RING_BASE + 0x9c)
#define BCS_INSTPM (BCS_RING_BASE + 0xc0)
#define BCS_HWSTAM (BCS_RING_BASE + 0x98)
#define BLT_HWS_PGA_GEN7 0x4280
#define STOP_RING (1u << 8)
#define MODE_IDLE (1u << 9)
#define SYNC_FLUSH (1u << 5)
#define TLB_INVALIDATE (1u << 9)
#define HEAD_ADDR 0x1ffffc
#define SLOT_BYTES 512
#define HWS_ADDR (I915_GEM_HWS_INDEX * 4)
#define FLUSH_INDEX (MI_FLUSH_DW | (1u << 21) | (1u << 18) | (1u << 14))

static const uint32_t registers[] = {
    BLT_HWS_PGA_GEN7, BCS_HWSTAM, BCS_START, BCS_HEAD, BCS_TAIL, BCS_MI_MODE, BCS_CTL
};

static bool flush_tlb(void) {
    uint32_t bits = SYNC_FLUSH | TLB_INVALIDATE;
    i915_write32(BCS_INSTPM, (bits << 16) | bits);
    return i915_wait_bits(BCS_INSTPM, SYNC_FLUSH, 0);
}

bool i915_ring_init(i915_device_t *dev) {
    i915_ring_t *r = &dev->bcs;
    /* This backend owns only GGTT. Never submit through an inherited
     * per-process translation context. */
    if (i915_read32(BCS_MODE) & PPGTT_ENABLE) return false;
    if (!i915_wait_bits(BCS_MI_MODE, MODE_IDLE, MODE_IDLE)) return false;
    for (unsigned i = 0; i < sizeof(registers) / sizeof(*registers); ++i)
        r->saved[i] = i915_read32(registers[i]);
    if ((r->saved[6] & RING_VALID) && (r->saved[3] & HEAD_ADDR) != r->saved[4]) return false;
    if (!i915_buffer_alloc(dev, &r->storage, I915_RING_BUFFER_SIZE + 4096, I915_CACHE_LLC)) return false;
    r->programmed = true;
    i915_write32(BCS_CTL, 0);
    if (!i915_wait_bits(BCS_CTL, RING_VALID, 0)) return false;
    /* The status page is immediately after the ring, in GGTT, not physical space. */
    i915_write32(BLT_HWS_PGA_GEN7, r->storage.offset + I915_RING_BUFFER_SIZE);
    i915_write32(BCS_HWSTAM, UINT32_MAX);
    if (!flush_tlb()) return false;
    i915_write32(BCS_START, r->storage.offset);
    i915_write32(BCS_HEAD, 0);
    i915_write32(BCS_TAIL, 0);
    if (!i915_wait_bits(BCS_HEAD, HEAD_ADDR, 0)) return false;
    i915_write32(BCS_CTL, RING_NR_PAGES(I915_RING_BUFFER_SIZE / 4096) | RING_VALID);
    if (!i915_wait_bits(BCS_CTL, RING_VALID, RING_VALID)) return false;
    i915_write32(BCS_MI_MODE, STOP_RING << 16);
    return i915_wait_bits(BCS_MI_MODE, STOP_RING, 0);
}

bool i915_ring_stop(i915_device_t *dev) {
    i915_ring_t *r = &dev->bcs;
    if (!r->programmed) return true;
    i915_write32(BCS_MI_MODE, (STOP_RING << 16) | STOP_RING);
    if (!i915_wait_bits(BCS_MI_MODE, MODE_IDLE, MODE_IDLE)) return false;
    i915_write32(BCS_HEAD, i915_read32(BCS_TAIL));
    i915_posting_read(BCS_HEAD);
    i915_write32(BCS_CTL, 0);
    if (!i915_wait_bits(BCS_CTL, RING_VALID, 0)) return false;
    for (unsigned i = 0; i < 5; ++i) i915_write32(registers[i], r->saved[i]);
    if (!flush_tlb()) return false;
    i915_write32(BCS_CTL, r->saved[6]);
    i915_write32(BCS_MI_MODE, (STOP_RING << 16) | (r->saved[5] & STOP_RING));
    i915_posting_read(BCS_MI_MODE);
    r->programmed = false;
    i915_buffer_free(dev, &r->storage);
    return true;
}

/* Boot or DRM's sleepable KMS lock serializes submissions. One synchronous
 * request per cacheline-aligned slot keeps packets from straddling wrap. */
int i915_submit(i915_device_t *dev, const uint32_t *commands, unsigned count,
                uint32_t src, uint32_t dst) {
    i915_ring_t *r = &dev->bcs;
    if (!r->programmed || r->wedged || count > 8) return -5;
    uint32_t *slot = r->storage.cpu + r->tail / 4;
    volatile uint32_t *hws = r->storage.cpu + I915_RING_BUFFER_SIZE / 4;
    /* Keep a full-width software ticket across hardware breadcrumb wrap. */
    uint64_t ticket = ++r->seqno;
    uint32_t seq = (uint32_t)ticket;
    memset(slot, 0, SLOT_BYTES);
    uint32_t *cs = slot;
    /* Invalidate cached translations before reading a recycled BO. */
    *cs++ = FLUSH_INDEX;
    *cs++ = 0x200 | 4; /* HWS scratch, GGTT */
    *cs++ = seq;
    *cs++ = MI_NOOP;
    for (unsigned i = 0; i < count; ++i) *cs++ = commands[i];
    /* Gen7 XCS breadcrumb workaround (gen7_emit_breadcrumb_xcs). */
    *cs++ = FLUSH_INDEX;
    *cs++ = HWS_ADDR | 4;
    *cs++ = seq;
    for (unsigned i = 0; i < 32; ++i) {
        *cs++ = MI_STORE_DWORD_INDEX;
        *cs++ = HWS_ADDR;
        *cs++ = seq;
    }
    *cs++ = MI_FLUSH_DW;
    *cs++ = 0;
    *cs++ = 0;
    r->tail = (r->tail + SLOT_BYTES) % I915_RING_BUFFER_SIZE;
    i915_blt_publish(dev, ticket, src, dst);
    __asm__ volatile("mfence" ::: "memory");
    i915_write32(BCS_TAIL, r->tail);
    i915_posting_read(BCS_TAIL);
    uint64_t start = rtc_get_monotonic_ns();
    do {
        if (hws[I915_GEM_HWS_INDEX] == seq && (i915_read32(BCS_HEAD) & HEAD_ADDR) == r->tail) {
            __asm__ volatile("mfence" ::: "memory");
            i915_blt_finish(dev, ticket, false);
            return 0;
        }
        if (dev->active && rtc_get_monotonic_ns() - start > 50000) thread_sleep(1);
        else __asm__ volatile("pause");
    } while (rtc_get_monotonic_ns() - start < 100000000);
    /* A confirmed stop releases DMA ownership, but cannot turn a missing
     * breadcrumb into success. Never restart this engine after a timeout. */
    r->wedged = !i915_ring_stop(dev);
    i915_blt_finish(dev, ticket, true);
    return -110;
}
