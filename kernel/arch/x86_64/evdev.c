#include <lebirun/evdev.h>
#include <lebirun/keyboard.h>
#include <lebirun/mouse.h>
#include <lebirun/pit.h>
#include <lebirun/timekeeping.h>
#include <lebirun/mem_map.h>
#include <lebirun/common.h>
#include <lebirun/vring.h>
#include <lebirun/uaccess.h>
#include <lebirun/spinlock.h>
#include <lebirun/mutex.h>
#include <stdio.h>
#include <string.h>

static struct evdev_device evdev_kbd;
static struct evdev_device evdev_mouse;

static vfs_node_t evdev_input_dir;
static vfs_node_t evdev_event0;
static vfs_node_t evdev_event1;

struct evdev_touch_slot {
    uint32_t id;
    int32_t tracking_id;
    int32_t x;
    int32_t y;
};

struct evdev_touchpad {
    struct evdev_touchpad *next;
    vfs_node_t node;
    struct evdev_device dev;
    uint64_t frame_time;
    uint32_t count;
    uint32_t capacity;
    uint32_t selected;
    int32_t next_tracking_id;
    struct evdev_touch_slot slots[];
};

static struct evdev_touchpad *evdev_touchpads;
static spinlock_t evdev_touch_lock;
static mutex_t evdev_register_lock;
static const uint16_t evdev_touch_tools[] = {
    BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP, BTN_TOOL_TRIPLETAP,
    BTN_TOOL_QUADTAP, BTN_TOOL_QUINTTAP
};

static uint64_t evdev_touch_lock_irqsave(void) {
    uint64_t flags;

    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags) : : "memory");
    spin_lock(&evdev_touch_lock);
    return flags;
}

static void evdev_touch_unlock_irqrestore(uint64_t flags) {
    spin_unlock(&evdev_touch_lock);
    __asm__ volatile("push %0; popf" : : "r"(flags) : "memory", "cc");
}

static dirent_t evdev_dirent;

static uint8_t prev_mouse_buttons = 0;

static void evdev_process_mouse(void);
static uint16_t evdev_extended_key(uint8_t scancode);
static void set_bit(uint8_t *bits, int bit);
static void clear_bit(uint8_t *bits, int bit);

static int evdev_grab_allowed(struct evdev_device *dev) {
    task_t *owner;

    pid_t pid;

    pid = __atomic_load_n(&dev->grab_pid, __ATOMIC_ACQUIRE);
    if (!pid) return 1;
    if (!current_task) return 0;
    if (pid == current_task->pid) return 1;
    owner = task_find(pid);
    return owner && owner->pml4_phys == current_task->pml4_phys;
}

static const uint16_t scancode_to_evdev[128] = {
    KEY_RESERVED,  KEY_ESC,       KEY_1,         KEY_2,
    KEY_3,         KEY_4,         KEY_5,         KEY_6,
    KEY_7,         KEY_8,         KEY_9,         KEY_0,
    KEY_MINUS,     KEY_EQUAL,     KEY_BACKSPACE, KEY_TAB,
    KEY_Q,         KEY_W,         KEY_E,         KEY_R,
    KEY_T,         KEY_Y,         KEY_U,         KEY_I,
    KEY_O,         KEY_P,         KEY_LEFTBRACE, KEY_RIGHTBRACE,
    KEY_ENTER,     KEY_LEFTCTRL,  KEY_A,         KEY_S,
    KEY_D,         KEY_F,         KEY_G,         KEY_H,
    KEY_J,         KEY_K,         KEY_L,         KEY_SEMICOLON,
    KEY_APOSTROPHE,KEY_GRAVE,     KEY_LEFTSHIFT, KEY_BACKSLASH,
    KEY_Z,         KEY_X,         KEY_C,         KEY_V,
    KEY_B,         KEY_N,         KEY_M,         KEY_COMMA,
    KEY_DOT,       KEY_SLASH,     KEY_RIGHTSHIFT,KEY_KPASTERISK,
    KEY_LEFTALT,   KEY_SPACE,     KEY_CAPSLOCK,  KEY_F1,
    KEY_F2,        KEY_F3,        KEY_F4,        KEY_F5,
    KEY_F6,        KEY_F7,        KEY_F8,        KEY_F9,
    KEY_F10,       KEY_NUMLOCK,   KEY_SCROLLLOCK,KEY_KP7,
    KEY_KP8,       KEY_KP9,       KEY_KPMINUS,   KEY_KP4,
    KEY_KP5,       KEY_KP6,       KEY_KPPLUS,    KEY_KP1,
    KEY_KP2,       KEY_KP3,       KEY_KP0,       KEY_KPDOT,
    KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,  KEY_F11,
    KEY_F12,       KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,
    KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,
    KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,
    KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,
    KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,
    KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,
    KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,
    KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,
    KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,
    KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED,  KEY_RESERVED
};

