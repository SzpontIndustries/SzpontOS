/*
 * SzpontOS - Universal USB HID (Human Interface Device) Driver
 * Supports Multiple External USB Keyboards, Composite Media/Consumer Interfaces,
 * Report Descriptor Parsing (NKRO bitfields & 6KRO/Boot Fallback), Mice,
 * Deferred Multi-Keyboard LED Sync, Software Typematic Repeat & Clean Unplug Release.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/hid.h>
#include <drivers/evdev.h>
#include <drivers/keyboard.h>
#include <drivers/mouse.h>
#include <drivers/framebuffer.h>
#include <drivers/rtc.h>
#include <drivers/usb.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>
#include <kernel/string.h>
#include <mm/heap.h>

#define HID_MAX_INSTANCES 16
#define HID_MAX_FIELDS 48
#define HID_MAX_LOCAL_USAGES 64
#define HID_PUSH_STACK_DEPTH 8

#define HID_REPEAT_DELAY_MS 450ULL
#define HID_REPEAT_RATE_MS 33ULL

#define HID_USAGE_PAGE_GENERIC_DESKTOP 0x01
#define HID_USAGE_PAGE_KEYBOARD 0x07
#define HID_USAGE_PAGE_LEDS 0x08
#define HID_USAGE_PAGE_BUTTON 0x09
#define HID_USAGE_PAGE_CONSUMER 0x0C

typedef enum {
    HID_FIELD_NONE = 0,
    HID_FIELD_KBD_VAR_BIT,   /* Variable 1-bit key / modifier / NKRO bitmap (Page 0x07) */
    HID_FIELD_KBD_ARRAY,     /* Array of Page 0x07 usages (e.g. 6KRO bytes) */
    HID_FIELD_CONS_BIT,      /* Variable 1-bit consumer/media key (Page 0x0C) */
    HID_FIELD_CONS_ARRAY,    /* Array consumer usage selector (Page 0x0C) */
    HID_FIELD_MOUSE_BTN,     /* Button bits (Page 0x09) */
    HID_FIELD_MOUSE_X,       /* Generic Desktop X (0x30) */
    HID_FIELD_MOUSE_Y,       /* Generic Desktop Y (0x31) */
    HID_FIELD_MOUSE_WHEEL,   /* Generic Desktop Wheel (0x38) */
} hid_field_kind_t;

typedef struct {
    hid_field_kind_t kind;
    uint8_t report_id;
    uint16_t bit_offset;
    uint16_t bit_size;
    uint16_t count;
    bool is_relative;
    int32_t logical_min;
    int32_t logical_max;
    uint16_t usage_min;
    uint16_t usage_count;
    uint16_t usages[HID_MAX_LOCAL_USAGES];
} hid_field_t;

typedef struct {
    bool used;
    bool active;
    usb_device_t *dev;
    uint8_t if_num;
    uint8_t subclass;
    uint8_t protocol;
    bool is_kbd;
    bool is_mouse;
    bool uses_report_protocol;
    bool uses_report_id;
    bool has_leds;
    uint8_t led_report_id;
    int evdev_idx;
    usb_intr_pipe_t *pipe;

    hid_field_t fields[HID_MAX_FIELDS];
    size_t field_count;

    uint8_t held_kbd_bits[32];     /* Page 0x07 usages 0..255 currently held by THIS keyboard */
    uint16_t held_cons_usages[8];  /* Active Consumer 0x0C usages held by THIS device */
    size_t held_cons_count;

    uint16_t repeat_usage;
    uint16_t repeat_linux;
    uint8_t repeat_set1;
    bool repeat_e0;
    uint64_t repeat_next_ms;

    uint8_t prev_mouse_buttons;
    int32_t tablet_x, tablet_y;
    bool tablet_positioned;
    bool led_pending;
} usb_hid_instance_t;

typedef struct {
    uint16_t usage_page;
    int32_t logical_min;
    int32_t logical_max;
    uint16_t report_size;
    uint16_t report_count;
    uint8_t report_id;
} hid_global_state_t;

static usb_hid_instance_t g_hid_instances[HID_MAX_INSTANCES];
static usb_hid_instance_t g_legacy_boot_inst;
static spinlock_t g_hid_lock = SPINLOCK_INIT;
static volatile uint8_t g_hid_target_leds = 0x01; /* NumLock ON default */
static volatile bool g_hid_leds_need_sync = false;

static uint64_t hid_now_ms(void) {
    return rtc_get_monotonic_ns() / 1000000ULL;
}

static bool hid_is_non_repeating_usage(uint16_t usage) {
    if (usage >= 0xE0 && usage <= 0xE7)
        return true; /* Ctrl/Shift/Alt/Meta */
    return (usage == 0x39 || usage == 0x47 || usage == 0x48 || usage == 0x53); /* Caps/Scroll/Pause/NumLock */
}

/* ==============================================================================
 * Usage Page 0x07 (Keyboard/Keypad) & 0x0C (Consumer) -> Linux Evdev + AT Set 1
 * ============================================================================== */
