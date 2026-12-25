/*
 * SzpontOS - Evdev & Input Subsystem Driver
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/evdev.h>
#include <drivers/keyboard.h>
#include <drivers/rtc.h>
#include <fs/devfs.h>
#include <mm/heap.h>
#include <mm/usercopy.h>
#include <sched/process.h>
#include <sched/sched.h>
#include <sched/waitqueue.h>
#include <kernel/spinlock.h>
#include <kernel/string.h>
#include <kernel/kprint.h>

#define EVDEV_QUEUE_SIZE 256
#define EVDEV_MAX_USB_KBDS 6
#define EVDEV_KEY_BYTES ((KEY_MAX + 8) / 8)

typedef struct {
    struct input_event events[EVDEV_QUEUE_SIZE];
    size_t head;
    size_t tail;
    size_t count;
    spinlock_t lock;
    wait_queue_t wq;
    vfs_node_t *node;
    bool is_mouse;
    bool active;
    uint16_t bustype;
    uint16_t vendor;
    uint16_t product;
    uint16_t version;
    char name[64];
    char phys[64];
    uint8_t key_bitmap[EVDEV_KEY_BYTES];
    int32_t rep_delay_ms;
    int32_t rep_period_ms;
} evdev_device_t;

static evdev_device_t g_mouse_dev;
static evdev_device_t g_kbd_dev;
static evdev_device_t g_usb_kbds[EVDEV_MAX_USB_KBDS];
static bool g_evdev_ready = false;

/* Mice raw buffer (4-byte ExplorerPS/2 packets) */
static uint8_t g_mice_buf[EVDEV_QUEUE_SIZE * 4];
static size_t g_mice_head = 0;
static size_t g_mice_tail = 0;
static size_t g_mice_count = 0;
static spinlock_t g_mice_lock = SPINLOCK_INIT;
static wait_queue_t g_mice_wq;
static vfs_node_t *g_mice_node = NULL;

static uint8_t g_last_mouse_buttons = 0;

static inline bool evdev_put_user(uintptr_t user_dst, const void *src, size_t len) {
    if (user_dst == 0)
        return false;
    if (len == 0)
        return true;
    if (user_dst <= USER_ADDR_MAX) {
        return copy_to_user(user_dst, src, len);
    }
    memcpy((void *)user_dst, src, len);
    return true;
}

static inline bool evdev_get_user(void *dst, uintptr_t user_src, size_t len) {
    if (user_src == 0)
        return false;
    if (len == 0)
        return true;
    if (user_src <= USER_ADDR_MAX) {
        return copy_from_user(dst, user_src, len);
    }
    memcpy(dst, (const void *)user_src, len);
    return true;
}

static bool evdev_is_nonblock(vfs_node_t *node) {
    process_t *proc = sched_get_current_process();
    if (!proc || !node)
        return true;
    for (int i = 0; i < MAX_FD; i++) {
        if (proc->fds[i] && proc->fds[i]->node == node) {
            return (proc->fds[i]->flags & 0x0800 /* O_NONBLOCK */) != 0;
        }
    }
    return true;
}

static struct timeval evdev_get_timestamp(void) {
    struct timeval tv;
    struct timespec_kernel ts;
    rtc_get_monotonic(&ts);
    tv.tv_sec = ts.tv_sec;
    tv.tv_usec = ts.tv_nsec / 1000;
    return tv;
}

static void evdev_set_key_bit(evdev_device_t *dev, uint16_t code, int32_t value) {
    if (!dev || code > KEY_MAX)
        return;
    size_t byte_idx = code / 8;
    uint8_t bit = (uint8_t)(1U << (code & 7));
    if (value)
        dev->key_bitmap[byte_idx] |= bit;
    else
        dev->key_bitmap[byte_idx] &= (uint8_t)~bit;
}

