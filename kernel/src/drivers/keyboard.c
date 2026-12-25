/*
 * SzpontOS - Laptop & PC PS/2 (i8042 / atkbd) & Unified Keyboard Driver
 * Combines i8042 hardware quirks, ACPI FADT/MUX probing, and scan set handling
 * from Linux (i8042.c / atkbd.c) and Vinix (console_amd64.v) with a unified
 * IRQ-safe ring/modifier/LED pipeline shared by PS/2 and USB HID keyboards.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/keyboard.h>
#include <drivers/ps2_mouse.h>
#include <drivers/evdev.h>
#include <drivers/tty.h>
#include <drivers/usb.h>
#include <drivers/hid.h>
#include <drivers/acpi.h>
#include <drivers/ioapic.h>
#include <drivers/rtc.h>
#include <arch/x86_64/idt.h>
#include <arch/x86_64/io.h>
#include <arch/x86_64/pic.h>
#include <arch/x86_64/pit.h>
#include <drivers/framebuffer.h>
#include <drivers/serial.h>
#include <sched/process.h>
#include <sched/sched.h>
#include <kernel/signal.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>
#include <kernel/string.h>

/* 8042 Controller Ports & Status Flags */
#define KBD_DATA_PORT 0x60
#define KBD_STATUS_PORT 0x64
#define KBD_COMMAND_PORT 0x64

#define KBDS_OBF 0x01
#define KBDS_IBF 0x02
#define KBDS_SYSTEM_FLAG 0x04
#define KBDS_CMD_DATA 0x08
#define KBDS_INHIBIT_FLAG 0x10
#define KBDS_AUX_OBF 0x20
#define KBDS_TIMEOUT_ERR 0x40
#define KBDS_PARITY_ERR 0x80

/* Controller Commands */
#define KBDC_READ_CTR 0x20
#define KBDC_WRITE_CTR 0x60
#define KBDC_DISABLE_AUX_PORT 0xA7
#define KBDC_ENABLE_AUX_PORT 0xA8
#define KBDC_TEST_AUX_PORT 0xA9
#define KBDC_SELF_TEST 0xAA
#define KBDC_TEST_KBD_PORT 0xAB
#define KBDC_DISABLE_KBD_PORT 0xAD
#define KBDC_ENABLE_KBD_PORT 0xAE
#define KBDC_AUX_LOOP 0xD3
#define KBDC_WRITE_TO_AUX 0xD4

/* Controller Command Byte (CCB) Bits */
#define KBD_CTR_KBDINT 0x01
#define KBD_CTR_AUXINT 0x02
#define KBD_CTR_SYSFLAG 0x04
#define KBD_CTR_KBDDIS 0x10
#define KBD_CTR_AUXDIS 0x20
#define KBD_CTR_XLATE 0x40

/* Keyboard Device Commands & Responses */
#define KBD_CMD_SET_LEDS 0xED
#define KBD_CMD_ECHO 0xEE
#define KBD_CMD_SET_SCANCODE_SET 0xF0
#define KBD_CMD_GET_ID 0xF2
#define KBD_CMD_SET_TYPEMATIC 0xF3
#define KBD_CMD_ENABLE_KBD 0xF4
#define KBD_CMD_DISABLE_KBD 0xF5
#define KBD_CMD_SET_DEFAULTS 0xF6
#define KBD_CMD_RESEND 0xFE
#define KBD_CMD_RESET_BAT 0xFF

#define KBD_RESP_ACK 0xFA
#define KBD_RESP_RESEND 0xFE
#define KBD_RESP_BAT_OK 0xAA
#define KBD_RESP_BAT_FAIL 0xFC
#define KBD_RESP_SELF_TEST_OK 0x55

#define I8042_BUFFER_FLUSH_MAX 256
#define I8042_CTL_TIMEOUT_US 500000
#define KBD_CMD_TIMEOUT_US 250000
#define KBD_RESET_TIMEOUT_US 1000000

#define KEYBOARD_BUFFER_SIZE 1024

/* Unified Input Queues & State protected by g_input_lock */
static spinlock_t g_input_lock = SPINLOCK_INIT;
static char g_kb_buffer[KEYBOARD_BUFFER_SIZE];
static size_t g_kb_read_ptr = 0;
static size_t g_kb_write_ptr = 0;

static uint8_t g_raw_scancode_buf[KEYBOARD_BUFFER_SIZE];
static size_t g_raw_read_ptr = 0;
static size_t g_raw_write_ptr = 0;

/* Unified Modifiers & LED State */
static bool g_lshift = false;
static bool g_rshift = false;
static bool g_lctrl = false;
static bool g_rctrl = false;
static bool g_lalt = false;
static bool g_ralt = false;
static bool g_lgui = false;
static bool g_rgui = false;
static bool g_caps_lock = false;
static bool g_num_lock = true;
static bool g_scroll_lock = false;
static uint8_t g_unified_key_down[32]; /* Bitmap for Linux keycodes 0..255 */

static volatile bool g_ps2_leds_dirty = false;
static volatile bool g_usb_leds_dirty = false;
static uint64_t g_last_ps2_led_ms = 0;
static uint64_t g_last_usb_led_ms = 0;

/* PS/2 Protocol Decoder & Controller State */
static bool g_extended = false;
static bool g_set2_release = false;
static uint8_t g_e1_state = 0; /* 0=idle, 1=expect 1D/14, 2=expect 45/77, 3=break e1, 4=break f0/9d, 5=break c5/77 */
static bool g_is_set2_mode = false;
static bool g_i8042_present = false;
static volatile bool g_ps2_poll_ready = false;
static spinlock_t g_i8042_lock = SPINLOCK_INIT;
static uint8_t g_controller_config = 0;

/* US QWERTY + ISO 102nd Set 1 Translation Tables */
static const char g_scancode_set1_low[128] = {
    0, 27, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b', '\t',
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\r', 0, 'a', 's',
    'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0, '\\', 'z', 'x', 'c', 'v',
    'b', 'n', 'm', ',', '.', '/', 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, '7', '8', '9', '-', '4', '5', '6', '+', '1',
    '2', '3', '0', '.', 0, 0, '<', 0, 0, 0, 0, 0, 0, 0, 0, 0};

static const char g_scancode_set1_shift[128] = {
    0, 27, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b', '\t',
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\r', 0, 'A', 'S',
    'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0, '|', 'Z', 'X', 'C', 'V',
    'B', 'N', 'M', '<', '>', '?', 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, '7', '8', '9', '-', '4', '5', '6', '+', '1',
    '2', '3', '0', '.', 0, 0, '>', 0, 0, 0, 0, 0, 0, 0, 0, 0};