static void evdev_ensure_ring(struct evdev_device *dev) {
    struct input_event *ring;
    uint32_t capacity;
    uint64_t flags;

    if (!dev) return;
    if (dev->touchpad) {
        flags = evdev_touch_lock_irqsave();
        capacity = dev->ring ? 0 : dev->touchpad->capacity;
        evdev_touch_unlock_irqrestore(flags);
        if (!capacity) return;
        ring = kmalloc((size_t)capacity * sizeof(*ring));
        if (!ring) return;
        flags = evdev_touch_lock_irqsave();
        if (!dev->ring && __atomic_load_n(&dev->touchpad->node.ref_count,
                                         __ATOMIC_ACQUIRE) > 1) {
            dev->ring = ring;
            dev->ring_capacity = capacity;
            dev->head = 0;
            dev->tail = 0;
            ring = NULL;
        }
        evdev_touch_unlock_irqrestore(flags);
        kfree(ring);
        return;
    }
    if (dev->ring && dev->ring_capacity > 0) return;
    ring = kmalloc(EVDEV_BUF_INIT_EVENTS * sizeof(*ring));
    if (!ring) return;
    dev->ring = ring;
    dev->ring_capacity = EVDEV_BUF_INIT_EVENTS;
    dev->head = 0;
    dev->tail = 0;
}

static void evdev_ring_put(struct evdev_device *dev, const struct input_event *ev) {
    uint32_t next;
    uint32_t old_capacity;
    uint32_t new_capacity;
    uint32_t count;
    struct input_event *new_ring;
    struct input_event dropped;

    if (!dev->ring || dev->ring_capacity == 0)
        return;
    next = (dev->head + 1) & (dev->ring_capacity - 1);
    if (next == dev->tail && dev->touchpad) {
        dropped = *ev;
        dropped.type = EV_SYN;
        dropped.code = SYN_DROPPED;
        dropped.value = 0;
        dev->tail = dev->head;
        dev->ring[dev->head] = dropped;
        dev->head = next;
        next = (next + 1) & (dev->ring_capacity - 1);
    }
    if (next == dev->tail) {
        old_capacity = dev->ring_capacity;
        if (old_capacity > UINT32_MAX / 2 ||
            (uint64_t)old_capacity * 2 >
                SIZE_MAX / sizeof(struct input_event)) return;
        new_capacity = old_capacity * 2;
        new_ring = (struct input_event *)kmalloc(new_capacity * sizeof(struct input_event));
        if (!new_ring)
            return;
        count = 0;
        while (dev->tail != dev->head && count < old_capacity - 1) {
            new_ring[count] = dev->ring[dev->tail];
            dev->tail = (dev->tail + 1) & (old_capacity - 1);
            count++;
        }
        kfree(dev->ring);
        dev->ring = new_ring;
        dev->ring_capacity = new_capacity;
        dev->tail = 0;
        dev->head = count;
        next = (dev->head + 1) & (dev->ring_capacity - 1);
        if (next == dev->tail)
            return;
    }
    __atomic_add_fetch(&dev->sequence, 1, __ATOMIC_RELEASE);
    dev->ring[dev->head] = *ev;
    dev->head = next;
}

static int evdev_ring_get(struct evdev_device *dev, struct input_event *ev) {
    if (!dev->ring || dev->ring_capacity == 0)
        return 0;
    if (dev->head == dev->tail)
        return 0;
    *ev = dev->ring[dev->tail];
    dev->tail = (dev->tail + 1) & (dev->ring_capacity - 1);
    return 1;
}

int evdev_has_data(struct evdev_device *dev) {
    uint64_t flags;
    int ready;

    if (!dev->touchpad) return dev->head != dev->tail;
    flags = evdev_touch_lock_irqsave();
    ready = dev->head != dev->tail;
    evdev_touch_unlock_irqrestore(flags);
    return ready;
}

uint64_t evdev_node_sequence(vfs_node_t *node) {
    struct evdev_device *dev;

    if (!node) return 0;
    dev = node->private_data;
    return dev ? __atomic_load_n(&dev->sequence, __ATOMIC_ACQUIRE) : 0;
}

int evdev_node_has_data(vfs_node_t *node) {
    struct evdev_device *dev;

    if (!node) return 0;
    dev = (struct evdev_device *)node->private_data;
    if (!dev) return 0;
    if (!evdev_grab_allowed(dev)) return 0;
    evdev_ensure_ring(dev);
    if (dev == &evdev_mouse) evdev_process_mouse();
    return evdev_has_data(dev);
}

