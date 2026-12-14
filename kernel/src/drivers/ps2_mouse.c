/*
 * SzpontOS - PS/2 Mouse Driver (i8042 AUX Port / IRQ 12)
 * Inspired by FreeBSD sys/dev/atkbdc/psm.c
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/ps2_mouse.h>
#include <drivers/mouse.h>
#include <drivers/evdev.h>
#include <drivers/keyboard.h>
#include <drivers/ioapic.h>
#include <drivers/acpi.h>
#include <arch/x86_64/idt.h>
#include <arch/x86_64/io.h>
#include <arch/x86_64/pic.h>
#include <arch/x86_64/pit.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>
#include <kernel/string.h>
#include <kernel/sysctl.h>

#define I8042_DATA_PORT 0x60
#define I8042_STATUS_PORT 0x64
#define I8042_COMMAND_PORT 0x64

#define I8042_STATUS_OBF (1 << 0)
#define I8042_STATUS_IBF (1 << 1)
#define I8042_STATUS_AUX_OBF (1 << 5)

#define I8042_CMD_READ_CONFIG 0x20
#define I8042_CMD_WRITE_CONFIG 0x60
#define I8042_CMD_DISABLE_AUX 0xA7
#define I8042_CMD_ENABLE_AUX 0xA8
#define I8042_CMD_TEST_AUX 0xA9
#define I8042_CMD_WRITE_AUX 0xD4

#define MOUSE_CMD_SET_SCALE11 0xE6
#define MOUSE_CMD_SET_SCALE21 0xE7
#define MOUSE_CMD_SET_RES 0xE8
#define MOUSE_CMD_STATUS_REQ 0xE9
#define MOUSE_CMD_SET_STREAM 0xEA
#define MOUSE_CMD_GET_ID 0xF2
#define MOUSE_CMD_SET_SAMPLE 0xF3
#define MOUSE_CMD_ENABLE_DATA 0xF4
#define MOUSE_CMD_DISABLE_DATA 0xF5
#define MOUSE_CMD_SET_DEFAULT 0xF6
#define MOUSE_CMD_RESET 0xFF

#define MOUSE_RESP_ACK 0xFA
#define MOUSE_RESP_BAT_OK 0xAA

#define MOUSE_QUEUE_SIZE 256

static mouse_packet_t g_mouse_queue[MOUSE_QUEUE_SIZE];
static size_t g_mouse_read_ptr = 0;
static size_t g_mouse_write_ptr = 0;
static spinlock_t g_mouse_lock = SPINLOCK_INIT;

static uint8_t g_packet_bytes[4];
static uint8_t g_packet_idx = 0;
static bool g_has_wheel = false;
static bool g_has_five_buttons = false;
static bool g_mouse_initialized = false;

/*
 * PS/2 Mouse Y Inversion Setting:
 * -1 = Auto-detect (convert Cartesian Y to screen coordinates)
 *  0 = Off (Preserve raw PS/2 Cartesian Y)
 *  1 = On  (Invert Cartesian Y displacement to standard screen coordinates)
 */
static int g_ps2_invert_y = 1;

static __attribute__((unused)) bool is_hypervisor(void) {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    return (ecx & (1U << 31)) != 0;
}

static bool should_invert_y(void) {
    if (g_ps2_invert_y == 1)
        return true;
    if (g_ps2_invert_y == 0)
        return false;
    /* Convert Cartesian PS/2 hardware Y to standard screen coordinates */
    return true;
}

static bool ps2_mouse_send_cmd(uint8_t cmd) {
    return keyboard_aux_command(cmd);
}

static bool ps2_mouse_set_sample_rate(uint8_t rate) {
    return ps2_mouse_send_cmd(MOUSE_CMD_SET_SAMPLE) && ps2_mouse_send_cmd(rate);
}

static void mouse_enqueue_packet(const mouse_packet_t *pkt) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_mouse_lock, &flags);
    size_t next = (g_mouse_write_ptr + 1) % MOUSE_QUEUE_SIZE;
    if (next != g_mouse_read_ptr) {
        g_mouse_queue[g_mouse_write_ptr] = *pkt;
        g_mouse_write_ptr = next;
    }
    spinlock_release_irqrestore(&g_mouse_lock, flags);
}

#include <drivers/mouse.h>

static uint64_t g_last_packet_tick = 0;