/* Native Set 2 -> Set 1 Table */
static const uint8_t g_set2_to_set1_table[256] = {
    [0x01] = 0x43, /* F9 */
    [0x03] = 0x3F, /* F5 */
    [0x04] = 0x3D, /* F3 */
    [0x05] = 0x3B, /* F1 */
    [0x06] = 0x3C, /* F2 */
    [0x07] = 0x58, /* F12 */
    [0x09] = 0x44, /* F10 */
    [0x0A] = 0x42, /* F8 */
    [0x0B] = 0x40, /* F6 */
    [0x0C] = 0x3E, /* F4 */
    [0x0D] = 0x0F, /* Tab */
    [0x0E] = 0x29, /* ` */
    [0x11] = 0x38, /* LAlt / E0 RAlt */
    [0x12] = 0x2A, /* LShift / E0 Fake LShift */
    [0x14] = 0x1D, /* LCtrl / E0 RCtrl */
    [0x15] = 0x10, /* Q */
    [0x16] = 0x02, /* 1 */
    [0x1A] = 0x2C, /* Z */
    [0x1B] = 0x1F, /* S */
    [0x1C] = 0x1E, /* A */
    [0x1D] = 0x11, /* W */
    [0x1E] = 0x03, /* 2 */
    [0x1F] = 0x5B, /* E0 LGUI */
    [0x21] = 0x2E, /* C */
    [0x22] = 0x2D, /* X */
    [0x23] = 0x20, /* D */
    [0x24] = 0x12, /* E */
    [0x25] = 0x05, /* 4 */
    [0x26] = 0x04, /* 3 */
    [0x27] = 0x5C, /* E0 RGUI */
    [0x29] = 0x39, /* Space */
    [0x2A] = 0x2F, /* V */
    [0x2B] = 0x21, /* F */
    [0x2C] = 0x14, /* T */
    [0x2D] = 0x13, /* R */
    [0x2E] = 0x06, /* 5 */
    [0x2F] = 0x5D, /* E0 Menu */
    [0x31] = 0x31, /* N */
    [0x32] = 0x30, /* B */
    [0x33] = 0x23, /* H */
    [0x34] = 0x22, /* G */
    [0x35] = 0x15, /* Y */
    [0x36] = 0x07, /* 6 */
    [0x3A] = 0x32, /* M */
    [0x3B] = 0x24, /* J */
    [0x3C] = 0x16, /* U */
    [0x3D] = 0x08, /* 7 */
    [0x3E] = 0x09, /* 8 */
    [0x41] = 0x33, /* , */
    [0x42] = 0x25, /* K */
    [0x43] = 0x17, /* I */
    [0x44] = 0x18, /* O */
    [0x45] = 0x0B, /* 0 */
    [0x46] = 0x0A, /* 9 */
    [0x49] = 0x34, /* . */
    [0x4A] = 0x35, /* / (or E0 KPSlash) */
    [0x4B] = 0x26, /* L */
    [0x4C] = 0x27, /* ; */
    [0x4D] = 0x19, /* P */
    [0x4E] = 0x0C, /* - */
    [0x52] = 0x28, /* ' */
    [0x54] = 0x1A, /* [ */
    [0x55] = 0x0D, /* = */
    [0x58] = 0x3A, /* Caps Lock */
    [0x59] = 0x36, /* RShift / E0 Fake RShift */
    [0x5A] = 0x1C, /* Enter / E0 KPEnter */
    [0x5B] = 0x1B, /* ] */
    [0x5D] = 0x2B, /* \ */
    [0x61] = 0x56, /* ISO 102nd (<>|) */
    [0x66] = 0x0E, /* Backspace */
    [0x69] = 0x4F, /* End */
    [0x6B] = 0x4B, /* Left */
    [0x6C] = 0x47, /* Home */
    [0x70] = 0x52, /* Insert */
    [0x71] = 0x53, /* Delete */
    [0x72] = 0x50, /* Down */
    [0x73] = 0x4C, /* Keypad 5 */
    [0x74] = 0x4D, /* Right */
    [0x75] = 0x48, /* Up */
    [0x76] = 0x01, /* Escape */
    [0x77] = 0x45, /* Num Lock */
    [0x78] = 0x57, /* F11 */
    [0x79] = 0x4E, /* Keypad + */
    [0x7A] = 0x51, /* Page Down */
    [0x7B] = 0x4A, /* Keypad - */
    [0x7C] = 0x37, /* Keypad * / E0 PrintScreen */
    [0x7D] = 0x49, /* Page Up */
    [0x7E] = 0x46, /* Scroll Lock */
    [0x83] = 0x41, /* F7 */
    [0x84] = 0x54, /* Alt + SysRq */
};