static bool hid_map_page07(uint16_t usage, uint16_t *out_linux, uint8_t *out_set1, bool *out_e0) {
    uint16_t lk = 0;
    uint8_t s1 = 0;
    bool e0 = false;

    if (usage >= 0x04 && usage <= 0x1D) {
        static const uint16_t az_lk[26] = {
            30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
            49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44
        };
        static const uint8_t az_s1[26] = {
            0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
            0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C
        };
        lk = az_lk[usage - 0x04];
        s1 = az_s1[usage - 0x04];
    } else if (usage >= 0x1E && usage <= 0x27) {
        uint8_t idx = (uint8_t)(usage - 0x1E);
        lk = (uint16_t)(2 + idx);
        s1 = (uint8_t)(0x02 + idx);
    } else {
        switch (usage) {
        case 0x28: lk = 28; s1 = 0x1C; break;          /* ENTER */
        case 0x29: lk = 1; s1 = 0x01; break;           /* ESC */
        case 0x2A: lk = 14; s1 = 0x0E; break;          /* BACKSPACE */
        case 0x2B: lk = 15; s1 = 0x0F; break;          /* TAB */
        case 0x2C: lk = 57; s1 = 0x39; break;          /* SPACE */
        case 0x2D: lk = 12; s1 = 0x0C; break;          /* MINUS */
        case 0x2E: lk = 13; s1 = 0x0D; break;          /* EQUAL */
        case 0x2F: lk = 26; s1 = 0x1A; break;          /* LEFTBRACE */
        case 0x30: lk = 27; s1 = 0x1B; break;          /* RIGHTBRACE */
        case 0x31:
        case 0x32: lk = 43; s1 = 0x2B; break;          /* BACKSLASH / NONUS_HASH */
        case 0x33: lk = 39; s1 = 0x27; break;          /* SEMICOLON */
        case 0x34: lk = 40; s1 = 0x28; break;          /* APOSTROPHE */
        case 0x35: lk = 41; s1 = 0x29; break;          /* GRAVE */
        case 0x36: lk = 51; s1 = 0x33; break;          /* COMMA */
        case 0x37: lk = 52; s1 = 0x34; break;          /* DOT */
        case 0x38: lk = 53; s1 = 0x35; break;          /* SLASH */
        case 0x39: lk = 58; s1 = 0x3A; break;          /* CAPSLOCK */
        case 0x3A: lk = 59; s1 = 0x3B; break;          /* F1 */
        case 0x3B: lk = 60; s1 = 0x3C; break;          /* F2 */
        case 0x3C: lk = 61; s1 = 0x3D; break;          /* F3 */
        case 0x3D: lk = 62; s1 = 0x3E; break;          /* F4 */
        case 0x3E: lk = 63; s1 = 0x3F; break;          /* F5 */
        case 0x3F: lk = 64; s1 = 0x40; break;          /* F6 */
        case 0x40: lk = 65; s1 = 0x41; break;          /* F7 */
        case 0x41: lk = 66; s1 = 0x42; break;          /* F8 */
        case 0x42: lk = 67; s1 = 0x43; break;          /* F9 */
        case 0x43: lk = 68; s1 = 0x44; break;          /* F10 */
        case 0x44: lk = 87; s1 = 0x57; break;          /* F11 */
        case 0x45: lk = 88; s1 = 0x58; break;          /* F12 */
        case 0x46: lk = 99; s1 = 0x37; e0 = true; break;  /* SYSRQ / PRINTSCR */
        case 0x47: lk = 70; s1 = 0x46; break;          /* SCROLLLOCK */
        case 0x48: lk = 119; s1 = 0; break;            /* PAUSE (handled specially) */
        case 0x49: lk = 110; s1 = 0x52; e0 = true; break; /* INSERT */
        case 0x4A: lk = 102; s1 = 0x47; e0 = true; break; /* HOME */
        case 0x4B: lk = 104; s1 = 0x49; e0 = true; break; /* PAGEUP */
        case 0x4C: lk = 111; s1 = 0x53; e0 = true; break; /* DELETE */
        case 0x4D: lk = 107; s1 = 0x4F; e0 = true; break; /* END */
        case 0x4E: lk = 109; s1 = 0x51; e0 = true; break; /* PAGEDOWN */
        case 0x4F: lk = 106; s1 = 0x4D; e0 = true; break; /* RIGHT */
        case 0x50: lk = 105; s1 = 0x4B; e0 = true; break; /* LEFT */
        case 0x51: lk = 108; s1 = 0x50; e0 = true; break; /* DOWN */
        case 0x52: lk = 103; s1 = 0x48; e0 = true; break; /* UP */
        case 0x53: lk = 69; s1 = 0x45; break;          /* NUMLOCK */
        case 0x54: lk = 98; s1 = 0x35; e0 = true; break;  /* KPSLASH */
        case 0x55: lk = 55; s1 = 0x37; break;          /* KPASTERISK */
        case 0x56: lk = 74; s1 = 0x4A; break;          /* KPMINUS */
        case 0x57: lk = 78; s1 = 0x4E; break;          /* KPPLUS */
        case 0x58: lk = 96; s1 = 0x1C; e0 = true; break;  /* KPENTER */
        case 0x59: lk = 79; s1 = 0x4F; break;          /* KP1 */
        case 0x5A: lk = 80; s1 = 0x50; break;          /* KP2 */
        case 0x5B: lk = 81; s1 = 0x51; break;          /* KP3 */
        case 0x5C: lk = 75; s1 = 0x4B; break;          /* KP4 */
        case 0x5D: lk = 76; s1 = 0x4C; break;          /* KP5 */
        case 0x5E: lk = 77; s1 = 0x4D; break;          /* KP6 */
        case 0x5F: lk = 71; s1 = 0x47; break;          /* KP7 */
        case 0x60: lk = 72; s1 = 0x48; break;          /* KP8 */
        case 0x61: lk = 73; s1 = 0x49; break;          /* KP9 */
        case 0x62: lk = 82; s1 = 0x52; break;          /* KP0 */
        case 0x63: lk = 83; s1 = 0x53; break;          /* KPDOT */
        case 0x64: lk = 86; s1 = 0x56; break;          /* 102ND (ISO backslash) */
        case 0x65: lk = 127; s1 = 0x5D; e0 = true; break; /* COMPOSE / MENU */
        case 0x66: lk = 116; s1 = 0x5E; e0 = true; break; /* POWER */
        case 0x67: lk = 117; s1 = 0x59; break;         /* KPEQUAL */
        case 0x7F: lk = 113; s1 = 0x20; e0 = true; break; /* MUTE */
        case 0x80: lk = 115; s1 = 0x30; e0 = true; break; /* VOLUMEUP */
        case 0x81: lk = 114; s1 = 0x2E; e0 = true; break; /* VOLUMEDOWN */
        case 0xE0: lk = 29; s1 = 0x1D; break;          /* LEFTCTRL */
        case 0xE1: lk = 42; s1 = 0x2A; break;          /* LEFTSHIFT */
        case 0xE2: lk = 56; s1 = 0x38; break;          /* LEFTALT */
        case 0xE3: lk = 125; s1 = 0x5B; e0 = true; break; /* LEFTMETA */
        case 0xE4: lk = 97; s1 = 0x1D; e0 = true; break;  /* RIGHTCTRL */
        case 0xE5: lk = 54; s1 = 0x36; break;          /* RIGHTSHIFT */
        case 0xE6: lk = 100; s1 = 0x38; e0 = true; break; /* RIGHTALT */
        case 0xE7: lk = 126; s1 = 0x5C; e0 = true; break; /* RIGHTMETA */
        default:
            if (usage >= 0x68 && usage <= 0x73) {
                lk = (uint16_t)(183 + (usage - 0x68)); /* F13..F24 */
            }
            break;
        }
    }

    if (lk == 0)
        return false;
    *out_linux = lk;
    *out_set1 = s1;
    *out_e0 = e0;
    return true;
}

