#include <lebirun/io.h>
#include <lebirun/mouse.h>
#include <lebirun/evdev.h>
#include <lebirun/idt.h>
#include <lebirun/task.h>
#include <lebirun/mem_map.h>
#include <lebirun/spinlock.h>
#include <lebirun/vring.h>

#define PS2_DATA_PORT    0x60
#define PS2_STATUS_PORT  0x64
#define PS2_CMD_PORT     0x64

#define MOUSE_IRQ        12
#define MOUSE_RING_INITIAL 16

static uint8_t mouse_cycle = 0;
static int8_t mouse_bytes[4];
static uint32_t mouse_packet_size = 3;
static uint8_t mouse_device_id;
static uint8_t *ring_buffer;
static volatile uint32_t ring_head = 0;
static volatile uint32_t ring_tail = 0;
static uint32_t ring_capacity;
static unsigned int mouse_readers;
static spinlock_t mouse_lock = {0};
int (*mouse_usb_recent)(void);

static uint64_t mouse_irqsave(void) {
    uint64_t flags;

    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void mouse_irqrestore(uint64_t flags) {
    if (flags & (1ULL << 9)) __asm__ volatile("sti" ::: "memory");
}

static uint32_t mouse_ring_used(void) {
    if (ring_head >= ring_tail) return ring_head - ring_tail;
    return ring_capacity - ring_tail + ring_head;
}

static int mouse_reserve_ring(uint32_t additional) {
    uint8_t *new_ring;
    uint32_t used;
    uint32_t new_capacity;
    uint32_t i;

    used = ring_buffer ? mouse_ring_used() : 0;
    new_capacity = ring_capacity;
    if (new_capacity == 0) new_capacity = MOUSE_RING_INITIAL;
    while ((uint64_t)used + additional + 1 > new_capacity) {
        if (new_capacity > UINT32_MAX / 2) return 0;
        new_capacity *= 2;
    }
    if (ring_buffer && new_capacity == ring_capacity) return 1;
    new_ring = (uint8_t *)kmalloc(new_capacity);
    if (!new_ring) return 0;
    for (i = 0; i < used; i++) {
        new_ring[i] = ring_buffer[(ring_tail + i) % ring_capacity];
    }
    kfree(ring_buffer);
    ring_buffer = new_ring;
    ring_capacity = new_capacity;
    ring_tail = 0;
    ring_head = used;
    return 1;
}

static int KERNEL_INIT ps2_wait_input(void) {
    int timeout = 100000;
    while (timeout--) {
        if ((inb(PS2_STATUS_PORT) & 0x02) == 0)
            return 0;
    }
    return -1;
}

static int KERNEL_INIT ps2_wait_output(void) {
    int timeout = 100000;
    while (timeout--) {
        if (inb(PS2_STATUS_PORT) & 0x01)
            return 0;
    }
    return -1;
}

static void KERNEL_INIT ps2_ctl(uint8_t cmd) {
    if (ps2_wait_input() == 0) outb(PS2_CMD_PORT, cmd);
}

static void KERNEL_INIT ps2_write_config(uint8_t config) {
    ps2_ctl(0x60);
    if (ps2_wait_input() == 0) outb(PS2_DATA_PORT, config);
}

static int KERNEL_INIT ps2_mouse_cmd(uint8_t data) {
    ps2_ctl(0xD4);
    if (ps2_wait_input() < 0) return -1;
    outb(PS2_DATA_PORT, data);
    if (ps2_wait_output() < 0) return -1;
    return inb(PS2_DATA_PORT);
}

static void ring_put(uint8_t byte) {
    if (!ring_buffer)
        return;
    ring_buffer[ring_head] = byte;
    ring_head = (ring_head + 1) % ring_capacity;
}

void mouse_inject_packet(uint8_t buttons, int8_t dx, int8_t dy, int8_t z,
                         int has_z) {
    uint64_t flags;
    int queued;

    flags = mouse_irqsave();
    spin_lock(&mouse_lock);
    queued = mouse_readers && mouse_reserve_ring(mouse_packet_size);
    if (queued) {
        ring_put(buttons);
        ring_put((uint8_t)dx);
        ring_put((uint8_t)dy);
        if (mouse_packet_size == 4)
            ring_put((uint8_t)(has_z ? z : 0));
    }
    spin_unlock(&mouse_lock);
    mouse_irqrestore(flags);

    if (queued) descriptor_ready_notify_irq();
}

void mouse_handler(registers_t *regs) {
    uint8_t status;
    uint8_t data;
    int complete;
    uint8_t buttons;
    int8_t wheel;
    int dx, dy, cx, cy;

    (void)regs;

    status = inb(PS2_STATUS_PORT);
    if ((status & 0x21) != 0x21)
        return;

    data = inb(PS2_DATA_PORT);

    if (mouse_usb_recent && mouse_usb_recent()) {
        mouse_cycle = 0;
        return;
    }

    complete = 0;
    switch (mouse_cycle) {
    case 0:
        if (data & 0x08) {
            mouse_bytes[0] = (int8_t)data;
            mouse_cycle = 1;
        }
        break;
    case 1:
        mouse_bytes[1] = (int8_t)data;
        mouse_cycle = 2;
        break;
    case 2:
        mouse_bytes[2] = (int8_t)data;
        if (mouse_packet_size == 4)
            mouse_cycle = 3;
        else {
            mouse_cycle = 0;
            complete = 1;
        }
        break;
    case 3:
        mouse_bytes[3] = (int8_t)data;
        mouse_cycle = 0;
        complete = 1;
        break;
    }

    if (!complete) return;
    buttons = (uint8_t)(mouse_bytes[0] & 0x07);
    if (mouse_device_id == 4) buttons |= ((uint8_t)mouse_bytes[3] & 0x30) >> 1;
    dx = (uint8_t)mouse_bytes[1] - ((mouse_bytes[0] & 0x10) ? 256 : 0);
    dy = (uint8_t)mouse_bytes[2] - ((mouse_bytes[0] & 0x20) ? 256 : 0);
    wheel = mouse_packet_size == 4 ? mouse_bytes[3] & 0x0F : 0;
    if (wheel & 0x08) wheel -= 16;
    evdev_mouse_packet(buttons, dx, dy, wheel);
    do {
        cx = dx > 127 ? 127 : dx < -128 ? -128 : dx;
        cy = dy > 127 ? 127 : dy < -128 ? -128 : dy;
        mouse_inject_packet(buttons, cx, cy, wheel, mouse_packet_size == 4);
        wheel = 0;
        dx -= cx;
        dy -= cy;
    } while (dx || dy);
}

void mouse_open(void) {
    uint64_t flags;

    flags = mouse_irqsave();
    spin_lock(&mouse_lock);
    mouse_readers++;
    spin_unlock(&mouse_lock);
    mouse_irqrestore(flags);
}

void mouse_close(void) {
    uint64_t flags;
    uint8_t *released;

    released = NULL;
    flags = mouse_irqsave();
    spin_lock(&mouse_lock);
    if (mouse_readers && --mouse_readers == 0) {
        released = ring_buffer;
        ring_buffer = NULL;
        ring_head = ring_tail = ring_capacity = 0;
    }
    spin_unlock(&mouse_lock);
    mouse_irqrestore(flags);
    kfree(released);
}

int mouse_has_data(void) {
    uint64_t flags;
    int result;

    flags = mouse_irqsave();
    spin_lock(&mouse_lock);
    result = ring_head != ring_tail;
    spin_unlock(&mouse_lock);
    mouse_irqrestore(flags);
    return result;
}

int mouse_read(uint8_t *buf, uint32_t count) {
    uint32_t i;
    uint64_t flags;

    i = 0;
    flags = mouse_irqsave();
    spin_lock(&mouse_lock);
    while (i < count && ring_head != ring_tail) {
        buf[i] = ring_buffer[ring_tail];
        ring_tail = (ring_tail + 1) % ring_capacity;
        i++;
    }
    spin_unlock(&mouse_lock);
    mouse_irqrestore(flags);
    return (int)i;
}

uint32_t mouse_get_packet_size(void) {
    return mouse_packet_size;
}

void KERNEL_INIT mouse_init(void) {
    uint64_t flags;
    uint8_t config;
    uint8_t device_id;

    ring_head = 0;
    ring_tail = 0;
    ring_buffer = NULL;
    ring_capacity = 0;
    mouse_cycle = 0;
    mouse_packet_size = 3;
    mouse_device_id = 0;

    flags = mouse_irqsave();
    if (inb(PS2_STATUS_PORT) == 0xFF) {
        mouse_irqrestore(flags);
        return;
    }
    ps2_ctl(0xA8);
    config = 0x47;
    ps2_ctl(0x20);
    if (ps2_wait_output() == 0)
        config = inb(PS2_DATA_PORT);
    config |= 0x02;
    config &= ~0x20;
    ps2_write_config(config);

    if (ps2_mouse_cmd(0xF6) < 0) {
        ps2_ctl(0xA7);
        ps2_write_config((uint8_t)((config & ~0x02) | 0x20));
        mouse_irqrestore(flags);
        return;
    }
    ps2_mouse_cmd(0xF3);
    ps2_mouse_cmd(200);
    ps2_mouse_cmd(0xF3);
    ps2_mouse_cmd(100);
    ps2_mouse_cmd(0xF3);
    ps2_mouse_cmd(80);
    if (ps2_mouse_cmd(0xF2) == 0xFA && ps2_wait_output() == 0) {
        device_id = inb(PS2_DATA_PORT);
        if (device_id == 3 || device_id == 4) {
            mouse_device_id = device_id;
            mouse_packet_size = 4;
        }
    }
    ps2_mouse_cmd(0xF4);
    mouse_irqrestore(flags);

    irq_register_handler(MOUSE_IRQ, mouse_handler);
    irq_unmask(2);
    irq_unmask(MOUSE_IRQ);
}