static void evdev_enqueue_locked(evdev_device_t *dev, uint16_t type, uint16_t code, int32_t value) {
    if (dev->count >= EVDEV_QUEUE_SIZE) {
        dev->head = (dev->head + 1) % EVDEV_QUEUE_SIZE;
        dev->count--;
    }

    struct input_event *ev = &dev->events[dev->tail];
    ev->time = evdev_get_timestamp();
    ev->type = type;
    ev->code = code;
    ev->value = value;

    if (type == EV_KEY) {
        evdev_set_key_bit(dev, code, value);
    }

    dev->tail = (dev->tail + 1) % EVDEV_QUEUE_SIZE;
    dev->count++;
}

static ssize_t evdev_dev_read_common(evdev_device_t *dev, void *buf, size_t count) {
    if (!dev || !buf || count < sizeof(struct input_event))
        return -22; /* -EINVAL */

    bool nonblock = evdev_is_nonblock(dev->node);
    size_t max_events = count / sizeof(struct input_event);
    if (max_events > 64)
        max_events = 64;

    struct input_event tmp[64];
    size_t read_events = 0;

    while (1) {
        if (process_exit_pending()) return -4;
        uint64_t flags;
        spinlock_acquire_irqsave(&dev->lock, &flags);
        if (dev->count > 0) {
            read_events = (max_events < dev->count) ? max_events : dev->count;
            for (size_t i = 0; i < read_events; i++) {
                tmp[i] = dev->events[dev->head];
                dev->head = (dev->head + 1) % EVDEV_QUEUE_SIZE;
            }
            dev->count -= read_events;
            spinlock_release_irqrestore(&dev->lock, flags);
            break;
        }
        spinlock_release_irqrestore(&dev->lock, flags);

        if (nonblock)
            return -11; /* -EAGAIN */

        wait_node_t wn;
        wait_queue_prepare(&dev->wq, &wn, NULL);
        spinlock_acquire_irqsave(&dev->lock, &flags);
        bool empty = (dev->count == 0);
        spinlock_release_irqrestore(&dev->lock, flags);
        if (!empty) {
            wait_queue_cancel(&dev->wq, &wn);
            continue;
        }
        wait_queue_commit_timeout(&dev->wq, &wn, 20, true);
    }

    size_t bytes = read_events * sizeof(struct input_event);
    if (!evdev_put_user((uintptr_t)buf, tmp, bytes))
        return -14; /* -EFAULT */
    return (ssize_t)bytes;
}

static void evdev_fill_bit_mask(uint8_t *dst, size_t len, uint8_t bit_start, uint8_t bit_end) {
    for (uint16_t b = bit_start; b <= bit_end; b++) {
        size_t idx = b / 8;
        if (idx < len)
            dst[idx] |= (uint8_t)(1U << (b & 7));
    }
}

