#include <string.h>

#include <lebirun/drivers/usb/hid.h>
#include <lebirun/evdev.h>
#include <lebirun/keyboard.h>
#include <lebirun/mem_map.h>
#include <lebirun/mouse.h>
#include <lebirun/timekeeping.h>

#include "host.h"

static uint8_t scan_codes[16];
static unsigned scans;
static unsigned irq_notifications;
static uint64_t clock_ns = 1000000000;
volatile uint64_t tick_count;
uint64_t pit_freq = 1000;
int (*keyboard_usb_recent)(void);

int tsc_available(void)
{
    return 1;
}

uint64_t tsc_get_ns(void)
{
    return clock_ns;
}

uint64_t timekeeping_monotonic_ns(void)
{
    return clock_ns;
}

void smp_tlb_flush_poll(void)
{
    assert(0);
}

void keyboard_feed_ps2(uint8_t code)
{
    assert(scans < sizeof(scan_codes));
    scan_codes[scans++] = code;
}

void descriptor_ready_notify_irq(void)
{
    irq_notifications++;
}

static void test_usb_keyboard_reports_transitions_and_repeat(void)
{
    usb_hid_kbd_state_t state = {0};
    uint8_t report[8] = {0x10, 0, 0x04};
    uint8_t rollover[8] = {0, 0, 1, 1, 1, 1, 1, 1};
    const uint8_t expected[] = {0xe0, 0x1d, 0x1e, 0xe0, 0x9d, 0x1e, 0x9e};

    usb_hid_kbd_report(&state, report);
    assert(keyboard_usb_recent == usb_hid_kbd_recent && usb_hid_kbd_recent());
    usb_hid_kbd_report(&state, report);
    assert(scans == 3 && state.rpt_due == clock_ns + 500000000);
    usb_hid_kbd_report(&state, rollover);
    assert(scans == 5 && !state.mods && state.rpt == 0x04);
    assert(state.rpt_due == clock_ns + 500000000);
    clock_ns = state.rpt_due - 1;
    usb_hid_kbd_repeat_one(&state);
    assert(scans == 5 && !usb_hid_kbd_recent());
    clock_ns++;
    usb_hid_kbd_repeat_one(&state);
    assert(scans == 6 && usb_hid_kbd_recent());
    memset(report, 0, sizeof(report));
    usb_hid_kbd_report(&state, report);
    assert(scans == sizeof(expected) && memcmp(scan_codes, expected, sizeof(expected)) == 0);
    assert(!state.rpt);
}

static void test_usb_mouse_reports_feed_both_kernel_interfaces(void)
{
    struct evdev_device *device = evdev_get_mouse();
    vfs_node_t node = {.private_data = device};
    uint8_t report[] = {1, 4, (uint8_t)-3, (uint8_t)-1};
    uint8_t packet[3];
    uint64_t cursor;

    assert(evdev_open_cursor(&node, &cursor) == 0 && cursor == 0);
    mouse_open();
    usb_hid_mouse_report(report, 2);
    assert(!mouse_has_data() && !evdev_node_sequence(&node));
    usb_hid_mouse_report(report, sizeof(report));
    assert(mouse_has_data() && usb_hid_mouse_recent() && mouse_get_packet_size() == 3);
    assert(mouse_read(packet, 1) == 1 && packet[0] == 1);
    assert(mouse_read(packet + 1, 2) == 2 && packet[1] == 4 && packet[2] == 3);
    assert(!mouse_has_data() && irq_notifications == 2);
    assert(evdev_node_sequence(&node) == 5);
    assert(device->ring[0].type == EV_REL && device->ring[0].code == REL_X && device->ring[0].value == 4);
    assert(device->ring[1].code == REL_Y && device->ring[1].value == -3);
    assert(device->ring[2].code == REL_WHEEL && device->ring[2].value == 1);
    assert(device->ring[3].type == EV_KEY && device->ring[3].code == BTN_LEFT && device->ring[3].value == 1);
    assert(device->ring[4].type == EV_SYN && device->ring[4].code == SYN_REPORT);
    assert(device->ring[4].tv_sec == 1 && device->ring[4].tv_usec == 500000);
    mouse_close();
    usb_hid_mouse_report(report, sizeof(report));
    assert(!mouse_has_data());
    kfree(device->ring);
    device->ring = NULL;
}

int main(void)
{
    RUN(test_usb_keyboard_reports_transitions_and_repeat);
    RUN(test_usb_mouse_reports_feed_both_kernel_interfaces);
    return 0;
}