void evdev_push_event(struct evdev_device *dev, uint16_t type, uint16_t code, int32_t value) {
    struct input_event ev;
    uint64_t now;
    now = dev->touchpad ? dev->touchpad->frame_time : timekeeping_monotonic_ns();
    ev.tv_sec = now / 1000000000ULL;
    ev.tv_usec = (now % 1000000000ULL) / 1000;
    ev.type = type;
    ev.code = code;
    ev.value = value;
    if (type == EV_ABS && code <= ABS_Y)
        dev->abs_info[code].value = value;
    evdev_ring_put(dev, &ev);
}

void evdev_mouse_set_abs(int32_t max) {
    struct evdev_device *dev;

    if (max <= 0) return;
    dev = &evdev_mouse;
    set_bit(dev->ev_bits, EV_ABS);
    set_bit(dev->abs_bits, ABS_X);
    set_bit(dev->abs_bits, ABS_Y);
    dev->abs_info[0].minimum = 0;
    dev->abs_info[0].maximum = max;
    dev->abs_info[1].minimum = 0;
    dev->abs_info[1].maximum = max;
}

void evdev_push_sync(struct evdev_device *dev) {
    evdev_push_event(dev, EV_SYN, SYN_REPORT, 0);
    descriptor_ready_notify_irq();
}

static void evdev_touch_key(struct evdev_device *dev, uint16_t code, int value) {
    if (((dev->key_state[code / 8] >> (code % 8)) & 1) == value) return;
    if (value) set_bit(dev->key_state, code);
    else clear_bit(dev->key_state, code);
    evdev_push_event(dev, EV_KEY, code, value);
}

static void evdev_touch_select(struct evdev_device *dev, uint32_t slot) {
    if (dev->touchpad->selected == slot) return;
    dev->touchpad->selected = slot;
    evdev_push_event(dev, EV_ABS, ABS_MT_SLOT, (int32_t)slot);
}

int evdev_touchpad_frame(struct evdev_device *dev,
    const struct evdev_touch_contact *contacts, uint32_t count, int button) {
    struct evdev_touchpad *touchpad;
    struct evdev_touch_slot *slot;
    uint64_t flags;
    uint64_t sequence;
    uint64_t now;
    uint32_t i;
    uint32_t j;
    uint32_t free_slot;
    uint32_t active;
    int new_contact;
    int changed;
    int grabbed;

    touchpad = dev->touchpad;
    now = timekeeping_monotonic_ns();
    flags = evdev_touch_lock_irqsave();
    touchpad->frame_time = now;
    sequence = dev->sequence;
    active = count < touchpad->count ? count : touchpad->count;
    evdev_touch_key(dev, BTN_TOUCH, active != 0);
    for (i = 0; i < sizeof(evdev_touch_tools) / sizeof(*evdev_touch_tools); i++)
        evdev_touch_key(dev, evdev_touch_tools[i], active == i + 1);
    for (i = 0; i < touchpad->count; i++) {
        slot = &touchpad->slots[i];
        if (slot->tracking_id < 0) continue;
        for (j = 0; j < count && contacts[j].id != slot->id; j++)
            ;
        if (j < count) continue;
        evdev_touch_select(dev, i);
        evdev_push_event(dev, EV_ABS, ABS_MT_TRACKING_ID, -1);
        slot->tracking_id = -1;
    }
    for (i = 0; i < count; i++) {
        free_slot = touchpad->count;
        for (j = 0; j < touchpad->count; j++) {
            slot = &touchpad->slots[j];
            if (slot->tracking_id >= 0 && slot->id == contacts[i].id) break;
            if (slot->tracking_id < 0 && free_slot == touchpad->count)
                free_slot = j;
        }
        new_contact = j == touchpad->count;
        if (new_contact) j = free_slot;
        if (j == touchpad->count) continue;
        slot = &touchpad->slots[j];
        if (new_contact || slot->x != contacts[i].x || slot->y != contacts[i].y)
            evdev_touch_select(dev, j);
        if (new_contact) {
            slot->id = contacts[i].id;
            slot->tracking_id = touchpad->next_tracking_id;
            touchpad->next_tracking_id = (int32_t)(((uint32_t)slot->tracking_id + 1) &
                                                  INT32_MAX);
            evdev_push_event(dev, EV_ABS, ABS_MT_TRACKING_ID, slot->tracking_id);
        }
        if (new_contact || slot->x != contacts[i].x) {
            slot->x = contacts[i].x;
            evdev_push_event(dev, EV_ABS, ABS_MT_POSITION_X, slot->x);
        }
        if (new_contact || slot->y != contacts[i].y) {
            slot->y = contacts[i].y;
            evdev_push_event(dev, EV_ABS, ABS_MT_POSITION_Y, slot->y);
        }
    }
    if (dev->key_bits[BTN_LEFT / 8] & (1 << (BTN_LEFT % 8)))
        evdev_touch_key(dev, BTN_LEFT, button);
    if (active && dev->abs_info[ABS_X].value != contacts[0].x)
        evdev_push_event(dev, EV_ABS, ABS_X, contacts[0].x);
    if (active && dev->abs_info[ABS_Y].value != contacts[0].y)
        evdev_push_event(dev, EV_ABS, ABS_Y, contacts[0].y);
    changed = sequence != dev->sequence;
    if (changed) evdev_push_event(dev, EV_SYN, SYN_REPORT, 0);
    grabbed = __atomic_load_n(&dev->grab_pid, __ATOMIC_ACQUIRE) != 0;
    evdev_touch_unlock_irqrestore(flags);
    if (changed) descriptor_ready_notify_irq();
    return grabbed;
}