static int evdev_dev_ioctl_common(evdev_device_t *dev, uint64_t request, uintptr_t arg) {
    if (!dev)
        return -19; /* -ENODEV */

    uint32_t req32 = (uint32_t)request;
    uint8_t type = (uint8_t)((req32 >> 8) & 0xFF);
    uint8_t nr = (uint8_t)(req32 & 0xFF);
    size_t sz = (size_t)((req32 >> 16) & 0x3FFF);
    uint32_t dir = (req32 >> 30) & 0x03;

    if (type != 'E')
        return -22; /* -EINVAL */

    if (nr == 0x01) { /* EVIOCGVERSION */
        int ver = 0x010001;
        return evdev_put_user(arg, &ver, sizeof(ver)) ? 0 : -14;
    }

    if (nr == 0x02) { /* EVIOCGID */
        struct input_id id;
        memset(&id, 0, sizeof(id));
        id.bustype = dev->bustype;
        id.vendor = dev->vendor;
        id.product = dev->product;
        id.version = dev->version;
        if (dev == &g_kbd_dev && !keyboard_has_i8042()) {
            for (size_t i = 0; i < EVDEV_MAX_USB_KBDS; i++) {
                if (g_usb_kbds[i].active) {
                    id.bustype = g_usb_kbds[i].bustype;
                    id.vendor = g_usb_kbds[i].vendor;
                    id.product = g_usb_kbds[i].product;
                    id.version = g_usb_kbds[i].version;
                    break;
                }
            }
        }
        return evdev_put_user(arg, &id, sizeof(id)) ? 0 : -14;
    }

    if (nr == 0x03) { /* EVIOCGREP / EVIOCSREP */
        int32_t rep[2];
        if (dir == 1 /* _IOC_WRITE */) {
            if (!evdev_get_user(rep, arg, sizeof(rep)))
                return -14;
            if (rep[0] >= 50 && rep[0] <= 5000)
                dev->rep_delay_ms = rep[0];
            if (rep[1] >= 10 && rep[1] <= 1000)
                dev->rep_period_ms = rep[1];
            return 0;
        }
        rep[0] = dev->rep_delay_ms ? dev->rep_delay_ms : 450;
        rep[1] = dev->rep_period_ms ? dev->rep_period_ms : 33;
        return evdev_put_user(arg, rep, sizeof(rep)) ? 0 : -14;
    }

    if (nr == 0x06) { /* EVIOCGNAME */
        const char *str = dev->name;
        if (dev == &g_kbd_dev && !keyboard_has_i8042()) {
            for (size_t i = 0; i < EVDEV_MAX_USB_KBDS; i++) {
                if (g_usb_kbds[i].active && g_usb_kbds[i].name[0]) {
                    str = g_usb_kbds[i].name;
                    break;
                }
            }
        }
        size_t slen = strlen(str) + 1;
        size_t copy_len = (sz > 0 && sz < slen) ? sz : slen;
        return evdev_put_user(arg, str, copy_len) ? (int)copy_len : -14;
    }

    if (nr == 0x07) { /* EVIOCGPHYS */
        size_t slen = strlen(dev->phys) + 1;
        size_t copy_len = (sz > 0 && sz < slen) ? sz : slen;
        return evdev_put_user(arg, dev->phys, copy_len) ? (int)copy_len : -14;
    }

    if (nr == 0x18) { /* EVIOCGKEY */
        size_t copy_len = (sz > 0 && sz < sizeof(dev->key_bitmap)) ? sz : sizeof(dev->key_bitmap);
        uint8_t snap[EVDEV_KEY_BYTES];
        uint64_t flags;
        spinlock_acquire_irqsave(&dev->lock, &flags);
        memcpy(snap, dev->key_bitmap, copy_len);
        spinlock_release_irqrestore(&dev->lock, flags);
        return evdev_put_user(arg, snap, copy_len) ? (int)copy_len : -14;
    }

    if (nr == 0x19) { /* EVIOCGLED */
        uint8_t led_bits[2] = {0, 0};
        if (!dev->is_mouse) {
            if (keyboard_is_num_lock())
                led_bits[0] |= (1U << LED_NUML);
            if (keyboard_is_caps_lock())
                led_bits[0] |= (1U << LED_CAPSL);
            if (keyboard_is_scroll_lock())
                led_bits[0] |= (1U << LED_SCROLLL);
        }
        size_t copy_len = (sz > 0 && sz < sizeof(led_bits)) ? sz : sizeof(led_bits);
        return evdev_put_user(arg, led_bits, copy_len) ? (int)copy_len : -14;
    }

    if (nr >= 0x20 && nr <= 0x3F) { /* EVIOCGBIT(ev, len) */
        uint8_t ev = (uint8_t)(nr - 0x20);
        uint8_t bits[96];
        memset(bits, 0, sizeof(bits));
        size_t copy_len = (sz > 0 && sz < sizeof(bits)) ? sz : sizeof(bits);
        if (sz == 0)
            copy_len = 8;

        if (ev == 0) {
            bits[0] = (1U << EV_SYN) | (1U << EV_KEY);
            if (dev->is_mouse) {
                bits[0] |= (1U << EV_REL);
            } else {
                bits[EV_LED / 8] |= (uint8_t)(1U << (EV_LED & 7));
                bits[EV_REP / 8] |= (uint8_t)(1U << (EV_REP & 7));
            }
        } else if (ev == EV_KEY) {
            if (dev->is_mouse) {
                for (uint16_t b = BTN_LEFT; b <= BTN_EXTRA; b++) {
                    size_t idx = b / 8;
                    if (idx < sizeof(bits))
                        bits[idx] |= (uint8_t)(1U << (b & 7));
                }
            } else {
                evdev_fill_bit_mask(bits, sizeof(bits), 1, 127);
                evdev_fill_bit_mask(bits, sizeof(bits), 128, 248);
            }
        } else if (ev == EV_REL && dev->is_mouse) {
            bits[REL_X / 8] |= (uint8_t)(1U << (REL_X & 7));
            bits[REL_Y / 8] |= (uint8_t)(1U << (REL_Y & 7));
            bits[REL_HWHEEL / 8] |= (uint8_t)(1U << (REL_HWHEEL & 7));
            bits[REL_WHEEL / 8] |= (uint8_t)(1U << (REL_WHEEL & 7));
        } else if (ev == EV_LED && !dev->is_mouse) {
            bits[0] = (1U << LED_NUML) | (1U << LED_CAPSL) | (1U << LED_SCROLLL);
        }
        return evdev_put_user(arg, bits, copy_len) ? (int)copy_len : -14;
    }

    if (nr == 0x90) { /* EVIOCGRAB */
        return 0;
    }

    return -22;
}