static uint64_t kbd_uptime_ms(void) {
    struct timespec_kernel ts;
    rtc_get_monotonic(&ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static inline uint8_t kbd_read_status(void) {
    return inb(KBD_STATUS_PORT);
}

static inline uint8_t kbd_read_data(void) {
    return inb(KBD_DATA_PORT);
}

static inline void kbd_write_cmd(uint8_t cmd) {
    outb(KBD_COMMAND_PORT, cmd);
    io_wait();
}

static inline void kbd_write_data(uint8_t data) {
    outb(KBD_DATA_PORT, data);
    io_wait();
}

static void process_ps2_scancode(uint8_t scancode);

static void kbd_deliver_byte(uint8_t status, uint8_t data) {
    if (status & (KBDS_TIMEOUT_ERR | KBDS_PARITY_ERR)) {
        g_extended = false;
        g_set2_release = false;
        g_e1_state = 0;
        return;
    }
    if (status & KBDS_AUX_OBF) {
        if (ps2_mouse_is_enabled())
            ps2_mouse_handle_byte(data);
    } else {
        process_ps2_scancode(data);
    }
}

static bool kbd_wait_write(uint32_t timeout_us) {
    uint32_t elapsed = 0;
    while (elapsed < timeout_us) {
        uint8_t status = kbd_read_status();
        if (status != 0xFF && !(status & KBDS_IBF))
            return true;
        if (status != 0xFF && (status & KBDS_OBF)) {
            uint8_t data = kbd_read_data();
            kbd_deliver_byte(status, data);
        }
        udelay(50);
        io_wait();
        elapsed += 50;
    }
    return false;
}

static int kbd_flush_hardware(void) {
    int count = 0;
    while (count < I8042_BUFFER_FLUSH_MAX) {
        uint8_t status = kbd_read_status();
        if (status == 0xFF || !(status & KBDS_OBF))
            break;
        (void)kbd_read_data();
        udelay(50);
        count++;
    }
    return count;
}

void keyboard_drain_buffers(void) {
    for (int i = 0; i < 64; i++) {
        uint8_t status = kbd_read_status();
        if (status == 0xFF || !(status & KBDS_OBF))
            break;
        kbd_deliver_byte(status, kbd_read_data());
    }
}

static int kbd_read_controller_byte(void) {
    if (!kbd_wait_write(I8042_CTL_TIMEOUT_US))
        return -1;
    kbd_write_cmd(KBDC_READ_CTR);
    for (uint32_t elapsed = 0; elapsed < I8042_CTL_TIMEOUT_US; elapsed += 50) {
        uint8_t status = kbd_read_status();
        if (status != 0xFF && (status & KBDS_OBF)) {
            uint8_t data = kbd_read_data();
            if (!(status & KBDS_AUX_OBF))
                return data;
        }
        udelay(50);
    }
    return -1;
}

static bool kbd_write_controller_byte(uint8_t ccb) {
    if (!kbd_wait_write(I8042_CTL_TIMEOUT_US))
        return false;
    kbd_write_cmd(KBDC_WRITE_CTR);
    if (!kbd_wait_write(I8042_CTL_TIMEOUT_US))
        return false;
    kbd_write_data(ccb);
    udelay(50);
    return true;
}

static int kbd_aux_loop_byte(uint8_t param, uint8_t *out) {
    if (!kbd_wait_write(I8042_CTL_TIMEOUT_US))
        return -1;
    kbd_write_cmd(KBDC_AUX_LOOP);
    if (!kbd_wait_write(I8042_CTL_TIMEOUT_US))
        return -1;
    kbd_write_data(param);
    for (uint32_t elapsed = 0; elapsed < 50000; elapsed += 50) {
        uint8_t st = kbd_read_status();
        if (st != 0xFF && (st & KBDS_OBF)) {
            uint8_t data = kbd_read_data();
            if (st & KBDS_AUX_OBF) {
                if (out)
                    *out = data;
                return 0;
            }
        }
        udelay(50);
    }
    return -1;
}

/* Probe & cleanly disable PS/2 Active Multiplexing (Synaptics / Phoenix laptop ECs) */
static void kbd_disable_active_mux(void) {
    uint8_t val = 0;
    kbd_flush_hardware();
    if (kbd_aux_loop_byte(0xF0, &val) != 0 || val != 0xF0)
        return;
    if (kbd_aux_loop_byte(0xF6, &val) != 0 || val != 0xF6)
        return;
    if (kbd_aux_loop_byte(0xA5, &val) != 0)
        return;
    if (val != 0xA5 && val != 0xAC) {
        klog_info("atkbdc: Disabled PS/2 Active Multiplexing (rev 0x%02x)", val);
    }
}

static int kbd_device_command_timeout(bool aux, uint8_t cmd, bool accept_noack, uint32_t ack_timeout_us) {
    if (ack_timeout_us == 0)
        ack_timeout_us = KBD_CMD_TIMEOUT_US;
    for (int retry = 0; retry < 3; retry++) {
        if (!kbd_wait_write(I8042_CTL_TIMEOUT_US))
            return -1;
        if (aux) {
            kbd_write_cmd(KBDC_WRITE_TO_AUX);
            if (!kbd_wait_write(I8042_CTL_TIMEOUT_US))
                return -1;
        }
        kbd_write_data(cmd);
        for (uint32_t elapsed = 0; elapsed < ack_timeout_us; elapsed += 50) {
            uint8_t status = kbd_read_status();
            if (status != 0xFF && (status & KBDS_OBF)) {
                uint8_t data = kbd_read_data();
                if (!(status & (KBDS_PARITY_ERR | KBDS_TIMEOUT_ERR)) &&
                    !!(status & KBDS_AUX_OBF) == aux) {
                    if (data == KBD_RESP_ACK)
                        return 0;
                    if (data == KBD_RESP_RESEND)
                        break;
                    if (data == KBD_RESP_BAT_FAIL)
                        return -1;
                }
                kbd_deliver_byte(status, data);
            }
            udelay(50);
        }
        if (accept_noack)
            return 0;
    }
    return -1;
}

static int kbd_device_command(bool aux, uint8_t cmd, bool accept_noack) {
    return kbd_device_command_timeout(aux, cmd, accept_noack, KBD_CMD_TIMEOUT_US);
}

static int kbd_send_device_command(uint8_t cmd) {
    return kbd_device_command_timeout(false, cmd, false, KBD_CMD_TIMEOUT_US);
}

static int kbd_read_kbd_byte(uint32_t timeout_us) {
    for (uint32_t elapsed = 0; elapsed < timeout_us; elapsed += 50) {
        uint8_t status = kbd_read_status();
        if (status != 0xFF && (status & KBDS_OBF)) {
            uint8_t data = kbd_read_data();
            if (!(status & KBDS_AUX_OBF) && !(status & (KBDS_PARITY_ERR | KBDS_TIMEOUT_ERR)))
                return data;
            kbd_deliver_byte(status, data);
        }
        udelay(50);
    }
    return -1;
}

uint64_t keyboard_controller_acquire(void) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_i8042_lock, &flags);
    return flags;
}

void keyboard_controller_release(uint64_t flags) {
    spinlock_release_irqrestore(&g_i8042_lock, flags);
}

bool keyboard_has_i8042(void) {
    return g_i8042_present;
}

void keyboard_set_kbd_port_enabled(bool enabled) {
    if (!g_i8042_present)
        return;
    if (!kbd_wait_write(KBD_CMD_TIMEOUT_US))
        return;
    kbd_write_cmd(enabled ? KBDC_ENABLE_KBD_PORT : KBDC_DISABLE_KBD_PORT);
    if (enabled)
        g_controller_config &= (uint8_t)~KBD_CTR_KBDDIS;
    else
        g_controller_config |= KBD_CTR_KBDDIS;
}

void keyboard_set_aux_port_enabled(bool enabled) {
    if (!g_i8042_present)
        return;
    if (!kbd_wait_write(KBD_CMD_TIMEOUT_US))
        return;
    kbd_write_cmd(enabled ? KBDC_ENABLE_AUX_PORT : KBDC_DISABLE_AUX_PORT);
    if (enabled)
        g_controller_config &= (uint8_t)~KBD_CTR_AUXDIS;
    else
        g_controller_config |= KBD_CTR_AUXDIS;
}

bool keyboard_aux_command(uint8_t cmd) {
    return g_i8042_present && kbd_device_command_timeout(true, cmd, false, KBD_CMD_TIMEOUT_US) == 0;
}

bool keyboard_aux_command_timeout(uint8_t cmd, uint32_t timeout_us) {
    return g_i8042_present && kbd_device_command_timeout(true, cmd, false, timeout_us) == 0;
}

int keyboard_aux_read(uint32_t timeout_us) {
    for (uint32_t elapsed = 0; elapsed < timeout_us; elapsed += 50) {
        uint8_t status = kbd_read_status();
        if (status != 0xFF && (status & KBDS_OBF)) {
            uint8_t data = kbd_read_data();
            if ((status & KBDS_AUX_OBF) && !(status & (KBDS_PARITY_ERR | KBDS_TIMEOUT_ERR)))
                return data;
            kbd_deliver_byte(status, data);
        }
        udelay(50);
    }
    return -1;
}

bool keyboard_configure_aux(bool port_enabled, bool irq_enabled) {
    if (!g_i8042_present)
        return false;
    uint8_t config = (uint8_t)(g_controller_config & ~(KBD_CTR_AUXINT | KBD_CTR_AUXDIS));
    config |= KBD_CTR_KBDINT;
    if (!port_enabled)
        config |= KBD_CTR_AUXDIS;
    if (irq_enabled)
        config |= KBD_CTR_AUXINT;
    if (!kbd_write_controller_byte(config))
        return false;
    g_controller_config = config;
    return true;
}

void keyboard_mark_ps2_ready(void) {
    g_ps2_poll_ready = true;
}