static bool hid_map_consumer(uint16_t usage, uint16_t *out_linux, uint8_t *out_set1, bool *out_e0) {
    *out_set1 = 0;
    *out_e0 = false;
    switch (usage) {
    case 0x006F: *out_linux = 225; return true; /* KEY_BRIGHTNESSUP */
    case 0x0070: *out_linux = 224; return true; /* KEY_BRIGHTNESSDOWN */
    case 0x00B5: *out_linux = 163; *out_set1 = 0x19; *out_e0 = true; return true; /* KEY_NEXTSONG */
    case 0x00B6: *out_linux = 165; *out_set1 = 0x10; *out_e0 = true; return true; /* KEY_PREVIOUSSONG */
    case 0x00B7: *out_linux = 166; *out_set1 = 0x24; *out_e0 = true; return true; /* KEY_STOPCD */
    case 0x00CD: *out_linux = 164; *out_set1 = 0x22; *out_e0 = true; return true; /* KEY_PLAYPAUSE */
    case 0x00E2: *out_linux = 113; *out_set1 = 0x20; *out_e0 = true; return true; /* KEY_MUTE */
    case 0x00E9: *out_linux = 115; *out_set1 = 0x30; *out_e0 = true; return true; /* KEY_VOLUMEUP */
    case 0x00EA: *out_linux = 114; *out_set1 = 0x2E; *out_e0 = true; return true; /* KEY_VOLUMEDOWN */
    case 0x0192: *out_linux = 140; *out_set1 = 0x21; *out_e0 = true; return true; /* KEY_CALC */
    case 0x0221: *out_linux = 217; *out_set1 = 0x65; *out_e0 = true; return true; /* KEY_SEARCH */
    case 0x0223: *out_linux = 172; *out_set1 = 0x32; *out_e0 = true; return true; /* KEY_HOMEPAGE */
    case 0x0224: *out_linux = 158; *out_set1 = 0x6A; *out_e0 = true; return true; /* KEY_BACK */
    case 0x0225: *out_linux = 159; *out_set1 = 0x69; *out_e0 = true; return true; /* KEY_FORWARD */
    default: return false;
    }
}

/* ==============================================================================
 * HID Report Descriptor Parser (supports Report IDs, NKRO, Consumer, Mouse, LEDs)
 * ============================================================================== */
static uint32_t hid_item_udata(const uint8_t *p, uint8_t size) {
    uint32_t v = 0;
    for (uint8_t i = 0; i < size && i < 4; i++)
        v |= ((uint32_t)p[i] << (i * 8U));
    return v;
}

static int32_t hid_item_sdata(const uint8_t *p, uint8_t size) {
    uint32_t v = hid_item_udata(p, size);
    if (size == 1 && (v & 0x80U))
        v |= 0xFFFFFF00U;
    else if (size == 2 && (v & 0x8000U))
        v |= 0xFFFF0000U;
    return (int32_t)v;
}

static void hid_build_boot_kbd_fields(usb_hid_instance_t *inst) {
    inst->field_count = 0;
    inst->is_kbd = true;
    inst->has_leds = true;
    inst->led_report_id = 0;
    inst->uses_report_id = false;

    hid_field_t *mods = &inst->fields[inst->field_count++];
    memset(mods, 0, sizeof(*mods));
    mods->kind = HID_FIELD_KBD_VAR_BIT;
    mods->bit_offset = 0;
    mods->bit_size = 1;
    mods->count = 8;
    mods->usage_min = 0xE0;

    hid_field_t *arr = &inst->fields[inst->field_count++];
    memset(arr, 0, sizeof(*arr));
    arr->kind = HID_FIELD_KBD_ARRAY;
    arr->bit_offset = 16;
    arr->bit_size = 8;
    arr->count = 6;
    arr->usage_min = 0x00;
    arr->logical_max = 0xFF;
}

static void hid_build_boot_mouse_fields(usb_hid_instance_t *inst) {
    inst->field_count = 0;
    inst->is_mouse = true;
    inst->uses_report_id = false;

    hid_field_t *btns = &inst->fields[inst->field_count++];
    memset(btns, 0, sizeof(*btns));
    btns->kind = HID_FIELD_MOUSE_BTN;
    btns->bit_offset = 0;
    btns->bit_size = 1;
    btns->count = 5;
    btns->usage_min = 1;

    hid_field_t *fx = &inst->fields[inst->field_count++];
    memset(fx, 0, sizeof(*fx));
    fx->kind = HID_FIELD_MOUSE_X;
    fx->bit_offset = 8;
    fx->bit_size = 8;
    fx->count = 1;
    fx->is_relative = true;
    fx->logical_min = -127;
    fx->logical_max = 127;

    hid_field_t *fy = &inst->fields[inst->field_count++];
    memset(fy, 0, sizeof(*fy));
    fy->kind = HID_FIELD_MOUSE_Y;
    fy->bit_offset = 16;
    fy->bit_size = 8;
    fy->count = 1;
    fy->is_relative = true;
    fy->logical_min = -127;
    fy->logical_max = 127;

    hid_field_t *fw = &inst->fields[inst->field_count++];
    memset(fw, 0, sizeof(*fw));
    fw->kind = HID_FIELD_MOUSE_WHEEL;
    fw->bit_offset = 24;
    fw->bit_size = 8;
    fw->count = 1;
    fw->is_relative = true;
    fw->logical_min = -127;
    fw->logical_max = 127;
}