static ssize_t devfs_evdev_mice_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    return evdev_mice_read(buffer, size);
}

static ssize_t devfs_evdev_mice_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    UNUSED(buffer);
    return (ssize_t)size;
}

static ssize_t devfs_evdev_mouse_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    return evdev_mouse_event_read(buffer, size);
}

static int devfs_evdev_mouse_ioctl(vfs_node_t *node, uint64_t request, uintptr_t arg) {
    UNUSED(node);
    return evdev_mouse_ioctl(request, arg);
}

static ssize_t devfs_evdev_kbd_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    return evdev_kbd_event_read(buffer, size);
}

static int devfs_evdev_kbd_ioctl(vfs_node_t *node, uint64_t request, uintptr_t arg) {
    UNUSED(node);
    return evdev_kbd_ioctl(request, arg);
}

static ssize_t devfs_evdev_usb_kbd_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    UNUSED(offset);
    if (!node || !node->device_data)
        return -19;
    return evdev_dev_read_common((evdev_device_t *)node->device_data, buffer, size);
}

static int devfs_evdev_usb_kbd_ioctl(vfs_node_t *node, uint64_t request, uintptr_t arg) {
    if (!node || !node->device_data)
        return -19;
    return evdev_dev_ioctl_common((evdev_device_t *)node->device_data, request, arg);
}

static vfs_ops_t g_mice_ops;
static vfs_ops_t g_event0_ops;
static vfs_ops_t g_event1_ops;
static vfs_ops_t g_usb_kbd_ops;

static void evdev_register_usb_devfs_node(size_t idx) {
    if (!g_evdev_ready || idx >= EVDEV_MAX_USB_KBDS)
        return;
    evdev_device_t *slot = &g_usb_kbds[idx];
    if (slot->node)
        return;

    vfs_node_t *ev_node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!ev_node)
        return;
    ev_node->flags = VFS_TYPE_CHARDEVICE;
    ev_node->permissions = 0666;
    ev_node->rdev = (13 << 8) | (uint32_t)(66 + idx);
    ev_node->ops = &g_usb_kbd_ops;
    ev_node->device_data = slot;

    char dev_path[32];
    ksnprintf(dev_path, sizeof(dev_path), "input/event%u", (unsigned)(2 + idx));
    devfs_register_device_path(dev_path, ev_node);
    slot->node = ev_node;
}

