#ifndef EVDEV_H
#define EVDEV_H

#include <stdint.h>
#include <lebirun/vfs.h>
#include <lebirun/task.h>

#define EV_SYN          0x00
#define EV_KEY          0x01
#define EV_REL          0x02
#define EV_ABS          0x03
#define EV_MSC          0x04

#define SYN_REPORT      0
#define SYN_DROPPED     3

#define REL_X           0x00
#define REL_Y           0x01
#define REL_WHEEL       0x08

#define ABS_X           0x00
#define ABS_Y           0x01
#define ABS_MT_SLOT     0x2F
#define ABS_MT_POSITION_X 0x35
#define ABS_MT_POSITION_Y 0x36
#define ABS_MT_TRACKING_ID 0x39

#define INPUT_PROP_POINTER 0
#define INPUT_PROP_BUTTONPAD 2

#define BTN_LEFT        0x110
#define BTN_RIGHT       0x111
#define BTN_MIDDLE      0x112
#define BTN_SIDE        0x113
#define BTN_EXTRA       0x114
#define BTN_TOOL_FINGER 0x145
#define BTN_TOOL_QUINTTAP 0x148
#define BTN_TOUCH       0x14A
#define BTN_TOOL_DOUBLETAP 0x14D
#define BTN_TOOL_TRIPLETAP 0x14E
#define BTN_TOOL_QUADTAP 0x14F

#define KEY_RESERVED    0
#define KEY_ESC         1
#define KEY_1           2
#define KEY_2           3
#define KEY_3           4
#define KEY_4           5
#define KEY_5           6
#define KEY_6           7
#define KEY_7           8
#define KEY_8           9
#define KEY_9           10
#define KEY_0           11
#define KEY_MINUS       12
#define KEY_EQUAL       13
#define KEY_BACKSPACE   14
#define KEY_TAB         15
#define KEY_Q           16
#define KEY_W           17
#define KEY_E           18
#define KEY_R           19
#define KEY_T           20
#define KEY_Y           21
#define KEY_U           22
#define KEY_I           23
#define KEY_O           24
#define KEY_P           25
#define KEY_LEFTBRACE   26
#define KEY_RIGHTBRACE  27
#define KEY_ENTER       28
#define KEY_LEFTCTRL    29
#define KEY_A           30
#define KEY_S           31
#define KEY_D           32
#define KEY_F           33
#define KEY_G           34
#define KEY_H           35
#define KEY_J           36
#define KEY_K           37
#define KEY_L           38
#define KEY_SEMICOLON   39
#define KEY_APOSTROPHE  40
#define KEY_GRAVE       41
#define KEY_LEFTSHIFT   42
#define KEY_BACKSLASH   43
#define KEY_Z           44
#define KEY_X           45
#define KEY_C           46
#define KEY_V           47
#define KEY_B           48
#define KEY_N           49
#define KEY_M           50
#define KEY_COMMA       51
#define KEY_DOT         52
#define KEY_SLASH       53
#define KEY_RIGHTSHIFT  54
#define KEY_KPASTERISK  55
#define KEY_LEFTALT     56
#define KEY_SPACE       57
#define KEY_CAPSLOCK    58
#define KEY_F1          59
#define KEY_F2          60
#define KEY_F3          61
#define KEY_F4          62
#define KEY_F5          63
#define KEY_F6          64
#define KEY_F7          65
#define KEY_F8          66
#define KEY_F9          67
#define KEY_F10         68
#define KEY_NUMLOCK     69
#define KEY_SCROLLLOCK  70
#define KEY_KP7         71
#define KEY_KP8         72
#define KEY_KP9         73
#define KEY_KPMINUS     74
#define KEY_KP4         75
#define KEY_KP5         76
#define KEY_KP6         77
#define KEY_KPPLUS      78
#define KEY_KP1         79
#define KEY_KP2         80
#define KEY_KP3         81
#define KEY_KP0         82
#define KEY_KPDOT       83
#define KEY_F11         87
#define KEY_F12         88
#define KEY_KPENTER     96
#define KEY_RIGHTCTRL   97
#define KEY_KPSLASH     98
#define KEY_RIGHTALT    100
#define KEY_HOME        102
#define KEY_UP          103
#define KEY_PAGEUP      104
#define KEY_LEFT        105
#define KEY_RIGHT       106
#define KEY_END         107
#define KEY_DOWN        108
#define KEY_PAGEDOWN    109
#define KEY_INSERT      110
#define KEY_DELETE      111
#define KEY_PAUSE       119
#define KEY_MAX         0x2FF