void ps2_mouse_handle_byte(uint8_t byte) {
    uint64_t now = pit_get_ticks();
    if (g_packet_idx > 0 && (now - g_last_packet_tick) > 50) {
        /* Timeout (>50ms) between bytes of partial packet: drop and resync */
        g_packet_idx = 0;
    }
    g_last_packet_tick = now;

    /* Byte 0 must have bit 3 set (Sync bit) and must not have X/Y overflow (also drops 0xAA BAT) */
    if (g_packet_idx == 0 && (!(byte & 0x08) || (byte & 0xC0))) {
        /* Discard out-of-sync byte — NEVER forward to keyboard handler */
        return;
    }

    g_packet_bytes[g_packet_idx++] = byte;
    uint8_t max_bytes = g_has_wheel ? 4 : 3;

    if (g_packet_idx >= max_bytes) {
        g_packet_idx = 0;

        uint8_t flags = g_packet_bytes[0];
        /* Per PS/2 spec & Vinix decoder: discard overflowing packets */
        if (flags & 0xC0) {
            return;
        }
        int32_t dx = g_packet_bytes[1];
        int32_t dy = g_packet_bytes[2];
        int8_t dz = 0;
        uint8_t buttons = flags & 0x07;

        /* Sign extension */
        if (flags & 0x10)
            dx |= 0xFFFFFF00; /* X sign bit */
        if (flags & 0x20)
            dy |= 0xFFFFFF00; /* Y sign bit */

        if (should_invert_y()) {
            dy = -dy;
        }

        if (g_has_wheel) {
            uint8_t extra = g_packet_bytes[3];
            if (g_has_five_buttons) {
                if (extra & 0xC0)
                    return;
                if (extra & 0x10)
                    buttons |= (1U << 3);
                if (extra & 0x20)
                    buttons |= (1U << 4);
            }
            int8_t z4 = (int8_t)(extra & 0x0F);
            if (z4 & 0x08)
                z4 = (int8_t)(z4 - 16);
            dz = z4;
        }

        mouse_packet_t pkt;
        pkt.buttons = buttons;
        pkt.dx = dx;
        pkt.dy = dy;
        pkt.dz = dz;

        mouse_enqueue_packet(&pkt);

        /* Push to generic mouse subsystem (which bridges to evdev and /dev/input/mice) */
        mouse_event_t ev;
        ev.buttons = buttons;
        ev.dx = dx;
        ev.dy = dy;
        ev.dz = dz;
        ev.abs_x = 0;
        ev.abs_y = 0;
        ev.is_absolute = false;
        mouse_push_event(&ev);
    }
}

static void mouse_irq_handler(interrupt_frame_t *frame) {
    UNUSED(frame);
    keyboard_handle_irq();
}