void evdev_init(void) {
    memset(&g_mouse_dev, 0, sizeof(g_mouse_dev));
    memset(&g_kbd_dev, 0, sizeof(g_kbd_dev));
    spinlock_init(&g_mouse_dev.lock);
    spinlock_init(&g_kbd_dev.lock);
    wait_queue_init(&g_mouse_dev.wq);
    wait_queue_init(&g_kbd_dev.wq);
    spinlock_init(&g_mice_lock);
    wait_queue_init(&g_mice_wq);

    g_mouse_dev.active = true;
    g_mouse_dev.is_mouse = true;
    g_mouse_dev.bustype = BUS_I8042;
    g_mouse_dev.vendor = 0x0001;
    g_mouse_dev.product = 0x0001;
    g_mouse_dev.version = 0x0100;
    strncpy(g_mouse_dev.name, "SzpontOS Unified Mouse", sizeof(g_mouse_dev.name) - 1);
    strncpy(g_mouse_dev.phys, "isa0060/serio1/input0", sizeof(g_mouse_dev.phys) - 1);

    g_kbd_dev.active = true;
    g_kbd_dev.is_mouse = false;
    g_kbd_dev.bustype = keyboard_has_i8042() ? BUS_I8042 : BUS_USB;
    g_kbd_dev.vendor = 0x0001;
    g_kbd_dev.product = 0x0002;
    g_kbd_dev.version = 0x0100;
    g_kbd_dev.rep_delay_ms = 450;
    g_kbd_dev.rep_period_ms = 33;
    strncpy(g_kbd_dev.name,
            keyboard_has_i8042() ? "SzpontOS PS/2 & USB Keyboard" : "SzpontOS USB Keyboard",
            sizeof(g_kbd_dev.name) - 1);
    strncpy(g_kbd_dev.phys, "isa0060/serio0/input0", sizeof(g_kbd_dev.phys) - 1);

    /* Register DevFS input nodes */
    g_mice_ops.read = devfs_evdev_mice_read;
    g_mice_ops.write = devfs_evdev_mice_write;
    vfs_node_t *mice_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    mice_dev->flags = VFS_TYPE_CHARDEVICE;
    mice_dev->permissions = 0666;
    mice_dev->rdev = (13 << 8) | 63;
    mice_dev->ops = &g_mice_ops;
    devfs_register_device_path("input/mice", mice_dev);
    g_mice_node = mice_dev;

    g_event0_ops.read = devfs_evdev_mouse_read;
    g_event0_ops.ioctl = devfs_evdev_mouse_ioctl;
    vfs_node_t *event0_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    event0_dev->flags = VFS_TYPE_CHARDEVICE;
    event0_dev->permissions = 0666;
    event0_dev->rdev = (13 << 8) | 64;
    event0_dev->ops = &g_event0_ops;
    devfs_register_device_path("input/event0", event0_dev);
    g_mouse_dev.node = event0_dev;

    g_event1_ops.read = devfs_evdev_kbd_read;
    g_event1_ops.ioctl = devfs_evdev_kbd_ioctl;
    vfs_node_t *event1_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    event1_dev->flags = VFS_TYPE_CHARDEVICE;
    event1_dev->permissions = 0666;
    event1_dev->rdev = (13 << 8) | 65;
    event1_dev->ops = &g_event1_ops;
    devfs_register_device_path("input/event1", event1_dev);
    g_kbd_dev.node = event1_dev;

    g_usb_kbd_ops.read = devfs_evdev_usb_kbd_read;
    g_usb_kbd_ops.ioctl = devfs_evdev_usb_kbd_ioctl;

    g_evdev_ready = true;
    for (size_t i = 0; i < EVDEV_MAX_USB_KBDS; i++) {
        if (g_usb_kbds[i].active)
            evdev_register_usb_devfs_node(i);
    }

    klog_info("Evdev: Registered /dev/input/mice, /dev/input/event0 (mouse), /dev/input/event1 (keyboard)");
}