static void evdev_kbd_observer(struct keyboard_event event) {
    uint16_t keycode;
    int refs;

    if (event.scancode >= 128)
        return;
    if (event.is_extended)
        keycode = evdev_extended_key(event.scancode);
    else
        keycode = scancode_to_evdev[event.scancode];
    if (keycode == KEY_RESERVED)
        return;
    if (event.is_release)
        clear_bit(evdev_kbd.key_state, keycode);
    else
        set_bit(evdev_kbd.key_state, keycode);
    refs = __atomic_load_n(&evdev_event0.ref_count, __ATOMIC_ACQUIRE);
    if (refs <= 1)
        return;
    evdev_push_event(&evdev_kbd, EV_KEY, keycode, event.is_release ? 0 : 1);
    evdev_push_sync(&evdev_kbd);
}

static void evdev_process_mouse(void) {
    uint8_t pkt[4];
    uint32_t packet_size;
    int nread;
    uint8_t buttons;
    int8_t dx;
    int8_t dy;
    int8_t wheel;

    packet_size = mouse_get_packet_size();
    while (mouse_has_data()) {
        nread = mouse_read(pkt, packet_size);
        if (nread < (int)packet_size)
            break;
        buttons = pkt[0];
        dx = (int8_t)pkt[1];
        dy = (int8_t)pkt[2];

        if (dx != 0)
            evdev_push_event(&evdev_mouse, EV_REL, REL_X, (int32_t)dx);
        if (dy != 0)
            evdev_push_event(&evdev_mouse, EV_REL, REL_Y, (int32_t)(-dy));
        if (packet_size == 4) {
            wheel = (int8_t)(pkt[3] & 0x0F);
            if (wheel & 0x08) wheel = (int8_t)(wheel | 0xF0);
            if (wheel != 0)
                evdev_push_event(&evdev_mouse, EV_REL, REL_WHEEL,
                                 (int32_t)(-wheel));
        }

        if ((buttons & 0x01) != (prev_mouse_buttons & 0x01))
            evdev_push_event(&evdev_mouse, EV_KEY, BTN_LEFT, (buttons & 0x01) ? 1 : 0);
        if ((buttons & 0x02) != (prev_mouse_buttons & 0x02))
            evdev_push_event(&evdev_mouse, EV_KEY, BTN_RIGHT, (buttons & 0x02) ? 1 : 0);
        if ((buttons & 0x04) != (prev_mouse_buttons & 0x04))
            evdev_push_event(&evdev_mouse, EV_KEY, BTN_MIDDLE, (buttons & 0x04) ? 1 : 0);

        prev_mouse_buttons = buttons;
        evdev_push_sync(&evdev_mouse);
    }
}

uint64_t evdev_read_nonblocking(vfs_node_t *node, uint64_t size, uint8_t *buffer) {
    struct evdev_device *dev;
    struct input_event ev;
    uint64_t written;
    uint64_t ev_size;
    uint64_t flags;

    if (!node || !buffer) return 0;
    dev = (struct evdev_device *)node->private_data;
    if (!dev) return 0;
    if (!evdev_grab_allowed(dev)) return 0;
    evdev_ensure_ring(dev);
    if (dev == &evdev_mouse) evdev_process_mouse();
    ev_size = sizeof(struct input_event);
    written = 0;
    flags = dev->touchpad ? evdev_touch_lock_irqsave() : 0;
    while (written + ev_size <= size) {
        if (!evdev_ring_get(dev, &ev)) break;
        memcpy(buffer + written, &ev, ev_size);
        written += ev_size;
    }
    if (dev->touchpad) evdev_touch_unlock_irqrestore(flags);
    return written;
}