void ps2_mouse_init(void) {
    spinlock_init(&g_mouse_lock);
    if (!keyboard_has_i8042()) {
        klog_info("PS/2 Mouse: Skipping AUX probe (no i8042 controller)");
        keyboard_mark_ps2_ready();
        return;
    }

    uint64_t flags = keyboard_controller_acquire();
    g_mouse_initialized = false;
    g_packet_idx = 0;
    g_has_wheel = false;
    g_has_five_buttons = false;

    /* Quiesce keyboard scanning while resetting/probing AUX so KBD scancodes don't interleave */
    keyboard_set_kbd_port_enabled(false);
    keyboard_set_aux_port_enabled(true);
    if (!keyboard_configure_aux(true, false))
        goto no_mouse;

    /* Drain any leftover AUX bytes left by UEFI BIOS before reset */
    while (keyboard_aux_read(2000) >= 0) {
    }

    /* Reset AUX with generous 1000ms ACK + 1500ms BAT timeout (Synaptics resets BEFORE ACKing) */
    bool aux_alive = false;
    if (keyboard_aux_command_timeout(MOUSE_CMD_RESET, 1000000)) {
        int bat = keyboard_aux_read(1500000);
        if (bat == MOUSE_RESP_BAT_OK) {
            (void)keyboard_aux_read(250000); /* Consume mandatory 0x00 Device ID after BAT */
            aux_alive = true;
        }
    }

    /* Non-reset fallback for ThinkPad Synaptics/TrackPoint ECs that reject or timeout 0xFF */
    if (!aux_alive) {
        while (keyboard_aux_read(5000) >= 0) {
        }
        (void)keyboard_aux_command_timeout(MOUSE_CMD_DISABLE_DATA, 250000);
        while (keyboard_aux_read(5000) >= 0) {
        }
        if (keyboard_aux_command_timeout(MOUSE_CMD_GET_ID, 250000)) {
            int id = keyboard_aux_read(250000);
            if (id >= 0) {
                aux_alive = true;
                klog_info("PS/2 Mouse: Detected AUX device without reset (ID=0x%02x)", id);
            }
        }
        if (!aux_alive && keyboard_aux_command_timeout(0xE9 /* STATUS_REQUEST */, 250000)) {
            int s0 = keyboard_aux_read(100000);
            (void)keyboard_aux_read(50000);
            (void)keyboard_aux_read(50000);
            if (s0 >= 0) {
                aux_alive = true;
                klog_info("PS/2 Mouse: Detected AUX device via status request");
            }
        }
    }

    if (!aux_alive)
        goto no_mouse;

    /* Drain any late stray byte before IntelliMouse/ExplorerPS/2 negotiation */
    while (keyboard_aux_read(5000) >= 0) {
    }

    /* IntelliMouse (ID 3) then ExplorerPS/2 5-button (ID 4) negotiation */
    if (ps2_mouse_set_sample_rate(200) && ps2_mouse_set_sample_rate(100) &&
        ps2_mouse_set_sample_rate(80) && ps2_mouse_send_cmd(MOUSE_CMD_GET_ID)) {
        int id = keyboard_aux_read(200000);
        if (id == 3 || id == 4) {
            g_has_wheel = true;
            if (ps2_mouse_set_sample_rate(200) && ps2_mouse_set_sample_rate(200) &&
                ps2_mouse_set_sample_rate(80) && ps2_mouse_send_cmd(MOUSE_CMD_GET_ID)) {
                int id2 = keyboard_aux_read(200000);
                if (id2 == 4)
                    g_has_five_buttons = true;
            }
        }
    }

    /* Optional rate/resolution tuning — non-fatal on laptop touchpads */
    (void)ps2_mouse_set_sample_rate(100);
    if (ps2_mouse_send_cmd(MOUSE_CMD_SET_RES))
        (void)ps2_mouse_send_cmd(3);

    isr_register_handler(IRQ12, mouse_irq_handler);
    if (!keyboard_aux_command_timeout(MOUSE_CMD_ENABLE_DATA, 500000)) {
        klog_warn("PS/2 Mouse: No ACK for enable-data (continuing anyway)");
    }

    /* Re-enable keyboard port clock BEFORE syncing final CCB so KBDINT & ~KBDDIS both commit */
    keyboard_set_kbd_port_enabled(true);
    g_mouse_initialized = true;
    if (!keyboard_configure_aux(true, true)) {
        g_mouse_initialized = false;
        goto no_mouse;
    }
    if (!ioapic_is_active()) {
        pic_clear_mask(2);
        pic_clear_mask(12);
    }
    ioapic_map_irq(12, IRQ12, (uint8_t)lapic_get_id(), false, false);
    keyboard_drain_buffers();
    keyboard_controller_release(flags);
    keyboard_mark_ps2_ready();
    sysctl_register("hw.ps2_mouse.invert_y", CTLTYPE_INT, CTLFLAG_RW, &g_ps2_invert_y, sizeof(int), NULL,
                    "Invert PS/2 Mouse Y Axis (-1=Auto, 0=Off, 1=On)");
    klog_info("PS/2 Mouse: initialized (wheel=%d, five_buttons=%d); keyboard translation preserved",
              g_has_wheel, g_has_five_buttons);
    return;

no_mouse:
    keyboard_set_aux_port_enabled(false);
    keyboard_set_kbd_port_enabled(true);
    keyboard_configure_aux(false, false);
    keyboard_drain_buffers();
    keyboard_controller_release(flags);
    keyboard_mark_ps2_ready();
    klog_info("PS/2 Mouse: absent or unresponsive; AUX disabled cleanly");
}

bool ps2_mouse_is_enabled(void) {
    return g_mouse_initialized;
}

bool ps2_mouse_has_packet(void) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_mouse_lock, &flags);
    bool has_pkt = (g_mouse_read_ptr != g_mouse_write_ptr);
    spinlock_release_irqrestore(&g_mouse_lock, flags);
    return has_pkt;
}

bool ps2_mouse_get_packet(mouse_packet_t *pkt) {
    if (!pkt)
        return false;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_mouse_lock, &flags);
    if (g_mouse_read_ptr == g_mouse_write_ptr) {
        spinlock_release_irqrestore(&g_mouse_lock, flags);
        return false;
    }
    *pkt = g_mouse_queue[g_mouse_read_ptr];
    g_mouse_read_ptr = (g_mouse_read_ptr + 1) % MOUSE_QUEUE_SIZE;
    spinlock_release_irqrestore(&g_mouse_lock, flags);
    return true;
}

ssize_t ps2_mouse_devfs_read(void *buf, size_t count) {
    if (!buf || count < 3)
        return 0;

    mouse_packet_t pkt;
    if (ps2_mouse_get_packet(&pkt)) {
        if (count >= sizeof(mouse_packet_t)) {
            memcpy(buf, &pkt, sizeof(mouse_packet_t));
            return sizeof(mouse_packet_t);
        }

        uint8_t *dst = (uint8_t *)buf;
        uint8_t flags = 0x08 | (pkt.buttons & 0x07);
        if (pkt.dx < 0) flags |= 0x10;
        if (pkt.dy < 0) flags |= 0x20;
        dst[0] = flags;
        dst[1] = (uint8_t)(pkt.dx & 0xFF);
        dst[2] = (uint8_t)(pkt.dy & 0xFF);
        if (count >= 4 && g_has_wheel) {
            dst[3] = (uint8_t)(pkt.dz & 0x0F);
            return 4;
        }
        return 3;
    }
    return 0;
}