int evdev_register_usb_keyboard(uint16_t vendor, uint16_t product, const char *name) {
    for (size_t i = 0; i < EVDEV_MAX_USB_KBDS; i++) {
        if (!g_usb_kbds[i].active) {
            evdev_device_t *slot = &g_usb_kbds[i];
            vfs_node_t *existing_node = slot->node;
            memset(slot, 0, sizeof(*slot));
            spinlock_init(&slot->lock);
            wait_queue_init(&slot->wq);
            slot->node = existing_node;
            slot->active = true;
            slot->is_mouse = false;
            slot->bustype = BUS_USB;
            slot->vendor = vendor;
            slot->product = product;
            slot->version = 0x0110;
            slot->rep_delay_ms = 450;
            slot->rep_period_ms = 33;
            if (name && name[0])
                strncpy(slot->name, name, sizeof(slot->name) - 1);
            else
                ksnprintf(slot->name, sizeof(slot->name), "USB Keyboard %04x:%04x", vendor, product);
            ksnprintf(slot->phys, sizeof(slot->phys), "usb-input/event%u", (unsigned)(2 + i));
            if (g_evdev_ready)
                evdev_register_usb_devfs_node(i);
            return (int)i;
        }
    }
    return -1;
}

void evdev_unregister_usb_keyboard(int idx) {
    if (idx < 0 || idx >= EVDEV_MAX_USB_KBDS)
        return;
    evdev_device_t *slot = &g_usb_kbds[idx];
    uint64_t flags;
    spinlock_acquire_irqsave(&slot->lock, &flags);
    slot->active = false;
    slot->head = 0;
    slot->tail = 0;
    slot->count = 0;
    memset(slot->key_bitmap, 0, sizeof(slot->key_bitmap));
    spinlock_release_irqrestore(&slot->lock, flags);
    wait_queue_wake_all(&slot->wq);
    if (slot->node)
        vfs_poll_wake(slot->node);
}

void evdev_push_usb_key(int dev_idx, uint16_t keycode, int32_t value) {
    if (dev_idx < 0 || dev_idx >= EVDEV_MAX_USB_KBDS || keycode == 0 || keycode > KEY_MAX)
        return;
    evdev_device_t *slot = &g_usb_kbds[dev_idx];
    if (!slot->active)
        return;

    uint64_t flags;
    spinlock_acquire_irqsave(&slot->lock, &flags);
    evdev_enqueue_locked(slot, EV_KEY, keycode, value);
    evdev_enqueue_locked(slot, EV_SYN, SYN_REPORT, 0);
    vfs_node_t *node = slot->node;
    spinlock_release_irqrestore(&slot->lock, flags);

    wait_queue_wake_all(&slot->wq);
    if (node)
        vfs_poll_wake(node);
}