/* Input Ring Buffer Helpers (caller holds g_input_lock) */
static void push_char_locked(char ch) {
    size_t next_write = (g_kb_write_ptr + 1) % KEYBOARD_BUFFER_SIZE;
    if (next_write != g_kb_read_ptr) {
        g_kb_buffer[g_kb_write_ptr] = ch;
        g_kb_write_ptr = next_write;
    }
}

static void push_str_locked(const char *str) {
    if (!str)
        return;
    while (*str)
        push_char_locked(*str++);
}

static void push_raw_locked(uint8_t scancode) {
    size_t next_write = (g_raw_write_ptr + 1) % KEYBOARD_BUFFER_SIZE;
    if (next_write != g_raw_read_ptr) {
        g_raw_scancode_buf[g_raw_write_ptr] = scancode;
        g_raw_write_ptr = next_write;
    }
}

void keyboard_push_char(char ch) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_input_lock, &flags);
    push_char_locked(ch);
    spinlock_release_irqrestore(&g_input_lock, flags);
    tty_notify_input();
}

void keyboard_push_str(const char *str) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_input_lock, &flags);
    push_str_locked(str);
    spinlock_release_irqrestore(&g_input_lock, flags);
    tty_notify_input();
}

void keyboard_push_raw_scancode(uint8_t scancode) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_input_lock, &flags);
    push_raw_locked(scancode);
    spinlock_release_irqrestore(&g_input_lock, flags);
    tty_notify_input();
}

bool keyboard_has_raw_scancode(void) {
    keyboard_poll_hardware();
    uint64_t flags;
    spinlock_acquire_irqsave(&g_input_lock, &flags);
    bool has = (g_raw_read_ptr != g_raw_write_ptr);
    spinlock_release_irqrestore(&g_input_lock, flags);
    return has;
}

uint8_t keyboard_get_raw_scancode(void) {
    keyboard_poll_hardware();
    uint64_t flags;
    spinlock_acquire_irqsave(&g_input_lock, &flags);
    if (g_raw_read_ptr == g_raw_write_ptr) {
        spinlock_release_irqrestore(&g_input_lock, flags);
        return 0;
    }
    uint8_t sc = g_raw_scancode_buf[g_raw_read_ptr];
    g_raw_read_ptr = (g_raw_read_ptr + 1) % KEYBOARD_BUFFER_SIZE;
    spinlock_release_irqrestore(&g_input_lock, flags);
    return sc;
}

void keyboard_raw_flush(void) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_input_lock, &flags);
    g_raw_read_ptr = g_raw_write_ptr;
    spinlock_release_irqrestore(&g_input_lock, flags);
}

uint8_t keyboard_get_modifiers(void) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_input_lock, &flags);
    uint8_t mods = 0;
    if (g_lshift)
        mods |= KBD_MOD_LSHIFT;
    if (g_rshift)
        mods |= KBD_MOD_RSHIFT;
    if (g_lctrl)
        mods |= KBD_MOD_LCTRL;
    if (g_rctrl)
        mods |= KBD_MOD_RCTRL;
    if (g_lalt)
        mods |= KBD_MOD_LALT;
    if (g_ralt)
        mods |= KBD_MOD_RALT;
    if (g_caps_lock)
        mods |= KBD_MOD_CAPSLOCK;
    if (g_num_lock)
        mods |= KBD_MOD_NUMLOCK;
    spinlock_release_irqrestore(&g_input_lock, flags);
    return mods;
}

uint8_t keyboard_get_led_mask(void) {
    uint8_t leds = 0;
    if (g_scroll_lock)
        leds |= 0x01;
    if (g_num_lock)
        leds |= 0x02;
    if (g_caps_lock)
        leds |= 0x04;
    return leds;
}

bool keyboard_is_caps_lock(void) { return g_caps_lock; }
bool keyboard_is_num_lock(void) { return g_num_lock; }
bool keyboard_is_scroll_lock(void) { return g_scroll_lock; }

static void kbd_write_ps2_leds_now(uint8_t leds) {
    if (!g_i8042_present)
        return;
    if (kbd_device_command(false, KBD_CMD_SET_LEDS, false) == 0) {
        (void)kbd_device_command(false, leds, true);
    }
}

void keyboard_set_leds(bool numlock, bool capslock, bool scrolllock) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_input_lock, &flags);
    g_num_lock = numlock;
    g_caps_lock = capslock;
    g_scroll_lock = scrolllock;
    g_ps2_leds_dirty = true;
    g_usb_leds_dirty = true;
    spinlock_release_irqrestore(&g_input_lock, flags);

    keyboard_sync_leds_async();
}

void keyboard_sync_leds_async(void) {
    uint64_t now_ms = kbd_uptime_ms();
    uint8_t leds = keyboard_get_led_mask();

    if (g_i8042_present && g_ps2_leds_dirty && (now_ms - g_last_ps2_led_ms) >= 50) {
        uint64_t irq_flags;
        __asm__ volatile("pushfq; popq %0; cli" : "=r"(irq_flags) :: "memory");
        if (spinlock_try_acquire(&g_i8042_lock)) {
            g_ps2_leds_dirty = false;
            g_last_ps2_led_ms = now_ms;
            kbd_write_ps2_leds_now(leds);
            spinlock_release(&g_i8042_lock);
        }
        if (irq_flags & (1ULL << 9))
            __asm__ volatile("sti" ::: "memory");
    }

    if (g_usb_leds_dirty && (now_ms - g_last_usb_led_ms) >= 50) {
        g_usb_leds_dirty = false;
        g_last_usb_led_ms = now_ms;
        usb_hid_notify_leds(leds);
    }
}

void keyboard_tick(void) {
    usb_hid_tick();
    keyboard_sync_leds_async();

    /*
     * Resilient bare-metal fallback: if a laptop EC/IO-APIC missed an edge IRQ1/IRQ12
     * interrupt, safely try-lock drain up to 32 bytes at 1000 Hz so epoll/InputThread wakes.
     */
    if (g_i8042_present && g_ps2_poll_ready) {
        uint8_t st = kbd_read_status();
        if (st != 0xFF && (st & KBDS_OBF)) {
            if (spinlock_try_acquire(&g_i8042_lock)) {
                for (int i = 0; i < 32; i++) {
                    uint8_t s = kbd_read_status();
                    if (s == 0xFF || !(s & KBDS_OBF))
                        break;
                    uint8_t d = kbd_read_data();
                    kbd_deliver_byte(s, d);
                }
                spinlock_release(&g_i8042_lock);
            }
        }
    }
}

void keyboard_force_set2_mode(void) {
    g_is_set2_mode = true;
}