static bool hid_parse_report_desc(usb_hid_instance_t *inst, const uint8_t *desc, size_t len) {
    hid_global_state_t global;
    memset(&global, 0, sizeof(global));
    hid_global_state_t g_stack[HID_PUSH_STACK_DEPTH];
    size_t g_sp = 0;

    uint16_t local_usages[HID_MAX_LOCAL_USAGES];
    uint16_t local_count = 0;
    uint16_t usage_min = 0;
    bool has_usage_min = false;
    unsigned depth = 0, pointer_depth = 0;

    uint16_t rid_bit_off[256];
    memset(rid_bit_off, 0, sizeof(rid_bit_off));

    inst->field_count = 0;
    inst->is_kbd = false;
    inst->is_mouse = false;
    inst->has_leds = false;
    inst->led_report_id = 0;
    inst->uses_report_id = false;

    size_t pos = 0;
    while (pos < len) {
        uint8_t b0 = desc[pos++];
        if (b0 == 0xFE) { /* Long item */
            if (pos + 2 > len)
                break;
            uint8_t dsz = desc[pos];
            pos += 2 + dsz;
            continue;
        }
        uint8_t bSize = b0 & 0x03U;
        if (bSize == 3U)
            bSize = 4U;
        uint8_t bType = (b0 >> 2) & 0x03U;
        uint8_t bTag = (b0 >> 4) & 0x0FU;
        if (pos + bSize > len)
            break;
        const uint8_t *pdata = desc + pos;
        pos += bSize;

        if (bType == 1) { /* Global */
            switch (bTag) {
            case 0: global.usage_page = (uint16_t)hid_item_udata(pdata, bSize); break;
            case 1: global.logical_min = hid_item_sdata(pdata, bSize); break;
            case 2: global.logical_max = global.logical_min < 0 ? hid_item_sdata(pdata, bSize) :
                                         (int32_t)hid_item_udata(pdata, bSize); break;
            case 7: global.report_size = (uint16_t)hid_item_udata(pdata, bSize); break;
            case 8:
                global.report_id = (uint8_t)hid_item_udata(pdata, bSize);
                if (global.report_id != 0)
                    inst->uses_report_id = true;
                break;
            case 9: global.report_count = (uint16_t)hid_item_udata(pdata, bSize); break;
            case 10:
                if (g_sp < HID_PUSH_STACK_DEPTH)
                    g_stack[g_sp++] = global;
                break;
            case 11:
                if (g_sp > 0)
                    global = g_stack[--g_sp];
                break;
            default: break;
            }
        } else if (bType == 2) { /* Local */
            switch (bTag) {
            case 0:
                if (local_count < HID_MAX_LOCAL_USAGES)
                    local_usages[local_count++] = (uint16_t)(hid_item_udata(pdata, bSize) & 0xFFFFU);
                break;
            case 1:
                usage_min = (uint16_t)(hid_item_udata(pdata, bSize) & 0xFFFFU);
                has_usage_min = true;
                break;
            default:
                break;
            }
        } else if (bType == 0) { /* Main */
            uint32_t mflags = hid_item_udata(pdata, bSize);
            if (bTag == 10 /* COLLECTION */) {
                ++depth;
                if (!pointer_depth && global.usage_page == HID_USAGE_PAGE_GENERIC_DESKTOP && local_count &&
                    (local_usages[0] == 1 || local_usages[0] == 2)) pointer_depth = depth;
            } else if (bTag == 12 && depth) {
                if (pointer_depth == depth) pointer_depth = 0;
                --depth;
            } else if (bTag == 8 /* INPUT */) {
                uint32_t total_bits = (uint32_t)global.report_size * (uint32_t)global.report_count;
                uint16_t cur_bit = rid_bit_off[global.report_id];
                bool is_const = (mflags & 0x01U) != 0;
                bool is_var = (mflags & 0x02U) != 0;
                bool is_rel = (mflags & 0x04U) != 0;

                if (!is_const && total_bits > 0) {
                    if (global.usage_page == HID_USAGE_PAGE_KEYBOARD) {
                        inst->is_kbd = true;
                        if (is_var && global.report_size == 1 && inst->field_count < HID_MAX_FIELDS) {
                            hid_field_t *f = &inst->fields[inst->field_count++];
                            memset(f, 0, sizeof(*f));
                            f->kind = HID_FIELD_KBD_VAR_BIT;
                            f->report_id = global.report_id;
                            f->bit_offset = cur_bit;
                            f->bit_size = 1;
                            f->count = global.report_count;
                            f->usage_min = has_usage_min ? usage_min : 0;
                            f->usage_count = local_count;
                            if (local_count)
                                memcpy(f->usages, local_usages, local_count * sizeof(uint16_t));
                        } else if (!is_var && global.report_size >= 8 && inst->field_count < HID_MAX_FIELDS) {
                            hid_field_t *f = &inst->fields[inst->field_count++];
                            memset(f, 0, sizeof(*f));
                            f->kind = HID_FIELD_KBD_ARRAY;
                            f->report_id = global.report_id;
                            f->bit_offset = cur_bit;
                            f->bit_size = global.report_size;
                            f->count = global.report_count;
                            f->usage_min = has_usage_min ? usage_min : 0;
                            f->logical_max = global.logical_max;
                        }
                    } else if (global.usage_page == HID_USAGE_PAGE_CONSUMER) {
                        inst->is_kbd = true;
                        if (is_var && global.report_size == 1 && inst->field_count < HID_MAX_FIELDS) {
                            hid_field_t *f = &inst->fields[inst->field_count++];
                            memset(f, 0, sizeof(*f));
                            f->kind = HID_FIELD_CONS_BIT;
                            f->report_id = global.report_id;
                            f->bit_offset = cur_bit;
                            f->bit_size = 1;
                            f->count = global.report_count;
                            f->usage_min = has_usage_min ? usage_min : 0;
                            f->usage_count = local_count;
                            if (local_count)
                                memcpy(f->usages, local_usages, local_count * sizeof(uint16_t));
                        } else if (!is_var && global.report_size >= 8 && inst->field_count < HID_MAX_FIELDS) {
                            hid_field_t *f = &inst->fields[inst->field_count++];
                            memset(f, 0, sizeof(*f));
                            f->kind = HID_FIELD_CONS_ARRAY;
                            f->report_id = global.report_id;
                            f->bit_offset = cur_bit;
                            f->bit_size = global.report_size;
                            f->count = global.report_count;
                        }
                    } else if (global.usage_page == HID_USAGE_PAGE_BUTTON && is_var && global.report_size == 1 &&
                               inst->field_count < HID_MAX_FIELDS) {
                        inst->is_mouse = true;
                        hid_field_t *f = &inst->fields[inst->field_count++];
                        memset(f, 0, sizeof(*f));
                        f->kind = HID_FIELD_MOUSE_BTN;
                        f->report_id = global.report_id;
                        f->bit_offset = cur_bit;
                        f->bit_size = 1;
                        f->count = global.report_count;
                    } else if (global.usage_page == HID_USAGE_PAGE_GENERIC_DESKTOP && is_var &&
                               (is_rel || (pointer_depth && global.report_size <= 32 &&
                                           global.logical_min < global.logical_max))) {
                        for (uint16_t c = 0; c < global.report_count && inst->field_count < HID_MAX_FIELDS; c++) {
                            uint16_t u = (c < local_count) ? local_usages[c] : (has_usage_min ? (uint16_t)(usage_min + c) : 0);
                            hid_field_kind_t k = HID_FIELD_NONE;
                            if (u == 0x30)
                                k = HID_FIELD_MOUSE_X;
                            else if (u == 0x31)
                                k = HID_FIELD_MOUSE_Y;
                            else if (u == 0x38 && is_rel)
                                k = HID_FIELD_MOUSE_WHEEL;
                            if (k != HID_FIELD_NONE) {
                                inst->is_mouse = true;
                                hid_field_t *f = &inst->fields[inst->field_count++];
                                memset(f, 0, sizeof(*f));
                                f->kind = k;
                                f->report_id = global.report_id;
                                f->bit_offset = (uint16_t)(cur_bit + c * global.report_size);
                                f->bit_size = global.report_size;
                                f->count = 1;
                                f->is_relative = is_rel;
                                f->logical_min = global.logical_min;
                                f->logical_max = global.logical_max;
                            }
                        }
                    }
                }
                rid_bit_off[global.report_id] = (uint16_t)(cur_bit + total_bits);
            } else if (bTag == 9 /* OUTPUT */) {
                if (!(mflags & 0x01U) && global.usage_page == HID_USAGE_PAGE_LEDS && global.report_count > 0) {
                    inst->has_leds = true;
                    inst->led_report_id = global.report_id;
                }
            }
            local_count = 0;
            usage_min = 0;
            has_usage_min = false;
        }
    }

    return inst->field_count > 0;
}

