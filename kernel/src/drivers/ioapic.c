/*
 * SzpontOS - IO-APIC & Local APIC Interrupt Routing Engine
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/ioapic.h>
#include <drivers/acpi.h>
#include <arch/x86_64/pic.h>
#include <arch/x86_64/io.h>
#include <mm/vmm.h>
#include <kernel/kprint.h>
#include <kernel/string.h>

#define IOAPIC_REG_ID          0x00
#define IOAPIC_REG_VER         0x01
#define IOAPIC_REG_ARB         0x02
#define IOAPIC_REG_REDTBL_BASE 0x10

#define MADT_TYPE_LAPIC        0
#define MADT_TYPE_IOAPIC       1
#define MADT_TYPE_ISO          2
#define MADT_TYPE_NMI          4
#define MADT_TYPE_LAPIC_OVERRIDE 5

typedef struct {
    uint8_t ioapic_id;
    uintptr_t phys_addr;
    uintptr_t virt_addr;
    uint32_t gsi_base;
    uint32_t max_redirection_entries;
} ioapic_desc_t;

typedef struct {
    uint8_t bus;
    uint8_t source_irq;
    uint32_t gsi;
    uint16_t flags;
} iso_desc_t;

static ioapic_desc_t g_ioapics[4];
static size_t g_ioapic_count = 0;

static iso_desc_t g_isos[16];
static size_t g_iso_count = 0;

static uintptr_t g_lapic_virt = 0;
static bool g_ioapic_active = false;
static uint32_t g_lapic_timer_initial = 0;

static inline uint32_t ioapic_read(ioapic_desc_t *io, uint8_t reg) {
    volatile uint32_t *base = (volatile uint32_t *)io->virt_addr;
    base[0] = reg;
    return base[4]; /* 0x10 / 4 = index 4 */
}

static inline void ioapic_write(ioapic_desc_t *io, uint8_t reg, uint32_t val) {
    volatile uint32_t *base = (volatile uint32_t *)io->virt_addr;
    base[0] = reg;
    base[4] = val;
}

void lapic_eoi(void) {
    if (g_lapic_virt) {
        volatile uint32_t *lapic = (volatile uint32_t *)g_lapic_virt;
        lapic[0xB0 / 4] = 0;
    }
}

void lapic_timer_stop(void) {
    volatile uint32_t *lapic = (volatile uint32_t *)g_lapic_virt;
    if (!lapic)
        return;
    lapic[0x320 / 4] = 0x20 | (1 << 16);
    lapic[0x380 / 4] = 0;
}

/*
 * Local APIC Timer — primary system tick source on modern hardware.
 *
 * Many contemporary firmwares (UEFI laptops in particular) gate off the
 * legacy i8254 PIT, so IRQ0 never fires even though the chip is programmed.
 * The LAPIC timer is per-CPU, requires no IO-APIC pin routing, and is the
 * tick source of choice in production kernels. Calibrated against the TSC.
 *
 * Delivers on vector 0x20 (same vector as legacy IRQ0 — one handler).
 */
bool lapic_timer_init(uint32_t frequency_hz) {
    if (!g_lapic_virt) {
        return false;
    }
    if (frequency_hz == 0) {
        frequency_hz = 100;
    }

    uint64_t tsc_hz = g_tsc_freq_hz;
    if (tsc_hz == 0) {
        tsc_hz = 2400000000ULL; /* sane fallback, matches io.h default */
    }

    volatile uint32_t *lapic = (volatile uint32_t *)g_lapic_virt;

    /* Divider = 16 (config 0b0011) */
    lapic[0x3E0 / 4] = 0x3;

    /* LVT Timer: vector 0x20, periodic mode (bit 17), masked during calibration */
    lapic[0x320 / 4] = 0x20 | (1 << 17) | (1 << 16);

    /* Start the counter from maximum and measure decrements over a known
     * TSC-measured 10 ms window. */
    lapic[0x380 / 4] = 0xFFFFFFFF;

    uint64_t start_tsc = rdtsc();
    uint64_t wait_cycles = (tsc_hz / 100) + 1; /* 10 ms */
    while ((rdtsc() - start_tsc) < wait_cycles) {
        __asm__ volatile("pause");
    }

    uint32_t current = lapic[0x390 / 4]; /* Current Count */
    uint32_t elapsed = 0xFFFFFFFFu - current;

    /* A stopped counter can read either the programmed value or zero.
     * Zero is not 2^32 decrements in 10 ms at divider 16. */
    if (elapsed == 0 || current == 0) {
        lapic_timer_stop();
        return false;
    }

    /* Ticks per period at divider 16 */
    uint64_t per_sec = (uint64_t)elapsed * 100ULL;
    uint64_t initial = per_sec / frequency_hz;
    if (initial == 0) {
        initial = 1;
    }
    if (initial > 0xFFFFFFFFULL) {
        initial = 0xFFFFFFFFULL;
    }

    /* Reconfigure: unmasked, periodic */
    lapic[0x320 / 4] = 0x20 | (1 << 17); /* vector 0x20, periodic, unmasked */
    lapic[0x380 / 4] = (uint32_t)initial;
    g_lapic_timer_initial = (uint32_t)initial;

    klog_info("LAPIC Timer: %u Hz active (initial count %u, %u ticks/10ms, TSC %llu Hz)",
              frequency_hz, (uint32_t)initial, elapsed, (unsigned long long)tsc_hz);
    return true;
}