static void translate_tty_key_locked(uint16_t linux_keycode, uint8_t sc, bool is_e0) {
    /* Special extended / function / navigation keys -> VT/xterm sequences */
    switch (linux_keycode) {
    case 1: push_char_locked(0x1B); return;         /* KEY_ESC */
    case 59: push_str_locked("\033OP"); return;     /* F1 */
    case 60: push_str_locked("\033OQ"); return;     /* F2 */
    case 61: push_str_locked("\033OR"); return;     /* F3 */
    case 62: push_str_locked("\033OS"); return;     /* F4 */
    case 63: push_str_locked("\033[15~"); return;   /* F5 */
    case 64: push_str_locked("\033[17~"); return;   /* F6 */
    case 65: push_str_locked("\033[18~"); return;   /* F7 */
    case 66: push_str_locked("\033[19~"); return;   /* F8 */
    case 67: push_str_locked("\033[20~"); return;   /* F9 */
    case 68: push_str_locked("\033[21~"); return;   /* F10 */
    case 87: push_str_locked("\033[23~"); return;   /* F11 */
    case 88: push_str_locked("\033[24~"); return;   /* F12 */
    case 103: push_str_locked("\033[A"); return;    /* KEY_UP */
    case 108: push_str_locked("\033[B"); return;    /* KEY_DOWN */
    case 106: push_str_locked("\033[C"); return;    /* KEY_RIGHT */
    case 105: push_str_locked("\033[D"); return;    /* KEY_LEFT */
    case 102: push_str_locked("\033[H"); return;    /* KEY_HOME */
    case 107: push_str_locked("\033[F"); return;    /* KEY_END */
    case 104: push_str_locked("\033[5~"); return;   /* KEY_PAGEUP */
    case 109: push_str_locked("\033[6~"); return;   /* KEY_PAGEDOWN */
    case 110: push_str_locked("\033[2~"); return;   /* KEY_INSERT */
    case 111: push_str_locked("\033[3~"); return;   /* KEY_DELETE */
    case 96: push_char_locked('\r'); return;        /* KEY_KPENTER */
    case 98: push_char_locked('/'); return;         /* KEY_KPSLASH */
    default: break;
    }

    if (is_e0)
        return;

    /* Numpad with NumLock off acts as navigation keys */
    if (!g_num_lock) {
        switch (linux_keycode) {
        case 71: push_str_locked("\033[H"); return;
        case 72: push_str_locked("\033[A"); return;
        case 73: push_str_locked("\033[5~"); return;
        case 75: push_str_locked("\033[D"); return;
        case 76: push_char_locked('5'); return;
        case 77: push_str_locked("\033[C"); return;
        case 79: push_str_locked("\033[F"); return;
        case 80: push_str_locked("\033[B"); return;
        case 81: push_str_locked("\033[6~"); return;
        case 82: push_str_locked("\033[2~"); return;
        case 83: push_str_locked("\033[3~"); return;
        default: break;
        }
    }

    uint8_t s = sc ? (sc & 0x7F) : (linux_keycode < 128 ? (uint8_t)linux_keycode : 0);
    if (s == 0 || s >= 128)
        return;

    bool shift = (g_lshift || g_rshift);
    bool ctrl = (g_lctrl || g_rctrl);
    bool alt = (g_lalt || g_ralt);

    char base = g_scancode_set1_low[s];
    bool use_shift = shift;
    if (g_caps_lock && base >= 'a' && base <= 'z')
        use_shift = !use_shift;
    char ch = use_shift ? g_scancode_set1_shift[s] : base;
    if (ch == 0)
        return;

    if (ctrl) {
        char lower = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
        if (lower >= 'a' && lower <= 'z') {
            push_char_locked((char)(lower - 'a' + 1));
            return;
        }
        if (ch == '@' || ch == '2' || ch == ' ') { push_char_locked(0x00); return; }
        if (ch == '[') { push_char_locked(0x1B); return; }
        if (ch == '\\') { push_char_locked(0x1C); return; }
        if (ch == ']') { push_char_locked(0x1D); return; }
        if (ch == '^' || ch == '6') { push_char_locked(0x1E); return; }
        if (ch == '_' || ch == '-') { push_char_locked(0x1F); return; }
        if (ch == '?') { push_char_locked(0x7F); return; }
        if (ch == '\r' || ch == '\n') { push_char_locked('\r'); return; }
    }

    if (alt && (uint8_t)ch >= 0x20 && (uint8_t)ch < 0x7F) {
        push_char_locked(0x1B);
    }
    push_char_locked(ch);
}

void keyboard_report_unified_key(uint16_t linux_keycode, bool pressed, bool is_repeat, uint8_t raw_set1_scancode,
                                 bool is_e0) {
    bool notify_tty = false;
    int32_t ev_val = pressed ? (is_repeat ? 2 : 1) : 0;

    uint64_t flags;
    spinlock_acquire_irqsave(&g_input_lock, &flags);

    /* Keep track of unified pressed state to avoid spurious repeat toggles */
    bool was_down = false;
    if (linux_keycode < 256) {
        uint8_t mask = (uint8_t)(1U << (linux_keycode & 7));
        was_down = (g_unified_key_down[linux_keycode >> 3] & mask) != 0;
        if (pressed)
            g_unified_key_down[linux_keycode >> 3] |= mask;
        else
            g_unified_key_down[linux_keycode >> 3] &= (uint8_t)~mask;
    }

    /* Update unified modifier state */
    switch (linux_keycode) {
    case 42: g_lshift = pressed; break;
    case 54: g_rshift = pressed; break;
    case 29: g_lctrl = pressed; break;
    case 97: g_rctrl = pressed; break;
    case 56: g_lalt = pressed; break;
    case 100: g_ralt = pressed; break;
    case 125: g_lgui = pressed; break;
    case 126: g_rgui = pressed; break;
    case 58: /* KEY_CAPSLOCK */
        if (pressed && !is_repeat && !was_down) {
            g_caps_lock = !g_caps_lock;
            g_ps2_leds_dirty = true;
            g_usb_leds_dirty = true;
        }
        break;
    case 69: /* KEY_NUMLOCK */
        if (pressed && !is_repeat && !was_down) {
            g_num_lock = !g_num_lock;
            g_ps2_leds_dirty = true;
            g_usb_leds_dirty = true;
        }
        break;
    case 70: /* KEY_SCROLLLOCK */
        if (pressed && !is_repeat && !was_down) {
            g_scroll_lock = !g_scroll_lock;
            g_ps2_leds_dirty = true;
            g_usb_leds_dirty = true;
        }
        break;
    default:
        break;
    }

    /* Emit raw AT Set 1 bytes atomically (never orphan 0xE0) */
    if (raw_set1_scancode != 0) {
        if (is_e0)
            push_raw_locked(0xE0);
        push_raw_locked((uint8_t)((raw_set1_scancode & 0x7F) | (pressed ? 0 : 0x80)));
        notify_tty = true;
    }

    /* Emit console TTY characters/escapes on press/repeat */
    if (pressed && linux_keycode != 42 && linux_keycode != 54 && linux_keycode != 29 &&
        linux_keycode != 97 && linux_keycode != 56 && linux_keycode != 100 &&
        linux_keycode != 125 && linux_keycode != 126 && linux_keycode != 58 &&
        linux_keycode != 69 && linux_keycode != 70) {
        size_t before = g_kb_write_ptr;
        translate_tty_key_locked(linux_keycode, raw_set1_scancode, is_e0);
        if (g_kb_write_ptr != before)
            notify_tty = true;
    }

    spinlock_release_irqrestore(&g_input_lock, flags);

    if (linux_keycode > 0) {
        evdev_push_key_value(linux_keycode, ev_val);
    }
    if (notify_tty) {
        tty_notify_input();
    }
}