void evdev_push_mouse_packet(int dx, int dy, int dz, uint8_t buttons) {
    bool has_events = false;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_mouse_dev.lock, &flags);
    if (dx != 0) {
        evdev_enqueue_locked(&g_mouse_dev, EV_REL, REL_X, dx);
        has_events = true;
    }
    if (dy != 0) {
        evdev_enqueue_locked(&g_mouse_dev, EV_REL, REL_Y, dy);
        has_events = true;
    }
    if (dz != 0) {
        evdev_enqueue_locked(&g_mouse_dev, EV_REL, REL_WHEEL, dz);
        has_events = true;
    }

    uint8_t changed = buttons ^ g_last_mouse_buttons;
    if (changed & 0x01) {
        evdev_enqueue_locked(&g_mouse_dev, EV_KEY, BTN_LEFT, (buttons & 0x01) ? 1 : 0);
        has_events = true;
    }
    if (changed & 0x02) {
        evdev_enqueue_locked(&g_mouse_dev, EV_KEY, BTN_RIGHT, (buttons & 0x02) ? 1 : 0);
        has_events = true;
    }
    if (changed & 0x04) {
        evdev_enqueue_locked(&g_mouse_dev, EV_KEY, BTN_MIDDLE, (buttons & 0x04) ? 1 : 0);
        has_events = true;
    }
    if (changed & 0x08) {
        evdev_enqueue_locked(&g_mouse_dev, EV_KEY, BTN_SIDE, (buttons & 0x08) ? 1 : 0);
        has_events = true;
    }
    if (changed & 0x10) {
        evdev_enqueue_locked(&g_mouse_dev, EV_KEY, BTN_EXTRA, (buttons & 0x10) ? 1 : 0);
        has_events = true;
    }
    g_last_mouse_buttons = buttons;

    if (has_events) {
        evdev_enqueue_locked(&g_mouse_dev, EV_SYN, SYN_REPORT, 0);
    }
    vfs_node_t *ev0_node = g_mouse_dev.node;
    spinlock_release_irqrestore(&g_mouse_dev.lock, flags);

    if (has_events) {
        wait_queue_wake_all(&g_mouse_dev.wq);
        if (ev0_node)
            vfs_poll_wake(ev0_node);
    }

    /* Also feed raw 4-byte ExplorerPS/2 packet(s) to /dev/input/mice without 8-bit overflow */
    uint64_t mflags;
    spinlock_acquire_irqsave(&g_mice_lock, &mflags);
    int rem_x = dx;
    int rem_y = -dy; /* PS/2 Y sign */
    int rem_z = dz;
    do {
        if (g_mice_count + 4 > sizeof(g_mice_buf))
            break;
        int step_x = rem_x;
        if (step_x > 127) step_x = 127;
        else if (step_x < -127) step_x = -127;

        int step_y = rem_y;
        if (step_y > 127) step_y = 127;
        else if (step_y < -127) step_y = -127;

        int step_z = rem_z;
        if (step_z > 7) step_z = 7;
        else if (step_z < -7) step_z = -7;

        uint8_t mhdr = 0x08 | (buttons & 0x07);
        if (step_x < 0)
            mhdr |= 0x10;
        if (step_y < 0)
            mhdr |= 0x20;

        uint8_t zbyte = (uint8_t)(step_z & 0x0F);
        if (buttons & 0x08)
            zbyte |= 0x10;
        if (buttons & 0x10)
            zbyte |= 0x20;

        g_mice_buf[g_mice_tail] = mhdr;
        g_mice_tail = (g_mice_tail + 1) % sizeof(g_mice_buf);
        g_mice_buf[g_mice_tail] = (uint8_t)(step_x & 0xFF);
        g_mice_tail = (g_mice_tail + 1) % sizeof(g_mice_buf);
        g_mice_buf[g_mice_tail] = (uint8_t)(step_y & 0xFF);
        g_mice_tail = (g_mice_tail + 1) % sizeof(g_mice_buf);
        g_mice_buf[g_mice_tail] = zbyte;
        g_mice_tail = (g_mice_tail + 1) % sizeof(g_mice_buf);
        g_mice_count += 4;

        rem_x -= step_x;
        rem_y -= step_y;
        rem_z -= step_z;
    } while (rem_x != 0 || rem_y != 0 || rem_z != 0);
    vfs_node_t *mice_node = g_mice_node;
    spinlock_release_irqrestore(&g_mice_lock, mflags);

    wait_queue_wake_all(&g_mice_wq);
    if (mice_node)
        vfs_poll_wake(mice_node);
}