/* ==============================================================================
 * Bitfield Extraction & Unified Key Dispatch
 * ============================================================================== */
static uint32_t hid_extract_bits_u(const uint8_t *buf, size_t byte_len, uint16_t bit_off, uint16_t bit_size) {
    if (!buf || bit_size == 0 || bit_size > 32)
        return 0;
    if (((size_t)bit_off + bit_size) > byte_len * 8U)
        return 0;

    uint32_t val = 0;
    for (uint16_t i = 0; i < bit_size; i++) {
        uint16_t bpos = (uint16_t)(bit_off + i);
        uint8_t bit = (buf[bpos >> 3] >> (bpos & 7U)) & 1U;
        val |= ((uint32_t)bit << i);
    }
    return val;
}

static int32_t hid_extract_bits_s(const uint8_t *buf, size_t byte_len, uint16_t bit_off, uint16_t bit_size) {
    uint32_t u = hid_extract_bits_u(buf, byte_len, bit_off, bit_size);
    if (bit_size > 0 && bit_size < 32 && (u & (1U << (bit_size - 1U)))) {
        u |= ~((1U << bit_size) - 1U);
    }
    return (int32_t)u;
}

static void hid_emit_key_event(usb_hid_instance_t *inst, uint16_t linux_key, bool pressed, bool is_repeat,
                               uint8_t set1, bool e0, uint16_t usage, bool is_pause) {
    if (is_pause) {
        if (pressed && !is_repeat) {
            keyboard_report_pause_key();
            if (inst->evdev_idx >= 0) {
                evdev_push_usb_key(inst->evdev_idx, 119, 1);
                evdev_push_usb_key(inst->evdev_idx, 119, 0);
            }
        }
        return;
    }
    keyboard_report_unified_key(linux_key, pressed, is_repeat, set1, e0);
    if (inst->evdev_idx >= 0) {
        evdev_push_usb_key(inst->evdev_idx, linux_key, pressed ? (is_repeat ? 2 : 1) : 0);
    }
    (void)usage;
}