void lapic_timer_init_ap(void) {
    if (!g_lapic_virt || g_lapic_timer_initial == 0) {
        return;
    }
    volatile uint32_t *lapic = (volatile uint32_t *)g_lapic_virt;
    lapic[0x3E0 / 4] = 0x3;               /* Divider = 16 */
    lapic[0x320 / 4] = 0x20 | (1 << 17);  /* Vector 0x20, periodic, unmasked */
    lapic[0x380 / 4] = g_lapic_timer_initial;
}

void lapic_init_cpu(void) {
    if (!g_lapic_virt) {
        return;
    }

    /* Enable Local APIC via MSR (bit 11) */
    uint64_t apic_base = rdmsr(0x1B);
    apic_base |= (1ULL << 11);
    wrmsr(0x1B, apic_base);

    volatile uint32_t *lapic = (volatile uint32_t *)g_lapic_virt;

    /* SVR (0xF0) - Enable APIC + spurious vector 0xFF */
    lapic[0xF0 / 4] = 0x1FF;
    /* TPR (0x80) - Clear Task Priority Register to accept all interrupts */
    lapic[0x80 / 4] = 0;

    /* Mask LINT0 (disable ExtINT legacy PIC bypass) and set LINT1 as NMI */
    lapic[0x350 / 4] = 0x10000;
    lapic[0x360 / 4] = 0x00000400;
}

void lapic_send_ipi(uint32_t lapic_id, uint8_t vector) {
    if (!g_lapic_virt) {
        return;
    }
    volatile uint32_t *lapic = (volatile uint32_t *)g_lapic_virt;

    /* Wait for previous IPI delivery to complete (bit 12) */
    while (lapic[0x300 / 4] & (1 << 12)) {
        __builtin_ia32_pause();
    }

    /* High register: destination APIC ID in bits [31:24] */
    lapic[0x310 / 4] = (lapic_id & 0xFF) << 24;

    /* Low register: delivery mode Fixed (0), physical dest (0), assert (bit 14 = 1), vector */
    lapic[0x300 / 4] = (1 << 14) | vector;
}

bool ioapic_is_active(void) {
    return g_ioapic_active;
}

uint8_t lapic_get_id(void) {
    if (g_lapic_virt) {
        volatile uint32_t *lapic = (volatile uint32_t *)g_lapic_virt;
        return (uint8_t)((lapic[0x20 / 4] >> 24) & 0xFF);
    }
    return 0;
}

void ioapic_map_irq(uint8_t irq, uint8_t vector, uint8_t dest_apic_id, bool level_trigger, bool active_low) {
    if (g_ioapic_count == 0)
        return;

    /* Check for Interrupt Source Override (ISO) */
    uint32_t gsi = irq;
    for (size_t i = 0; i < g_iso_count; i++) {
        if (g_isos[i].source_irq == irq) {
            gsi = g_isos[i].gsi;
            uint16_t flags = g_isos[i].flags;
            /* Polarity: bit 1 = Active Low */
            if ((flags & 0x03) == 0x03)
                active_low = true;
            else if ((flags & 0x03) == 0x01)
                active_low = false;
            /* Trigger: bit 3 = Level Trigger */
            if ((flags & 0x0C) == 0x0C)
                level_trigger = true;
            else if ((flags & 0x0C) == 0x04)
                level_trigger = false;
            break;
        }
    }

    /* Find the IO-APIC that handles this GSI */
    ioapic_desc_t *target_io = NULL;
    for (size_t i = 0; i < g_ioapic_count; i++) {
        if (gsi >= g_ioapics[i].gsi_base &&
            gsi < g_ioapics[i].gsi_base + g_ioapics[i].max_redirection_entries) {
            target_io = &g_ioapics[i];
            break;
        }
    }

    if (!target_io)
        return;

    /* Detect target APIC ID (BSP APIC ID if 0 requested) */
    uint8_t target_apic_id = dest_apic_id;
    if (g_lapic_virt) {
        volatile uint32_t *lapic = (volatile uint32_t *)g_lapic_virt;
        target_apic_id = (uint8_t)((lapic[0x20 / 4] >> 24) & 0xFF);
    }

    uint32_t pin = gsi - target_io->gsi_base;
    uint32_t reg_lo = IOAPIC_REG_REDTBL_BASE + pin * 2;
    uint32_t reg_hi = reg_lo + 1;

    uint32_t low_val = vector; /* Fixed delivery, physical dest, unmasked (bit 16 = 0) */
    if (active_low)
        low_val |= (1 << 13);
    if (level_trigger)
        low_val |= (1 << 15);

    uint32_t hi_val = ((uint32_t)target_apic_id) << 24;

    ioapic_write(target_io, reg_lo, low_val | (1 << 16)); /* Mask while configuring */
    ioapic_write(target_io, reg_hi, hi_val);
    ioapic_write(target_io, reg_lo, low_val); /* Unmask */
}