void evdev_push_key_value(uint16_t keycode, int32_t value) {
    if (keycode == 0 || keycode > KEY_MAX)
        return;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_kbd_dev.lock, &flags);
    evdev_enqueue_locked(&g_kbd_dev, EV_KEY, keycode, value);
    evdev_enqueue_locked(&g_kbd_dev, EV_SYN, SYN_REPORT, 0);
    vfs_node_t *node = g_kbd_dev.node;
    spinlock_release_irqrestore(&g_kbd_dev.lock, flags);

    wait_queue_wake_all(&g_kbd_dev.wq);
    if (node)
        vfs_poll_wake(node);
}

void evdev_push_key(uint16_t keycode, bool pressed) {
    evdev_push_key_value(keycode, pressed ? 1 : 0);
}

ssize_t evdev_mice_read(void *buf, size_t count) {
    if (!buf || count == 0)
        return 0;

    uint8_t local[256];
    size_t max_copy = (count < sizeof(local)) ? count : sizeof(local);

    uint64_t flags;
    spinlock_acquire_irqsave(&g_mice_lock, &flags);
    if (g_mice_count < 4) {
        spinlock_release_irqrestore(&g_mice_lock, flags);
        return -11; /* -EAGAIN */
    }

    size_t to_read = (max_copy < g_mice_count) ? max_copy : g_mice_count;
    to_read -= (to_read % 4);
    if (to_read == 0) {
        spinlock_release_irqrestore(&g_mice_lock, flags);
        return -11; /* -EAGAIN */
    }

    for (size_t i = 0; i < to_read; i++) {
        local[i] = g_mice_buf[g_mice_head];
        g_mice_head = (g_mice_head + 1) % sizeof(g_mice_buf);
    }
    g_mice_count -= to_read;
    spinlock_release_irqrestore(&g_mice_lock, flags);

    if (!evdev_put_user((uintptr_t)buf, local, to_read))
        return -14;
    return (ssize_t)to_read;
}

ssize_t evdev_mouse_event_read(void *buf, size_t count) {
    return evdev_dev_read_common(&g_mouse_dev, buf, count);
}

ssize_t evdev_kbd_event_read(void *buf, size_t count) {
    return evdev_dev_read_common(&g_kbd_dev, buf, count);
}

bool evdev_mouse_has_events(void) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_mouse_dev.lock, &flags);
    bool has = g_mouse_dev.count > 0;
    spinlock_release_irqrestore(&g_mouse_dev.lock, flags);
    return has;
}

bool evdev_kbd_has_events(void) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_kbd_dev.lock, &flags);
    bool has = g_kbd_dev.count > 0;
    spinlock_release_irqrestore(&g_kbd_dev.lock, flags);
    return has;
}

bool evdev_mice_has_data(void) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_mice_lock, &flags);
    bool has = g_mice_count >= 4;
    spinlock_release_irqrestore(&g_mice_lock, flags);
    return has;
}

bool evdev_node_has_events(struct vfs_node *node) {
    if (!node)
        return false;
    if (node == g_mouse_dev.node)
        return evdev_mouse_has_events();
    if (node == g_kbd_dev.node)
        return evdev_kbd_has_events();
    if (node == g_mice_node)
        return evdev_mice_has_data();
    if (node->device_data) {
        evdev_device_t *dev = (evdev_device_t *)node->device_data;
        uint64_t flags;
        spinlock_acquire_irqsave(&dev->lock, &flags);
        bool has = dev->count > 0;
        spinlock_release_irqrestore(&dev->lock, flags);
        return has;
    }
    return false;
}

void evdev_poll_node_hint(struct vfs_node *node) {
    (void)node;
    keyboard_poll_hardware();
}

int evdev_mouse_ioctl(uint64_t request, uintptr_t arg) {
    return evdev_dev_ioctl_common(&g_mouse_dev, request, arg);
}

int evdev_kbd_ioctl(uint64_t request, uintptr_t arg) {
    return evdev_dev_ioctl_common(&g_kbd_dev, request, arg);
}