static void hid_process_report(usb_hid_instance_t *inst, const uint8_t *data, size_t len) {
    if (!inst || !data || len == 0)
        return;

    uint8_t rid = 0;
    const uint8_t *payload = data;
    size_t plen = len;
    if (inst->uses_report_id) {
        rid = data[0];
        payload = data + 1;
        plen = len - 1;
    }

    uint8_t new_held[32];
    bool has_kbd_field = false;
    bool rollover_err = false;
    memcpy(new_held, inst->held_kbd_bits, sizeof(new_held));

    uint16_t new_cons[8];
    size_t new_cons_cnt = 0;
    bool has_cons_field = false;

    bool has_mouse = false;
    int32_t mdx = 0, mdy = 0, mdz = 0;
    int32_t tablet[2] = {0};
    unsigned axes = 0;
    uint8_t mbtn = inst->prev_mouse_buttons;

    /* Scan rollover errors on Keyboard Arrays FIRST before clearing any bits */
    for (size_t i = 0; i < inst->field_count; i++) {
        const hid_field_t *f = &inst->fields[i];
        if (f->report_id != rid)
            continue;
        if (f->kind == HID_FIELD_KBD_ARRAY) {
            has_kbd_field = true;
            for (uint16_t c = 0; c < f->count; c++) {
                uint32_t u = hid_extract_bits_u(payload, plen, (uint16_t)(f->bit_offset + c * f->bit_size), f->bit_size);
                if (u >= 0x01 && u <= 0x03) {
                    rollover_err = true;
                    break;
                }
            }
        }
    }

    if (has_kbd_field && !rollover_err) {
        memset(new_held, 0, sizeof(new_held));
    }

    for (size_t i = 0; i < inst->field_count; i++) {
        const hid_field_t *f = &inst->fields[i];
        if (f->report_id != rid)
            continue;

        if (f->kind == HID_FIELD_KBD_VAR_BIT) {
            has_kbd_field = true;
            if (!rollover_err) {
                for (uint16_t c = 0; c < f->count; c++) {
                    uint16_t u = (c < f->usage_count) ? f->usages[c] : (uint16_t)(f->usage_min + c);
                    if (u >= 256)
                        continue;
                    if (hid_extract_bits_u(payload, plen, (uint16_t)(f->bit_offset + c), 1)) {
                        new_held[u >> 3] |= (uint8_t)(1U << (u & 7U));
                    }
                }
            }
        } else if (f->kind == HID_FIELD_KBD_ARRAY && !rollover_err) {
            for (uint16_t c = 0; c < f->count; c++) {
                uint32_t u = hid_extract_bits_u(payload, plen, (uint16_t)(f->bit_offset + c * f->bit_size), f->bit_size);
                if (u >= 0x04 && u < 256) {
                    new_held[u >> 3] |= (uint8_t)(1U << (u & 7U));
                }
            }
        } else if (f->kind == HID_FIELD_CONS_BIT) {
            has_cons_field = true;
            for (uint16_t c = 0; c < f->count; c++) {
                uint16_t u = (c < f->usage_count) ? f->usages[c] : (uint16_t)(f->usage_min + c);
                if (u && hid_extract_bits_u(payload, plen, (uint16_t)(f->bit_offset + c), 1)) {
                    if (new_cons_cnt < 8)
                        new_cons[new_cons_cnt++] = u;
                }
            }
        } else if (f->kind == HID_FIELD_CONS_ARRAY) {
            has_cons_field = true;
            for (uint16_t c = 0; c < f->count; c++) {
                uint16_t u = (uint16_t)hid_extract_bits_u(payload, plen, (uint16_t)(f->bit_offset + c * f->bit_size), f->bit_size);
                if (u && new_cons_cnt < 8)
                    new_cons[new_cons_cnt++] = u;
            }
        } else if (f->kind == HID_FIELD_MOUSE_BTN) {
            has_mouse = true;
            mbtn = 0;
            uint16_t max_b = (f->count > 5) ? 5 : f->count;
            for (uint16_t b = 0; b < max_b; b++) {
                if (hid_extract_bits_u(payload, plen, (uint16_t)(f->bit_offset + b), 1))
                    mbtn |= (uint8_t)(1U << b);
            }
        } else if (!f->is_relative && (f->kind == HID_FIELD_MOUSE_X || f->kind == HID_FIELD_MOUSE_Y)) {
            if ((size_t)f->bit_offset + f->bit_size > plen * 8U) return;
            unsigned axis = f->kind == HID_FIELD_MOUSE_Y;
            int64_t value = f->logical_min < 0 ? (int64_t)hid_extract_bits_s(payload, plen, f->bit_offset, f->bit_size)
                                               : (int64_t)hid_extract_bits_u(payload, plen, f->bit_offset, f->bit_size);
            if (value < f->logical_min) value = f->logical_min;
            if (value > f->logical_max) value = f->logical_max;
            size_t extent = axis ? fb_get_height() : fb_get_width();
            if (!extent) extent = axis ? 768 : 1024;
            tablet[axis] = (value - f->logical_min) * (extent - 1) / ((int64_t)f->logical_max - f->logical_min);
            axes |= 1U << axis;
        } else if (f->kind == HID_FIELD_MOUSE_X) {
            has_mouse = true;
            mdx += hid_extract_bits_s(payload, plen, f->bit_offset, f->bit_size);
        } else if (f->kind == HID_FIELD_MOUSE_Y) {
            has_mouse = true;
            mdy += hid_extract_bits_s(payload, plen, f->bit_offset, f->bit_size);
        } else if (f->kind == HID_FIELD_MOUSE_WHEEL) {
            has_mouse = true;
            mdz += hid_extract_bits_s(payload, plen, f->bit_offset, f->bit_size);
        }
    }

    if (has_kbd_field && !rollover_err) {
        uint16_t newest_usage = 0;
        uint16_t newest_lk = 0;
        uint8_t newest_s1 = 0;
        bool newest_e0 = false;
        uint64_t now = hid_now_ms();

        /* 1. Release transitions */
        for (int b = 0; b < 32; b++) {
            uint8_t released = (uint8_t)(inst->held_kbd_bits[b] & ~new_held[b]);
            if (!released)
                continue;
            for (int bit = 0; bit < 8; bit++) {
                if (!(released & (1U << bit)))
                    continue;
                uint16_t usage = (uint16_t)(b * 8 + bit);
                if (usage == inst->repeat_usage)
                    inst->repeat_usage = 0;
                uint16_t lk = 0;
                uint8_t s1 = 0;
                bool e0 = false;
                if (hid_map_page07(usage, &lk, &s1, &e0)) {
                    hid_emit_key_event(inst, lk, false, false, s1, e0, usage, usage == 0x48);
                }
            }
        }

        /* 2. Press transitions (newest repeating key arms software typematic timer) */
        for (int b = 0; b < 32; b++) {
            uint8_t pressed = (uint8_t)(new_held[b] & ~inst->held_kbd_bits[b]);
            if (!pressed)
                continue;
            for (int bit = 0; bit < 8; bit++) {
                if (!(pressed & (1U << bit)))
                    continue;
                uint16_t usage = (uint16_t)(b * 8 + bit);
                uint16_t lk = 0;
                uint8_t s1 = 0;
                bool e0 = false;
                if (hid_map_page07(usage, &lk, &s1, &e0)) {
                    hid_emit_key_event(inst, lk, true, false, s1, e0, usage, usage == 0x48);
                    if (!hid_is_non_repeating_usage(usage)) {
                        newest_usage = usage;
                        newest_lk = lk;
                        newest_s1 = s1;
                        newest_e0 = e0;
                    }
                }
            }
        }

        memcpy(inst->held_kbd_bits, new_held, sizeof(new_held));
        if (newest_usage != 0) {
            inst->repeat_usage = newest_usage;
            inst->repeat_linux = newest_lk;
            inst->repeat_set1 = newest_s1;
            inst->repeat_e0 = newest_e0;
            inst->repeat_next_ms = now + HID_REPEAT_DELAY_MS;
        } else if (inst->repeat_usage != 0 &&
                   !(inst->held_kbd_bits[inst->repeat_usage >> 3] & (1U << (inst->repeat_usage & 7U)))) {
            inst->repeat_usage = 0;
        }
    }

    if (has_cons_field) {
        /* Release old Consumer keys */
        for (size_t i = 0; i < inst->held_cons_count; i++) {
            uint16_t old_u = inst->held_cons_usages[i];
            bool found = false;
            for (size_t j = 0; j < new_cons_cnt; j++) {
                if (new_cons[j] == old_u) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                uint16_t lk = 0;
                uint8_t s1 = 0;
                bool e0 = false;
                if (hid_map_consumer(old_u, &lk, &s1, &e0))
                    hid_emit_key_event(inst, lk, false, false, s1, e0, old_u, false);
            }
        }
        /* Press new Consumer keys */
        for (size_t j = 0; j < new_cons_cnt; j++) {
            uint16_t new_u = new_cons[j];
            bool found = false;
            for (size_t i = 0; i < inst->held_cons_count; i++) {
                if (inst->held_cons_usages[i] == new_u) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                uint16_t lk = 0;
                uint8_t s1 = 0;
                bool e0 = false;
                if (hid_map_consumer(new_u, &lk, &s1, &e0))
                    hid_emit_key_event(inst, lk, true, false, s1, e0, new_u, false);
            }
        }
        memcpy(inst->held_cons_usages, new_cons, new_cons_cnt * sizeof(uint16_t));
        inst->held_cons_count = new_cons_cnt;
    }

    /* UTM/QEMU usb-tablet reports positions. The evdev and PS/2 bridges
     * consume deltas, while /dev/mouse can also expose the original point. */
    if (axes == 3) {
        has_mouse = true;
        mdx += tablet[0] - (inst->tablet_positioned ? inst->tablet_x : (int32_t)fb_get_width() / 2);
        mdy += tablet[1] - (inst->tablet_positioned ? inst->tablet_y : (int32_t)fb_get_height() / 2);
        inst->tablet_x = tablet[0];
        inst->tablet_y = tablet[1];
        inst->tablet_positioned = true;
    }
    if (has_mouse) {
        if (mdx != 0 || mdy != 0 || mdz != 0 || mbtn != inst->prev_mouse_buttons) {
            inst->prev_mouse_buttons = mbtn;
            mouse_event_t ev;
            ev.buttons = mbtn;
            ev.dx = mdx;
            ev.dy = mdy;
            ev.dz = (int8_t)((mdz > 127) ? 127 : ((mdz < -128) ? -128 : mdz));
            ev.abs_x = tablet[0];
            ev.abs_y = tablet[1];
            ev.is_absolute = axes == 3;
            mouse_push_event(&ev);
        }
    }
}