#define BUS_I8042       0x11
#define BUS_I2C         0x18

#define EVIOCGVERSION   0x80044501
#define EVIOCGID        0x80084502
#define EVIOCGNAME(len) (0x80004506 | ((len) << 16))
#define EVIOCGBIT(ev,len) (0x80004520 | (ev) | ((len) << 16))
#define EVIOCGABS(abs)  (0x80184540 | (abs))
#define EVIOCGPROP(len) (0x80004509 | ((len) << 16))
#define EVIOCGKEY(len)  (0x80004518 | ((len) << 16))
#define EVIOCGRAB       0x40044590

#define EVIOCGBIT_BASE  0x80004520
#define EVIOCGNAME_BASE 0x80004506
#define EVIOCGPROP_BASE 0x80004509
#define EVIOCGKEY_BASE  0x80004518
#define EVIOCGABS_BASE  0x80184540
#define EVIOCGMTSLOTS_BASE 0x8000450A

struct input_event {
    uint64_t tv_sec;
    uint64_t tv_usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};

struct input_id {
    uint16_t bustype;
    uint16_t vendor;
    uint16_t product;
    uint16_t version;
};

struct input_absinfo {
    int32_t value;
    int32_t minimum;
    int32_t maximum;
    int32_t fuzz;
    int32_t flat;
    int32_t resolution;
};

#define EVDEV_BUF_INIT_EVENTS 64

struct evdev_touchpad;

struct evdev_touch_contact {
    uint32_t id;
    int32_t x;
    int32_t y;
    uint8_t tip;
};

struct evdev_device {
    struct input_event *ring;
    uint32_t ring_capacity;
    uint64_t sequence;
    struct input_id id;
    char name[64];
    uint8_t ev_bits[4];
    uint8_t key_bits[(KEY_MAX + 7) / 8];
    uint8_t rel_bits[4];
    uint8_t abs_bits[8];
    uint8_t prop_bits[4];
    uint8_t key_state[(KEY_MAX + 7) / 8];
    struct input_absinfo abs_info[2];
    pid_t grab_pid;
    struct evdev_touchpad *touchpad;
};

void evdev_init(void);
void evdev_push_event(struct evdev_device *dev, uint16_t type, uint16_t code, int32_t value);
void evdev_push_sync(struct evdev_device *dev);
int evdev_open_cursor(vfs_node_t *node, uint64_t *cursor);
int evdev_fd_has_data(task_fd_t *entry);
uint64_t evdev_node_sequence(vfs_node_t *node);
void evdev_release_grabs(pid_t pid);

struct evdev_device *evdev_get_kbd(void);
struct evdev_device *evdev_get_mouse(void);
void evdev_mouse_set_abs(int32_t max);
void evdev_mouse_packet(uint8_t buttons, int dx, int dy, int8_t wheel);
struct evdev_device *evdev_register_touchpad(const struct input_id *id,
    const struct input_absinfo *axes, uint32_t slots, int button);
int evdev_touchpad_frame(struct evdev_device *dev,
    const struct evdev_touch_contact *contacts, uint32_t count, int button);

vfs_node_t *evdev_get_input_dir(void);
vfs_node_t *evdev_get_event_node(int index);
int evdev_is_node(const vfs_node_t *node);

int evdev_read(int fd, uint64_t identity, uint8_t *buffer, size_t size,
               int nonblocking);
uint64_t evdev_write(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer);
int evdev_ioctl(vfs_node_t *node, unsigned long request, void *arg);

#endif