void keyboard_report_pause_key(void) {
    static const uint8_t pause_seq[6] = {0xE1, 0x1D, 0x45, 0xE1, 0x9D, 0xC5};
    uint64_t flags;
    spinlock_acquire_irqsave(&g_input_lock, &flags);
    for (size_t i = 0; i < 6; i++)
        push_raw_locked(pause_seq[i]);
    spinlock_release_irqrestore(&g_input_lock, flags);

    evdev_push_key_value(119 /* KEY_PAUSE */, 1);
    evdev_push_key_value(119 /* KEY_PAUSE */, 0);
    tty_notify_input();
}

static uint16_t map_e0_scancode_to_linux(uint8_t set1_low, uint8_t set2_raw, bool from_set2, uint8_t *out_set1,
                                         bool *out_force_release) {
    *out_force_release = false;
    if (from_set2) {
        switch (set2_raw) {
        case 0x1F: *out_set1 = 0x5B; return 125; /* KEY_LEFTMETA */
        case 0x27: *out_set1 = 0x5C; return 126; /* KEY_RIGHTMETA */
        case 0x2F: *out_set1 = 0x5D; return 127; /* KEY_COMPOSE */
        case 0x7C: *out_set1 = 0x37; return 99;  /* KEY_SYSRQ (PrintScreen) */
        case 0x23: *out_set1 = 0x20; return 113; /* KEY_MUTE */
        case 0x21: *out_set1 = 0x2E; return 114; /* KEY_VOLUMEDOWN */
        case 0x32: *out_set1 = 0x30; return 115; /* KEY_VOLUMEUP */
        case 0x34: *out_set1 = 0x22; return 164; /* KEY_PLAYPAUSE */
        case 0x3B: *out_set1 = 0x24; return 166; /* KEY_STOPCD */
        case 0x15: *out_set1 = 0x10; return 165; /* KEY_PREVIOUSSONG */
        case 0x4D: *out_set1 = 0x19; return 163; /* KEY_NEXTSONG */
        case 0x2B: *out_set1 = 0x21; return 140; /* KEY_CALC */
        case 0x37: *out_set1 = 0x5E; *out_force_release = true; return 116; /* KEY_POWER */
        case 0x3F: *out_set1 = 0x5F; *out_force_release = true; return 142; /* KEY_SLEEP */
        case 0x5E: *out_set1 = 0x63; *out_force_release = true; return 143; /* KEY_WAKEUP */
        default: break;
        }
    }

    *out_set1 = set1_low;
    switch (set1_low) {
    case 0x48: return 103; /* KEY_UP */
    case 0x50: return 108; /* KEY_DOWN */
    case 0x4D: return 106; /* KEY_RIGHT */
    case 0x4B: return 105; /* KEY_LEFT */
    case 0x47: return 102; /* KEY_HOME */
    case 0x4F: return 107; /* KEY_END */
    case 0x49: return 104; /* KEY_PAGEUP */
    case 0x51: return 109; /* KEY_PAGEDOWN */
    case 0x52: return 110; /* KEY_INSERT */
    case 0x53: return 111; /* KEY_DELETE */
    case 0x1C: return 96;  /* KEY_KPENTER */
    case 0x35: return 98;  /* KEY_KPSLASH */
    case 0x1D: return 97;  /* KEY_RIGHTCTRL */
    case 0x38: return 100; /* KEY_RIGHTALT */
    case 0x5B: return 125; /* KEY_LEFTMETA */
    case 0x5C: return 126; /* KEY_RIGHTMETA */
    case 0x5D: return 127; /* KEY_COMPOSE */
    case 0x37: return 99;  /* KEY_SYSRQ */
    case 0x20: return 113; /* KEY_MUTE */
    case 0x2E: return 114; /* KEY_VOLUMEDOWN */
    case 0x30: return 115; /* KEY_VOLUMEUP */
    case 0x22: return 164; /* KEY_PLAYPAUSE */
    case 0x24: return 166; /* KEY_STOPCD */
    case 0x10: return 165; /* KEY_PREVIOUSSONG */
    case 0x19: return 163; /* KEY_NEXTSONG */
    case 0x5E: *out_force_release = true; return 116; /* KEY_POWER */
    case 0x5F: *out_force_release = true; return 142; /* KEY_SLEEP */
    case 0x63: *out_force_release = true; return 143; /* KEY_WAKEUP */
    case 0x2A: /* PrintScreen fake LShift */
    case 0x36: /* PrintScreen fake RShift */
        return 0;
    default:
        return 0;
    }
}

static void process_ps2_scancode(uint8_t scancode) {
    if (scancode == KBD_RESP_ACK || scancode == KBD_RESP_RESEND || scancode == KBD_CMD_ECHO ||
        scancode == KBD_RESP_BAT_FAIL || scancode == 0xFD || scancode == 0xFF || scancode == 0x00)
        return;

    /* Pause / Break 0xE1 sequence state machine (never swallow unrelated real keys) */
    if (g_e1_state != 0) {
        if (g_is_set2_mode) {
            if (g_e1_state == 1 && scancode == 0x14) { g_e1_state = 2; return; }
            if (g_e1_state == 2 && scancode == 0x77) { g_e1_state = 3; return; }
            if (g_e1_state == 3 && scancode == 0xE1) { g_e1_state = 4; return; }
            if (g_e1_state == 4 && scancode == 0xF0) { g_e1_state = 5; return; }
            if (g_e1_state == 5 && scancode == 0x14) { g_e1_state = 6; return; }
            if (g_e1_state == 6 && scancode == 0xF0) { g_e1_state = 7; return; }
            if (g_e1_state == 7 && scancode == 0x77) {
                g_e1_state = 0;
                keyboard_report_pause_key();
                return;
            }
        } else {
            if (g_e1_state == 1 && scancode == 0x1D) { g_e1_state = 2; return; }
            if (g_e1_state == 2 && scancode == 0x45) { g_e1_state = 3; return; }
            if (g_e1_state == 3 && scancode == 0xE1) { g_e1_state = 4; return; }
            if (g_e1_state == 4 && scancode == 0x9D) { g_e1_state = 5; return; }
            if (g_e1_state == 5 && scancode == 0xC5) {
                g_e1_state = 0;
                keyboard_report_pause_key();
                return;
            }
        }
        g_e1_state = 0;
    }

    if (scancode == 0xE1) {
        g_extended = false;
        g_set2_release = false;
        g_e1_state = 1;
        return;
    }

    if (scancode == 0xE0) {
        g_extended = true;
        return;
    }

    if (g_is_set2_mode) {
        if (scancode == 0xF0) {
            g_set2_release = true;
            return;
        }
        if (scancode == KBD_RESP_BAT_OK && !g_set2_release) {
            /* Ignore stray BAT OK from warm resume in Set 2 (never ignore 0xAA in Set 1 = LShift break) */
            g_extended = false;
            return;
        }

        uint8_t set2_raw = scancode;
        bool release = g_set2_release;
        g_set2_release = false;
        uint8_t mapped = g_set2_to_set1_table[set2_raw];
        bool ext = g_extended;
        g_extended = false;

        if (ext) {
            uint8_t raw1 = 0;
            bool force_rel = false;
            uint16_t ev = map_e0_scancode_to_linux(mapped, set2_raw, true, &raw1, &force_rel);
            if (ev == 0 && raw1 == 0)
                return;
            keyboard_report_unified_key(ev, !release, false, raw1, true);
            if (!release && force_rel && ev != 0)
                keyboard_report_unified_key(ev, false, false, raw1, true);
            return;
        }

        if (!mapped)
            return;

        uint16_t ev = (mapped == 0x54) ? 99 : mapped;
        keyboard_report_unified_key(ev, !release, false, mapped, false);
        return;
    }

    /* Set 1 (XT Translated) Mode */
    if (g_extended) {
        g_extended = false;
        bool release = (scancode & 0x80) != 0;
        uint8_t base1 = scancode & 0x7F;
        uint8_t raw1 = 0;
        bool force_rel = false;
        uint16_t ev = map_e0_scancode_to_linux(base1, base1, false, &raw1, &force_rel);
        if (raw1 == 0 && ev == 0)
            return;
        keyboard_report_unified_key(ev, !release, false, raw1, true);
        if (!release && force_rel && ev != 0)
            keyboard_report_unified_key(ev, false, false, raw1, true);
        return;
    }

    /* Handle one-shot high-bit laptop codes (e.g. Hangul/Hanja 0xF1/0xF2) */
    if (scancode == 0xF1 || scancode == 0xF2) {
        return;
    }

    bool release = (scancode & 0x80) != 0;
    uint8_t base1 = scancode & 0x7F;
    uint16_t ev = (base1 == 0x54) ? 99 : base1;
    keyboard_report_unified_key(ev, !release, false, base1, false);
}