/* ==============================================================================
 * USB Interrupt Callback, Periodic Tick & Deferred Multi-Keyboard LED Sync
 * ============================================================================== */
static void usb_hid_intr_cb(usb_intr_pipe_t *pipe, const uint8_t *data, size_t len) {
    usb_hid_instance_t *inst = pipe ? (usb_hid_instance_t *)pipe->user_data : NULL;
    if (!inst || !inst->active)
        return;
    hid_process_report(inst, data, len);
}

void hid_process_keyboard_report(const uint8_t report[8]) {
    if (!report)
        return;
    if (!g_legacy_boot_inst.used) {
        memset(&g_legacy_boot_inst, 0, sizeof(g_legacy_boot_inst));
        g_legacy_boot_inst.used = true;
        g_legacy_boot_inst.active = true;
        g_legacy_boot_inst.evdev_idx = -1;
        hid_build_boot_kbd_fields(&g_legacy_boot_inst);
    }
    hid_process_report(&g_legacy_boot_inst, report, 8);
}

void usb_hid_tick(void) {
    uint64_t now = hid_now_ms();
    for (size_t i = 0; i < HID_MAX_INSTANCES; i++) {
        usb_hid_instance_t *inst = &g_hid_instances[i];
        if (!inst->used || !inst->active || inst->repeat_usage == 0)
            continue;
        if (now >= inst->repeat_next_ms) {
            inst->repeat_next_ms = now + HID_REPEAT_RATE_MS;
            hid_emit_key_event(inst, inst->repeat_linux, true, true, inst->repeat_set1, inst->repeat_e0,
                               inst->repeat_usage, false);
        }
    }
}

void usb_hid_notify_leds(uint8_t led_mask) {
    g_hid_target_leds = led_mask & 0x07U;
    g_hid_leds_need_sync = true;
    for (size_t i = 0; i < HID_MAX_INSTANCES; i++) {
        if (g_hid_instances[i].used && g_hid_instances[i].active && g_hid_instances[i].has_leds) {
            g_hid_instances[i].led_pending = true;
        }
    }
    usb_wake_worker();
}

void usb_hid_worker_sync(void) {
    if (!g_hid_leds_need_sync)
        return;
    g_hid_leds_need_sync = false;
    uint8_t leds = g_hid_target_leds;

    for (size_t i = 0; i < HID_MAX_INSTANCES; i++) {
        usb_hid_instance_t *inst = &g_hid_instances[i];
        if (!inst->used || !inst->active || !inst->has_leds || !inst->dev || !inst->dev->attached)
            continue;
        if (!inst->led_pending)
            continue;
        inst->led_pending = false;

        if (inst->led_report_id != 0) {
            uint8_t pkt[2] = {inst->led_report_id, leds};
            usb_control_transfer(inst->dev, USB_DIR_OUT | USB_REQ_TYPE_CLASS | USB_RECIP_INTERFACE,
                                 USB_HID_REQ_SET_REPORT, (uint16_t)(0x0200U | inst->led_report_id),
                                 inst->if_num, pkt, sizeof(pkt));
        } else {
            uint8_t pkt[1] = {leds};
            usb_control_transfer(inst->dev, USB_DIR_OUT | USB_REQ_TYPE_CLASS | USB_RECIP_INTERFACE,
                                 USB_HID_REQ_SET_REPORT, 0x0200U, inst->if_num, pkt, sizeof(pkt));
        }
    }
}

/* ==============================================================================
 * USB HID Probe & Clean Hot-Unplug Detach
 * ============================================================================== */
