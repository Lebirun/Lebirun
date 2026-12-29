#include <stdint.h>
#include <lebirun/drivers/usb/hid.h>
#include <lebirun/mouse.h>
#include <lebirun/evdev.h>
#include <lebirun/framebuffer.h>
#include <lebirun/pit.h>
#include <lebirun/timekeeping.h>

extern volatile uint64_t tick_count;
extern uint64_t pit_freq;

static uint64_t hid_mouse_now_ns(void) {
    if (tsc_available()) return tsc_get_ns();
    return tick_count * (1000000000ULL / (pit_freq ? pit_freq : 1));
}

static uint64_t hid_mouse_last_ns;

int usb_hid_mouse_recent(void) {
    uint64_t now;

    if (!hid_mouse_last_ns) return 0;
    now = hid_mouse_now_ns();
    if (now < hid_mouse_last_ns) return 1;
    return now - hid_mouse_last_ns < 250000000ULL;
}

void usb_hid_mouse_report(uint8_t *r, uint64_t length) {
    uint8_t buttons;
    int8_t dx;
    int dy;
    int8_t z;

    if (length < 3) return;
    hid_mouse_last_ns = hid_mouse_now_ns();
    mouse_usb_recent = usb_hid_mouse_recent;
    buttons = (uint8_t)(r[0] & 0x07);
    dx = (int8_t)r[1];
    dy = -(int)(int8_t)r[2];
    z = length >= 4 ? (int8_t)r[3] : 0;
    mouse_inject_packet(buttons, dx, dy == 128 ? 127 : dy, z, length >= 4);
    if (dy == 128) mouse_inject_packet(buttons, 0, 1, 0, length >= 4);
    evdev_mouse_packet(buttons, dx, dy, z);
}

static uint32_t hid_abs_field(uint8_t *r, uint16_t off, uint8_t len) {
    uint64_t v;
    uint8_t i;

    v = 0;
    for (i = 0; i < len; i++) {
        if ((r[(off + i) / 8] >> ((off + i) % 8)) & 1)
            v |= (1ULL << i);
    }
    return (uint32_t)v;
}

static void hid_mouse_inject_delta(uint8_t buttons, int32_t dx, int32_t dy) {
    int32_t cx;
    int32_t cy;

    do {
        cx = dx > 127 ? 127 : (dx < -127 ? -127 : dx);
        cy = dy > 127 ? 127 : (dy < -127 ? -127 : dy);
        dx -= cx;
        dy -= cy;
        mouse_inject_packet(buttons, (int8_t)cx, (int8_t)-cy, 0,
                            mouse_get_packet_size() == 4);
    } while (dx || dy);
}

void usb_hid_mouse_abs_report(usb_hid_mouse_abs_state_t *state, uint8_t *r,
                              uint16_t x_off, uint8_t x_len,
                              uint16_t y_off, uint8_t y_len, uint32_t max) {
    struct evdev_device *dev;
    framebuffer_t *fb;
    uint32_t x;
    uint32_t y;
    uint8_t buttons;
    uint8_t changed;
    int32_t px;
    int32_t py;
    int32_t dx;
    int32_t dy;

    if (!r || !x_len || !y_len || x_len > 32 || y_len > 32 || !max) return;
    hid_mouse_last_ns = hid_mouse_now_ns();
    mouse_usb_recent = usb_hid_mouse_recent;
    dev = evdev_get_mouse();
    if (!dev) return;
    evdev_mouse_set_abs((int32_t)max);
    x = hid_abs_field(r, x_off, x_len);
    y = hid_abs_field(r, y_off, y_len);
    if (x > max) x = max;
    if (y > max) y = max;
    buttons = (uint8_t)(r[0] & 0x07);
    changed = (uint8_t)(buttons ^ state->buttons);
    if (changed & 0x01)
        evdev_push_event(dev, EV_KEY, BTN_LEFT, (buttons & 0x01) ? 1 : 0);
    if (changed & 0x02)
        evdev_push_event(dev, EV_KEY, BTN_RIGHT, (buttons & 0x02) ? 1 : 0);
    if (changed & 0x04)
        evdev_push_event(dev, EV_KEY, BTN_MIDDLE, (buttons & 0x04) ? 1 : 0);
    state->buttons = buttons;
    evdev_push_event(dev, EV_ABS, ABS_X, (int32_t)x);
    evdev_push_event(dev, EV_ABS, ABS_Y, (int32_t)y);
    evdev_push_sync(dev);
    fb = fb_get();
    if (!fb || fb->width < 2 || fb->height < 2) return;
    px = (int32_t)((uint64_t)x * (fb->width - 1) / max);
    py = (int32_t)((uint64_t)y * (fb->height - 1) / max);
    if (fb->width != state->width || fb->height != state->height) {
        hid_mouse_inject_delta(buttons, -8191, -8191);
        state->x = 0;
        state->y = 0;
        state->width = fb->width;
        state->height = fb->height;
    }
    if ((px == 0 || px == (int32_t)fb->width - 1) && state->x != px) {
        hid_mouse_inject_delta(buttons, px == 0 ? -8191 : 8191, 0);
        state->x = px;
    }
    if ((py == 0 || py == (int32_t)fb->height - 1) && state->y != py) {
        hid_mouse_inject_delta(buttons, 0, py == 0 ? -8191 : 8191);
        state->y = py;
    }
    dx = px - state->x;
    dy = py - state->y;
    state->x = px;
    state->y = py;
    if (dx || dy || changed) hid_mouse_inject_delta(buttons, dx, dy);
}