void keyboard_handle_incoming_byte(uint8_t scancode) {
    process_ps2_scancode(scancode);
}

void keyboard_poll_hardware(void) {
    usb_poll();
    keyboard_sync_leds_async();

    if (!g_i8042_present)
        return;

    uint8_t quick_status = kbd_read_status();
    if (quick_status == 0xFF || !(quick_status & KBDS_OBF))
        return;

    uint64_t flags;
    spinlock_acquire_irqsave(&g_i8042_lock, &flags);
    for (int i = 0; i < 64; i++) {
        uint8_t status = kbd_read_status();
        if (status == 0xFF || !(status & KBDS_OBF))
            break;
        uint8_t data = kbd_read_data();
        kbd_deliver_byte(status, data);
    }
    spinlock_release_irqrestore(&g_i8042_lock, flags);
}

void keyboard_handle_irq(void) {
    if (!g_i8042_present)
        return;

    uint64_t flags;
    spinlock_acquire_irqsave(&g_i8042_lock, &flags);
    for (int i = 0; i < 64; i++) {
        uint8_t status = kbd_read_status();
        if (status == 0xFF || !(status & KBDS_OBF))
            break;
        uint8_t data = kbd_read_data();
        kbd_deliver_byte(status, data);
    }
    spinlock_release_irqrestore(&g_i8042_lock, flags);
}

static void keyboard_irq_handler(interrupt_frame_t *frame) {
    UNUSED(frame);
    keyboard_handle_irq();
}

void keyboard_relax(void) {
    static unsigned int usb_div = 0;
    if ((++usb_div & 0x3F) == 0) {
        usb_poll();
        keyboard_tick();
    }
#if defined(__x86_64__) || defined(_M_X64)
    __asm__ volatile("sti; pause" ::: "memory");
#endif
    udelay(100);
}

