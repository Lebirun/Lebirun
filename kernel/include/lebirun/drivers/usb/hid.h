#ifndef USB_HID_H
#define USB_HID_H

#include <stdint.h>

typedef struct {
    uint8_t mods;
    uint8_t keys[6];
    uint8_t rpt;
    uint64_t rpt_due;
} usb_hid_kbd_state_t;

void usb_hid_kbd_report(usb_hid_kbd_state_t *st, uint8_t *report);
void usb_hid_kbd_repeat_one(usb_hid_kbd_state_t *st);
int usb_hid_kbd_recent(void);
void usb_hid_mouse_report(uint8_t *report, uint64_t length);
int usb_hid_mouse_recent(void);
typedef struct {
    uint8_t buttons;
    int32_t x, y;
    uint64_t width, height;
} usb_hid_mouse_abs_state_t;

void usb_hid_mouse_abs_report(usb_hid_mouse_abs_state_t *state, uint8_t *r,
                              uint16_t x_off, uint8_t x_len,
                               uint16_t y_off, uint8_t y_len, uint32_t max);

#endif