void ioapic_init(void) {
    acpi_sdt_header_t *madt_hdr = acpi_find_table("APIC");
    if (!madt_hdr) {
        klog_warn("IO-APIC: MADT ACPI table not found, keeping legacy 8259 PIC");
        return;
    }

    acpi_madt_t *madt = (acpi_madt_t *)madt_hdr;
    uintptr_t lapic_phys = madt->lapic_addr;

    /* Parse MADT entries */
    uint8_t *ptr = (uint8_t *)(madt + 1);
    uint8_t *end = (uint8_t *)madt + madt->header.length;

    while (ptr < end) {
        uint8_t type = ptr[0];
        uint8_t len = ptr[1];
        if (len == 0)
            break;

        if (type == MADT_TYPE_IOAPIC) {
            if (g_ioapic_count < 4) {
                ioapic_desc_t *io = &g_ioapics[g_ioapic_count++];
                io->ioapic_id = ptr[2];
                io->phys_addr = *(uint32_t *)(ptr + 4);
                io->gsi_base = *(uint32_t *)(ptr + 8);
            }
        } else if (type == MADT_TYPE_ISO) {
            if (g_iso_count < 16) {
                iso_desc_t *iso = &g_isos[g_iso_count++];
                iso->bus = ptr[2];
                iso->source_irq = ptr[3];
                iso->gsi = *(uint32_t *)(ptr + 4);
                iso->flags = *(uint16_t *)(ptr + 8);
            }
        } else if (type == MADT_TYPE_LAPIC_OVERRIDE) {
            lapic_phys = *(uint64_t *)(ptr + 4);
        }

        ptr += len;
    }

    if (g_ioapic_count == 0) {
        klog_warn("IO-APIC: No IO-APICs reported in MADT");
        return;
    }

    /* Map Local APIC MMIO */
    g_lapic_virt = (uintptr_t)PHYS_TO_VIRT(lapic_phys);
    vmm_map_page(&g_kernel_pagemap, g_lapic_virt, lapic_phys,
                 VMM_FLAG_WRITABLE | VMM_FLAG_PRESENT | VMM_FLAG_CACHE_DISABLE);

    /* Initialize Local APIC on BSP */
    lapic_init_cpu();

    /* Map and initialize each IO-APIC */
    for (size_t i = 0; i < g_ioapic_count; i++) {
        ioapic_desc_t *io = &g_ioapics[i];
        io->virt_addr = (uintptr_t)PHYS_TO_VIRT(io->phys_addr);
        vmm_map_page(&g_kernel_pagemap, io->virt_addr, io->phys_addr,
                     VMM_FLAG_WRITABLE | VMM_FLAG_PRESENT | VMM_FLAG_CACHE_DISABLE);

        uint32_t ver = ioapic_read(io, IOAPIC_REG_VER);
        io->max_redirection_entries = ((ver >> 16) & 0xFF) + 1;

        /* Mask all redirection entries initially */
        for (uint32_t pin = 0; pin < io->max_redirection_entries; pin++) {
            ioapic_write(io, IOAPIC_REG_REDTBL_BASE + pin * 2, (1 << 16) | (0x20 + pin));
            ioapic_write(io, IOAPIC_REG_REDTBL_BASE + pin * 2 + 1, 0);
        }

        klog_info("IO-APIC #%u initialized (phys: 0x%08lx, GSI base: %u, Pins: %u)",
                  io->ioapic_id, io->phys_addr, io->gsi_base, io->max_redirection_entries);
    }

    /* Route essential ISA IRQs:
     * IRQ 1 (Keyboard) -> Vector 0x21 (GSI 1)
     * IRQ 12 (PS/2 Mouse) -> Vector 0x2C (GSI 12)
     * NOTE: IRQ 0 (Timer) is NOT routed here — the system tick is owned by
     * lapic_timer_init() (LAPIC timer, TSC-calibrated) with the legacy PIT
     * as fallback on machines without a Local APIC. */
    uint8_t bsp_apic_id = (uint8_t)lapic_get_id();
    ioapic_map_irq(1, 0x21, bsp_apic_id, false, false);
    ioapic_map_irq(12, 0x2C, bsp_apic_id, false, false);


    /* Mask all 16 IRQs on legacy 8259 PIC to prevent interrupt storms */
    pic_disable();

    g_ioapic_active = true;
    klog_info("IO-APIC: Advanced Interrupt Routing active (IRQ 1->0x21, IRQ 12->0x2C, Timer: LAPIC)");
}