void keyboard_init(void) {
    spinlock_init(&g_i8042_lock);
    spinlock_init(&g_input_lock);
    memset(g_unified_key_down, 0, sizeof(g_unified_key_down));
    g_ps2_poll_ready = false;

    uint8_t early_status = kbd_read_status();
    if (!acpi_has_8042_controller() && early_status == 0xFF) {
        g_i8042_present = false;
        klog_info("atkbdc: ACPI FADT reports no i8042 controller and 0x64 floating; using USB HID input");
        return;
    }

    uint64_t irq_flags = keyboard_controller_acquire();
    early_status = kbd_read_status();
    if (early_status == 0xFF) {
        keyboard_controller_release(irq_flags);
        g_i8042_present = false;
        klog_info("atkbdc: No i8042 controller detected on 0x64");
        return;
    }
    if (!acpi_has_8042_controller()) {
        klog_info("atkbdc: FADT 8042 bit clear, probing live i8042 controller (status=0x%02x, OEM='%s')",
                  early_status, acpi_get_oem_id());
    }

    /* 1. Quiesce both KBD & AUX clocks and drain stale EC/BIOS bytes */
    if (kbd_wait_write(I8042_CTL_TIMEOUT_US))
        kbd_write_cmd(KBDC_DISABLE_KBD_PORT);
    if (kbd_wait_write(I8042_CTL_TIMEOUT_US))
        kbd_write_cmd(KBDC_DISABLE_AUX_PORT);

    if (kbd_flush_hardware() >= I8042_BUFFER_FLUSH_MAX && (kbd_read_status() & KBDS_OBF)) {
        keyboard_controller_release(irq_flags);
        g_i8042_present = false;
        klog_warn("atkbdc: i8042 output buffer stuck full; skipping PS/2");
        return;
    }

    /* 2. Disable Active Multiplexing only on non-Lenovo hardware (ThinkPad ECs need SERIO_QUIRK_NOMUX) */
    if (!acpi_is_lenovo_oem()) {
        kbd_disable_active_mux();
        kbd_flush_hardware();
    } else {
        klog_info("atkbdc: Lenovo/ThinkPad EC detected (OEM='%s'); skipping 0xD3 active-mux probe",
                  acpi_get_oem_id());
    }

    /* 3. Run Controller Self-Test cleanly (rewriting CCB afterwards since 0xAA resets EC defaults) */
    int pre_ccb = kbd_read_controller_byte();
    if (pre_ccb < 0) {
        if (!acpi_has_8042_controller()) {
            keyboard_controller_release(irq_flags);
            g_i8042_present = false;
            klog_info("atkbdc: No responsive i8042 controller behind 0x64; skipping PS/2");
            return;
        }
        pre_ccb = KBD_CTR_XLATE | KBD_CTR_SYSFLAG;
    }

    if (kbd_wait_write(I8042_CTL_TIMEOUT_US)) {
        kbd_write_cmd(KBDC_SELF_TEST);
        int st_res = kbd_read_kbd_byte(500000);
        if (st_res != KBD_RESP_SELF_TEST_OK) {
            klog_warn("atkbdc: Self-test returned 0x%02x (expected 0x55), continuing safely",
                      st_res >= 0 ? (unsigned)st_res : 0xFFU);
        }
    }

    /* Re-disable both ports after self-test and flush */
    if (kbd_wait_write(I8042_CTL_TIMEOUT_US))
        kbd_write_cmd(KBDC_DISABLE_KBD_PORT);
    if (kbd_wait_write(I8042_CTL_TIMEOUT_US))
        kbd_write_cmd(KBDC_DISABLE_AUX_PORT);
    kbd_flush_hardware();

    if (kbd_wait_write(I8042_CTL_TIMEOUT_US)) {
        kbd_write_cmd(KBDC_TEST_KBD_PORT);
        int kbd_test = kbd_read_kbd_byte(200000);
        if (kbd_test != 0x00) {
            klog_warn("atkbdc: KBD interface test returned 0x%02x (continuing)",
                      kbd_test >= 0 ? (unsigned)kbd_test : 0xFFU);
        }
    }

    /* 4. Read CCB until stable, then configure translation & keep IRQs masked during probe */
    int ccb = pre_ccb;
    int prev_ccb = -1;
    for (int attempt = 0; attempt < 4; attempt++) {
        int val = kbd_read_controller_byte();
        if (val < 0)
            break;
        ccb = val;
        if (val == prev_ccb)
            break;
        prev_ccb = val;
    }

    ccb &= ~(KBD_CTR_KBDINT | KBD_CTR_AUXINT | KBD_CTR_KBDDIS);
    ccb |= KBD_CTR_AUXDIS | KBD_CTR_XLATE | KBD_CTR_SYSFLAG;
    if (!kbd_write_controller_byte((uint8_t)ccb))
        goto failed;
    int actual = kbd_read_controller_byte();
    if (actual < 0)
        actual = ccb;

    g_is_set2_mode = !(actual & KBD_CTR_XLATE);
    /* Enable KBD clock only; keep AUX disabled until ps2_mouse_init() */
    g_controller_config = (uint8_t)((actual & ~KBD_CTR_KBDDIS) | KBD_CTR_AUXDIS);
    if (!kbd_write_controller_byte(g_controller_config))
        goto failed;
    if (kbd_wait_write(I8042_CTL_TIMEOUT_US))
        kbd_write_cmd(KBDC_ENABLE_KBD_PORT);
    kbd_flush_hardware();

    /* 5. Negotiate with laptop/PC AT keyboard (ThinkPad ECs may reset slow or omit optional ACKs) */
    (void)kbd_device_command_timeout(false, KBD_CMD_DISABLE_KBD, true, KBD_CMD_TIMEOUT_US);
    kbd_flush_hardware();

    int id0 = -1;
    if (kbd_send_device_command(KBD_CMD_GET_ID) == 0) {
        id0 = kbd_read_kbd_byte(50000);
        if (id0 == 0xAB || id0 == 0xAC) {
            int id1 = kbd_read_kbd_byte(50000);
            klog_info("atkbd: PS/2 Keyboard ID=0x%02x%02x", id0, id1 >= 0 ? id1 : 0);
        }
    }

    /* Reset keyboard cleanly if ID probe failed or on Lenovo ThinkPads (SERIO_QUIRK_RESET_ALWAYS on Skylake ThinkPads) */
    if (id0 < 0 || acpi_is_lenovo_oem()) {
        if (kbd_device_command_timeout(false, KBD_CMD_RESET_BAT, false, KBD_RESET_TIMEOUT_US) == 0) {
            int bat = kbd_read_kbd_byte(1500000);
            klog_info("atkbd: PS/2 Keyboard reset BAT=0x%02x", bat >= 0 ? (unsigned)bat : 0xFFU);
            kbd_flush_hardware();
        }
    }

    if (kbd_send_device_command(KBD_CMD_SET_SCANCODE_SET) != 0 || kbd_send_device_command(2) != 0) {
        if (g_is_set2_mode && kbd_send_device_command(KBD_CMD_SET_SCANCODE_SET) == 0 &&
            kbd_send_device_command(0) == 0) {
            int cur_set = kbd_read_kbd_byte(50000);
            if (cur_set == 1 || cur_set == 0x43)
                g_is_set2_mode = false;
        }
    }

    /* Set responsive typematic repeat (~500ms delay, ~30cps); non-fatal if EC omits ACK */
    if (kbd_send_device_command(KBD_CMD_SET_TYPEMATIC) == 0) {
        (void)kbd_device_command_timeout(false, 0x20, true, KBD_CMD_TIMEOUT_US);
    }

    if (kbd_send_device_command(KBD_CMD_ENABLE_KBD) != 0)
        klog_warn("atkbd: No ACK for enable-scanning (continuing)");

    /* Program initial LEDs cleanly before enabling IRQ1 */
    kbd_write_ps2_leds_now(keyboard_get_led_mask());

    isr_register_handler(IRQ1, keyboard_irq_handler);
    g_i8042_present = true;

    g_controller_config |= KBD_CTR_KBDINT;
    g_controller_config &= (uint8_t)~KBD_CTR_KBDDIS;
    if (!kbd_write_controller_byte(g_controller_config))
        klog_warn("atkbdc: Failed to enable KBDINT in CCB; polling fallback active");
    if (kbd_wait_write(I8042_CTL_TIMEOUT_US))
        kbd_write_cmd(KBDC_ENABLE_KBD_PORT);

    if (!ioapic_is_active())
        pic_clear_mask(1);
    ioapic_map_irq(1, IRQ1, (uint8_t)lapic_get_id(), false, false);
    keyboard_drain_buffers();
    keyboard_controller_release(irq_flags);

    klog_info("atkbd: CCB=0x%02x, mode=%s, IRQ1 and console polling enabled",
              g_controller_config, g_is_set2_mode ? "Set 2 native" : "Set 1 translated");
    return;

failed:
    if (kbd_wait_write(50000))
        kbd_write_cmd(KBDC_ENABLE_KBD_PORT);
    if (kbd_wait_write(50000))
        kbd_write_cmd(KBDC_ENABLE_AUX_PORT);
    keyboard_controller_release(irq_flags);
    klog_error("atkbdc: Controller setup timed out");
}

bool keyboard_has_char(void) {
    while (!tty_serial_separate() && serial_received()) {
        char c = serial_getc();
        keyboard_push_char(c);
    }

    keyboard_poll_hardware();

    uint64_t flags;
    spinlock_acquire_irqsave(&g_input_lock, &flags);
    bool has = (g_kb_read_ptr != g_kb_write_ptr);
    spinlock_release_irqrestore(&g_input_lock, flags);
    return has;
}

char keyboard_getc(void) {
    while (!keyboard_has_char()) {
        keyboard_relax();
    }

    uint64_t flags;
    spinlock_acquire_irqsave(&g_input_lock, &flags);
    char ch = 0;
    if (g_kb_read_ptr != g_kb_write_ptr) {
        ch = g_kb_buffer[g_kb_read_ptr];
        g_kb_read_ptr = (g_kb_read_ptr + 1) % KEYBOARD_BUFFER_SIZE;
    }
    spinlock_release_irqrestore(&g_input_lock, flags);
    return ch;
}

void keyboard_flush(void) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_input_lock, &flags);
    g_kb_read_ptr = g_kb_write_ptr;
    spinlock_release_irqrestore(&g_input_lock, flags);
}