uint64_t evdev_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    struct evdev_device *dev;
    uint64_t written;
    uint64_t generation;

    (void)offset;
    dev = (struct evdev_device *)node->private_data;
    if (!dev)
        return 0;
    if (!evdev_grab_allowed(dev)) return 0;

    evdev_ensure_ring(dev);
    if (dev == &evdev_mouse)
        evdev_process_mouse();

    while (!evdev_has_data(dev)) {
        generation = descriptor_ready_generation();
        if (dev == &evdev_mouse)
            evdev_process_mouse();
        if (evdev_has_data(dev))
            break;
        descriptor_ready_wait(generation, UINT64_MAX);
        if (dev == &evdev_mouse)
            evdev_process_mouse();
    }

    written = evdev_read_nonblocking(node, size, buffer);
    return written;
}

uint64_t evdev_write(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    (void)node;
    (void)offset;
    (void)buffer;
    (void)size;
    return 0;
}

static void set_bit(uint8_t *bits, int bit) {
    bits[bit / 8] |= (1 << (bit % 8));
}

static void clear_bit(uint8_t *bits, int bit) {
    bits[bit / 8] &= (uint8_t)~(1 << (bit % 8));
}

static uint16_t evdev_extended_key(uint8_t scancode) {
    switch (scancode) {
    case 0x1C: return KEY_KPENTER;
    case 0x1D: return KEY_RIGHTCTRL;
    case 0x35: return KEY_KPSLASH;
    case 0x38: return KEY_RIGHTALT;
    case 0x47: return KEY_HOME;
    case 0x48: return KEY_UP;
    case 0x49: return KEY_PAGEUP;
    case 0x4B: return KEY_LEFT;
    case 0x4D: return KEY_RIGHT;
    case 0x4F: return KEY_END;
    case 0x50: return KEY_DOWN;
    case 0x51: return KEY_PAGEDOWN;
    case 0x52: return KEY_INSERT;
    case 0x53: return KEY_DELETE;
    default: return KEY_RESERVED;
    }
}

static int evdev_mt_slots(struct evdev_touchpad *touchpad, void *arg,
                          unsigned long len) {
    int32_t code;
    int32_t *values;
    struct evdev_touch_slot *slot;
    uint64_t flags;
    size_t count;
    size_t i;
    int result;

    if (!touchpad || len < sizeof(code)) return -22;
    if (copy_from_user(&code, arg, sizeof(code)) < 0) return -14;
    if (code != ABS_MT_TRACKING_ID && code != ABS_MT_POSITION_X &&
        code != ABS_MT_POSITION_Y)
        return -22;
    count = len / sizeof(code) - 1;
    if (count > touchpad->count) count = touchpad->count;
    if (!count) return 0;
    values = kmalloc(count * sizeof(*values));
    if (!values) return -12;
    flags = evdev_touch_lock_irqsave();
    for (i = 0; i < count; i++) {
        slot = &touchpad->slots[i];
        values[i] = code == ABS_MT_TRACKING_ID ? slot->tracking_id :
                    code == ABS_MT_POSITION_X ? slot->x : slot->y;
    }
    evdev_touch_unlock_irqrestore(flags);
    result = copy_to_user((int32_t *)arg + 1, values,
                          count * sizeof(*values)) < 0 ? -14 : 0;
    kfree(values);
    return result;
}