bool usb_hid_probe_interface(usb_device_t *dev, const usb_if_desc_t *if_desc,
                             const uint8_t *cfg_buf, size_t cfg_len) {
    if (!dev || !if_desc || !cfg_buf)
        return false;

    const usb_hid_desc_t *hid_desc = NULL;
    const usb_ep_desc_t *intr_ep = NULL;
    const usb_ss_ep_comp_desc_t *ss_comp = NULL;

    size_t pos = if_desc->bLength;
    while (pos + 2 <= cfg_len) {
        uint8_t dlen = cfg_buf[pos];
        uint8_t dtype = cfg_buf[pos + 1];
        if (dlen < 2 || pos + dlen > cfg_len)
            break;
        if (dtype == USB_DESC_INTERFACE)
            break; /* Next interface starts here */
        if (dtype == USB_DESC_HID && dlen >= sizeof(usb_hid_desc_t) && !hid_desc) {
            hid_desc = (const usb_hid_desc_t *)(cfg_buf + pos);
        } else if (dtype == USB_DESC_ENDPOINT && dlen >= sizeof(usb_ep_desc_t)) {
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *)(cfg_buf + pos);
            if ((ep->bmAttributes & 0x03U) == 3U && (ep->bEndpointAddress & USB_DIR_IN) && !intr_ep) {
                intr_ep = ep;
            }
        } else if (dtype == USB_DESC_SS_EP_COMP && dlen >= sizeof(usb_ss_ep_comp_desc_t) && intr_ep && !ss_comp) {
            ss_comp = (const usb_ss_ep_comp_desc_t *)(cfg_buf + pos);
        }
        pos += dlen;
    }

    if (!intr_ep)
        return false;

    usb_hid_instance_t *inst = NULL;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_hid_lock, &flags);
    for (size_t i = 0; i < HID_MAX_INSTANCES; i++) {
        if (!g_hid_instances[i].used) {
            inst = &g_hid_instances[i];
            memset(inst, 0, sizeof(*inst));
            inst->used = true;
            inst->evdev_idx = -1;
            break;
        }
    }
    spinlock_release_irqrestore(&g_hid_lock, flags);
    if (!inst)
        return false;

    inst->dev = dev;
    inst->if_num = if_desc->bInterfaceNumber;
    inst->subclass = if_desc->bInterfaceSubClass;
    inst->protocol = if_desc->bInterfaceProtocol;

    /* 1. Try Report Protocol by parsing HID Report Descriptor (supports NKRO + Media keys + Mice) */
    bool parsed_report = false;
    if (hid_desc && hid_desc->bReportDescriptorType == USB_DESC_REPORT && hid_desc->wDescriptorLength > 0 &&
        hid_desc->wDescriptorLength <= 2048) {
        uint8_t *rdesc = (uint8_t *)kmalloc(hid_desc->wDescriptorLength);
        if (rdesc) {
            memset(rdesc, 0, hid_desc->wDescriptorLength);
            if (usb_get_descriptor(dev, USB_DESC_REPORT, 0, inst->if_num, rdesc, hid_desc->wDescriptorLength) == 0) {
                parsed_report = hid_parse_report_desc(inst, rdesc, hid_desc->wDescriptorLength);
            }
            kfree(rdesc);
        }
    }

    /* 2. Prefer Report Protocol when valid; otherwise Boot Protocol fallback */
    if (parsed_report) {
        inst->uses_report_protocol = true;
        if (inst->subclass == USB_HID_SUBCLASS_BOOT) {
            usb_control_transfer(dev, USB_DIR_OUT | USB_REQ_TYPE_CLASS | USB_RECIP_INTERFACE,
                                 USB_HID_REQ_SET_PROTOCOL, 1, inst->if_num, NULL, 0);
        }
    } else if (inst->subclass == USB_HID_SUBCLASS_BOOT && inst->protocol == USB_HID_PROTO_KEYBOARD) {
        usb_control_transfer(dev, USB_DIR_OUT | USB_REQ_TYPE_CLASS | USB_RECIP_INTERFACE,
                             USB_HID_REQ_SET_PROTOCOL, 0, inst->if_num, NULL, 0);
        hid_build_boot_kbd_fields(inst);
    } else if (inst->subclass == USB_HID_SUBCLASS_BOOT && inst->protocol == USB_HID_PROTO_MOUSE) {
        usb_control_transfer(dev, USB_DIR_OUT | USB_REQ_TYPE_CLASS | USB_RECIP_INTERFACE,
                             USB_HID_REQ_SET_PROTOCOL, 0, inst->if_num, NULL, 0);
        hid_build_boot_mouse_fields(inst);
    } else {
        inst->used = false;
        return false;
    }

    if (inst->is_kbd) {
        usb_control_transfer(dev, USB_DIR_OUT | USB_REQ_TYPE_CLASS | USB_RECIP_INTERFACE,
                             USB_HID_REQ_SET_IDLE, 0, inst->if_num, NULL, 0);
        char kname[64];
        if (dev->product[0]) {
            ksnprintf(kname, sizeof(kname), "%s (USB)", dev->product);
        } else {
            ksnprintf(kname, sizeof(kname), "USB HID Keyboard (%04x:%04x)",
                      dev->dev_desc.idVendor, dev->dev_desc.idProduct);
        }
        inst->evdev_idx = evdev_register_usb_keyboard(dev->dev_desc.idVendor, dev->dev_desc.idProduct, kname);
    }

    inst->active = true;
    inst->pipe = usb_open_intr_pipe(dev, inst->if_num, intr_ep, ss_comp, usb_hid_intr_cb, NULL, inst);
    if (!inst->pipe) {
        if (inst->evdev_idx >= 0)
            evdev_unregister_usb_keyboard(inst->evdev_idx);
        inst->active = false;
        inst->used = false;
        return false;
    }

    if (inst->has_leds) {
        g_hid_target_leds = keyboard_get_led_mask();
        inst->led_pending = true;
        g_hid_leds_need_sync = true;
    }

    klog_info("USB HID: Bound Dev %u IF%u (%s%s%s, proto=%s, evdev=event%d)",
              dev->address, inst->if_num,
              inst->is_kbd ? "KBD" : "",
              (inst->is_kbd && inst->is_mouse) ? "+" : "",
              inst->is_mouse ? "MOUSE" : "",
              inst->uses_report_protocol ? "Report" : "Boot",
              (inst->evdev_idx >= 0) ? (2 + inst->evdev_idx) : 0);
    return true;
}

void usb_hid_detach_device(usb_device_t *dev) {
    if (!dev)
        return;

    for (size_t i = 0; i < HID_MAX_INSTANCES; i++) {
        usb_hid_instance_t *inst = &g_hid_instances[i];
        if (!inst->used || inst->dev != dev)
            continue;

        inst->active = false;
        inst->repeat_usage = 0;

        /* Synthesize clean key releases for every held key so keys never stick */
        for (int b = 0; b < 32; b++) {
            uint8_t mask = inst->held_kbd_bits[b];
            if (!mask)
                continue;
            for (int bit = 0; bit < 8; bit++) {
                if (!(mask & (1U << bit)))
                    continue;
                uint16_t usage = (uint16_t)(b * 8 + bit);
                uint16_t lk = 0;
                uint8_t s1 = 0;
                bool e0 = false;
                if (hid_map_page07(usage, &lk, &s1, &e0))
                    hid_emit_key_event(inst, lk, false, false, s1, e0, usage, false);
            }
            inst->held_kbd_bits[b] = 0;
        }
        for (size_t c = 0; c < inst->held_cons_count; c++) {
            uint16_t lk = 0;
            uint8_t s1 = 0;
            bool e0 = false;
            if (hid_map_consumer(inst->held_cons_usages[c], &lk, &s1, &e0))
                hid_emit_key_event(inst, lk, false, false, s1, e0, inst->held_cons_usages[c], false);
        }
        inst->held_cons_count = 0;

        if (inst->evdev_idx >= 0) {
            evdev_unregister_usb_keyboard(inst->evdev_idx);
            inst->evdev_idx = -1;
        }
        inst->pipe = NULL;
        inst->dev = NULL;
        inst->used = false;
    }
}