int evdev_ioctl(vfs_node_t *node, unsigned long request, void *arg) {
    struct evdev_device *dev;
    struct input_absinfo abs;
    const void *src;
    unsigned long len;
    unsigned long copylen;
    int ver = 0x010001;
    int grab;
    pid_t owner;
    uint64_t flags;
    unsigned long code;
    uint8_t keys[sizeof(dev->key_state)];
    struct evdev_touchpad *touchpad;

    dev = (struct evdev_device *)node->private_data;
    if (!dev)
        return -22;
    touchpad = dev->touchpad;

    if (request == EVIOCGVERSION) {
        if (!arg) return -14;
        return copy_to_user(arg, &ver, sizeof(ver)) < 0 ? -14 : 0;
    }

    if (request == EVIOCGID) {
        if (!arg) return -14;
        return copy_to_user(arg, &dev->id, sizeof(dev->id)) < 0 ? -14 : 0;
    }

    if (request == EVIOCGRAB) {
        grab = (int)(uintptr_t)arg;
        if (!current_task) return -22;
        if (grab) {
            if (!evdev_grab_allowed(dev)) return -16;
            owner = 0;
            __atomic_compare_exchange_n(&dev->grab_pid, &owner,
                                        current_task->pid, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            if (!evdev_grab_allowed(dev)) return -16;
        } else {
            if (!evdev_grab_allowed(dev)) return -1;
            __atomic_store_n(&dev->grab_pid, 0, __ATOMIC_RELEASE);
        }
        return 0;
    }

    len = (request >> 16) & 0x3FFF;
    if ((request & 0xC000FFFF) == EVIOCGMTSLOTS_BASE)
        return evdev_mt_slots(touchpad, arg, len);

    if ((request & 0xE000FFFF) == EVIOCGNAME_BASE) {
        if (!arg || len == 0) return -22;
        copylen = strlen(dev->name);
        if (copylen >= len)
            copylen = len - 1;
        if (copy_to_user(arg, dev->name, copylen) < 0 ||
            clear_user((char *)arg + copylen, 1) < 0)
            return -14;
        return (int)copylen;
    }

    src = NULL;
    copylen = 0;
    if ((request & 0xE000FFFF) == EVIOCGPROP_BASE) {
        src = dev->prop_bits;
        copylen = sizeof(dev->prop_bits);
    } else if ((request & 0xE000FFFF) == EVIOCGKEY_BASE) {
        if (touchpad) {
            flags = evdev_touch_lock_irqsave();
            memcpy(keys, dev->key_state, sizeof(keys));
            evdev_touch_unlock_irqrestore(flags);
            src = keys;
        } else {
            src = dev->key_state;
        }
        copylen = sizeof(keys);
    } else if ((request & 0xFF) >= 0x20 && (request & 0xFF) <= 0x3F) {
        switch ((request & 0xFF) - 0x20) {
        case 0:
            src = dev->ev_bits;
            copylen = sizeof(dev->ev_bits);
            break;
        case EV_KEY:
            src = dev->key_bits;
            copylen = sizeof(dev->key_bits);
            break;
        case EV_REL:
            src = dev->rel_bits;
            copylen = sizeof(dev->rel_bits);
            break;
        case EV_ABS:
            src = dev->abs_bits;
            copylen = sizeof(dev->abs_bits);
            break;
        default:
            if (!arg && len) return -14;
            return clear_user(arg, len) < 0 ? -14 : 0;
        }
    } else if ((request & 0xFF) >= 0x40 && (request & 0xFF) <= 0x7F) {
        if (!arg) return -14;
        memset(&abs, 0, sizeof(abs));
        code = (request & 0xFF) - 0x40;
        if (touchpad) {
            if (!(dev->abs_bits[code / 8] & (1 << (code % 8)))) return -22;
            flags = evdev_touch_lock_irqsave();
            if (code <= ABS_Y) {
                abs = dev->abs_info[code];
            } else if (code == ABS_MT_SLOT) {
                abs.value = (int32_t)touchpad->selected;
                abs.maximum = (int32_t)touchpad->count - 1;
            } else if (code == ABS_MT_TRACKING_ID) {
                abs.value = touchpad->slots[touchpad->selected].tracking_id;
                abs.maximum = INT32_MAX;
            } else {
                abs = dev->abs_info[code - ABS_MT_POSITION_X];
                abs.value = code == ABS_MT_POSITION_X ?
                    touchpad->slots[touchpad->selected].x :
                    touchpad->slots[touchpad->selected].y;
            }
            evdev_touch_unlock_irqrestore(flags);
        } else if (code <= ABS_Y) {
            abs = dev->abs_info[code];
        }
        return copy_to_user(arg, &abs, sizeof(abs)) < 0 ? -14 : 0;
    } else {
        return -22;
    }
    if (!arg && len) return -14;
    if (copylen > len) copylen = len;
    return copy_to_user(arg, src, copylen) < 0 ? -14 : 0;
}

static dirent_t *evdev_input_readdir(vfs_node_t *node, uint64_t index) {
    vfs_node_t *event;
    struct evdev_touchpad *touchpad;

    (void)node;
    if (index < 2) {
        event = index ? &evdev_event1 : &evdev_event0;
    } else {
        touchpad = __atomic_load_n(&evdev_touchpads, __ATOMIC_ACQUIRE);
        for (; touchpad; touchpad = touchpad->next)
            if (touchpad->node.inode == 300 + index) break;
        if (!touchpad) return NULL;
        event = &touchpad->node;
    }
    strcpy(evdev_dirent.name, vfs_node_name(event));
    evdev_dirent.inode = 300 + index;
    evdev_dirent.type = VFS_CHARDEVICE;
    return &evdev_dirent;
}

static vfs_node_t *evdev_input_finddir(vfs_node_t *node, const char *name) {
    struct evdev_touchpad *touchpad;

    (void)node;
    if (strcmp(name, "event0") == 0)
        return &evdev_event0;
    if (strcmp(name, "event1") == 0)
        return &evdev_event1;
    touchpad = __atomic_load_n(&evdev_touchpads, __ATOMIC_ACQUIRE);
    for (; touchpad; touchpad = touchpad->next)
        if (strcmp(name, vfs_node_name(&touchpad->node)) == 0)
            return &touchpad->node;
    return NULL;
}

static void evdev_device_open(vfs_node_t *node, uint64_t flags) {
    struct evdev_device *dev;
    int refs;

    (void)flags;
    dev = node->private_data;
    evdev_ensure_ring(dev);
    refs = __atomic_load_n(&node->ref_count, __ATOMIC_ACQUIRE);
    if (!dev->touchpad && refs == 2)
        dev->head = dev->tail;
}

static void evdev_device_close(vfs_node_t *node) {
    struct evdev_device *dev;
    struct input_event *ring;
    uint64_t flags;

    dev = node->private_data;
    if (current_task && evdev_grab_allowed(dev))
        __atomic_store_n(&dev->grab_pid, 0, __ATOMIC_RELEASE);
    if (!dev->touchpad) return;
    ring = NULL;
    flags = evdev_touch_lock_irqsave();
    if (__atomic_load_n(&node->ref_count, __ATOMIC_ACQUIRE) == 1) {
        ring = dev->ring;
        dev->ring = NULL;
        dev->ring_capacity = 0;
        dev->head = dev->tail = 0;
        __atomic_store_n(&dev->grab_pid, 0, __ATOMIC_RELEASE);
    }
    evdev_touch_unlock_irqrestore(flags);
    kfree(ring);
}

static int evdev_event_node_init(vfs_node_t *node, const char *name,
                                  struct evdev_device *dev) {
    node->flags = VFS_CHARDEVICE;
    if (vfs_node_set_name(node, name) < 0) return -1;
    node->mask = 0660;
    node->read = evdev_read;
    node->write = evdev_write;
    node->ioctl = evdev_ioctl;
    node->open = evdev_device_open;
    node->close = evdev_device_close;
    node->parent = &evdev_input_dir;
    node->ref_count = 1;
    node->private_data = dev;
    return 0;
}

struct evdev_device *evdev_register_touchpad(const struct input_id *id,
    const struct input_absinfo *axes, uint32_t slots, int button) {
    struct evdev_touchpad *touchpad;
    struct evdev_device *dev;
    uint64_t index;
    uint64_t required;
    uint32_t capacity;
    uint32_t i;
    char name[32];

    if (!slots || slots > INT32_MAX) return NULL;
    required = (uint64_t)slots * 12 + 25;
    capacity = EVDEV_BUF_INIT_EVENTS;
    while (capacity < required) {
        if (capacity > UINT32_MAX / 2) return NULL;
        capacity *= 2;
    }
    touchpad = kcalloc(1, sizeof(*touchpad) + slots * sizeof(*touchpad->slots));
    if (!touchpad) return NULL;
    touchpad->count = slots;
    touchpad->capacity = capacity;
    dev = &touchpad->dev;
    dev->touchpad = touchpad;
    dev->id = *id;
    strcpy(dev->name, "I2C HID Touchpad");
    set_bit(dev->ev_bits, EV_SYN);
    set_bit(dev->ev_bits, EV_KEY);
    set_bit(dev->ev_bits, EV_ABS);
    set_bit(dev->prop_bits, INPUT_PROP_POINTER);
    if (button) {
        set_bit(dev->prop_bits, INPUT_PROP_BUTTONPAD);
        set_bit(dev->key_bits, BTN_LEFT);
    }
    set_bit(dev->key_bits, BTN_TOUCH);
    for (i = 0; i < slots && i < sizeof(evdev_touch_tools) / sizeof(*evdev_touch_tools); i++)
        set_bit(dev->key_bits, evdev_touch_tools[i]);
    set_bit(dev->abs_bits, ABS_X);
    set_bit(dev->abs_bits, ABS_Y);
    set_bit(dev->abs_bits, ABS_MT_SLOT);
    set_bit(dev->abs_bits, ABS_MT_POSITION_X);
    set_bit(dev->abs_bits, ABS_MT_POSITION_Y);
    set_bit(dev->abs_bits, ABS_MT_TRACKING_ID);
    dev->abs_info[ABS_X] = axes[ABS_X];
    dev->abs_info[ABS_Y] = axes[ABS_Y];
    for (i = 0; i < slots; i++) touchpad->slots[i].tracking_id = -1;

    mutex_lock(&evdev_register_lock);
    index = evdev_touchpads ? evdev_touchpads->node.inode - 299 : 2;
    snprintf(name, sizeof(name), "event%llu", (unsigned long long)index);
    if (evdev_event_node_init(&touchpad->node, name, dev) < 0) {
        mutex_unlock(&evdev_register_lock);
        kfree(touchpad);
        return NULL;
    }
    touchpad->node.inode = 300 + index;
    touchpad->next = evdev_touchpads;
    __atomic_store_n(&evdev_touchpads, touchpad, __ATOMIC_RELEASE);
    mutex_unlock(&evdev_register_lock);
    return dev;
}

vfs_node_t *evdev_get_input_dir(void) {
    return &evdev_input_dir;
}

vfs_node_t *evdev_get_event_node(int index) {
    if (index < 0 || index > 1) return NULL;
    return index == 0 ? &evdev_event0 : &evdev_event1;
}

int evdev_is_node(const vfs_node_t *node) {
    return node && node->read == evdev_read;
}

struct evdev_device *evdev_get_kbd(void) {
    return &evdev_kbd;
}

struct evdev_device *evdev_get_mouse(void) {
    return &evdev_mouse;
}

void evdev_release_grabs(pid_t pid) {
    struct evdev_touchpad *touchpad;
    pid_t owner;

    owner = pid;
    __atomic_compare_exchange_n(&evdev_kbd.grab_pid, &owner, 0, 0,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    owner = pid;
    __atomic_compare_exchange_n(&evdev_mouse.grab_pid, &owner, 0, 0,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    touchpad = __atomic_load_n(&evdev_touchpads, __ATOMIC_ACQUIRE);
    for (; touchpad; touchpad = touchpad->next) {
        owner = pid;
        __atomic_compare_exchange_n(&touchpad->dev.grab_pid, &owner, 0, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
}

void KERNEL_INIT evdev_init(void) {
    int i;

    memset(&evdev_kbd, 0, sizeof(evdev_kbd));
    strcpy(evdev_kbd.name, KERNEL_INIT_STRING("Lebirun PS/2 Keyboard"));
    evdev_kbd.id.bustype = BUS_I8042;
    evdev_kbd.id.vendor = 0x0001;
    evdev_kbd.id.product = 0x0001;
    evdev_kbd.id.version = 0x0001;
    set_bit(evdev_kbd.ev_bits, EV_SYN);
    set_bit(evdev_kbd.ev_bits, EV_KEY);
    for (i = 0; i < 128; i++) {
        if (scancode_to_evdev[i] != KEY_RESERVED)
            set_bit(evdev_kbd.key_bits, scancode_to_evdev[i]);
    }
    set_bit(evdev_kbd.key_bits, KEY_KPENTER);
    set_bit(evdev_kbd.key_bits, KEY_RIGHTCTRL);
    set_bit(evdev_kbd.key_bits, KEY_KPSLASH);
    set_bit(evdev_kbd.key_bits, KEY_RIGHTALT);
    set_bit(evdev_kbd.key_bits, KEY_HOME);
    set_bit(evdev_kbd.key_bits, KEY_UP);
    set_bit(evdev_kbd.key_bits, KEY_PAGEUP);
    set_bit(evdev_kbd.key_bits, KEY_LEFT);
    set_bit(evdev_kbd.key_bits, KEY_RIGHT);
    set_bit(evdev_kbd.key_bits, KEY_END);
    set_bit(evdev_kbd.key_bits, KEY_DOWN);
    set_bit(evdev_kbd.key_bits, KEY_PAGEDOWN);
    set_bit(evdev_kbd.key_bits, KEY_INSERT);
    set_bit(evdev_kbd.key_bits, KEY_DELETE);

    memset(&evdev_mouse, 0, sizeof(evdev_mouse));
    strcpy(evdev_mouse.name, KERNEL_INIT_STRING("Lebirun PS/2 Mouse"));
    evdev_mouse.id.bustype = BUS_I8042;
    evdev_mouse.id.vendor = 0x0002;
    evdev_mouse.id.product = 0x0001;
    evdev_mouse.id.version = 0x0001;
    set_bit(evdev_mouse.ev_bits, EV_SYN);
    set_bit(evdev_mouse.ev_bits, EV_KEY);
    set_bit(evdev_mouse.ev_bits, EV_REL);
    set_bit(evdev_mouse.key_bits, BTN_LEFT);
    set_bit(evdev_mouse.key_bits, BTN_RIGHT);
    set_bit(evdev_mouse.key_bits, BTN_MIDDLE);
    set_bit(evdev_mouse.rel_bits, REL_X);
    set_bit(evdev_mouse.rel_bits, REL_Y);
    set_bit(evdev_mouse.rel_bits, REL_WHEEL);

    memset(&evdev_input_dir, 0, sizeof(vfs_node_t));
    evdev_input_dir.flags = VFS_DIRECTORY;
    vfs_node_set_name(&evdev_input_dir, "input");
    evdev_input_dir.mask = 0755;
    evdev_input_dir.readdir = evdev_input_readdir;
    evdev_input_dir.finddir = evdev_input_finddir;
    evdev_input_dir.ref_count = 1;

    evdev_event_node_init(&evdev_event0, "event0", &evdev_kbd);
    evdev_event_node_init(&evdev_event1, "event1", &evdev_mouse);

    keyboard_register_observer(evdev_kbd_observer);
}
