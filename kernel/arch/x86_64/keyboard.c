#include <lebirun/io.h>
#include <lebirun/tty.h>
#include <lebirun/keyboard.h>
#if CONFIG_DRIVER_PS2_MOUSE
#include <lebirun/mouse.h>
#endif
#include <lebirun/task.h>
#include <lebirun/spinlock.h>
#include <lebirun/console.h>
#include <lebirun/cmdline.h>
#include <lebirun/mem_map.h>
#include <lebirun/vring.h>
#include <lebirun/vfs.h>
#include <lebirun/power.h>
#include <lebirun/panic.h>
#include <string.h>
#include <stdio.h>

volatile int sysrq_sync_pending;
static int sysrq_armed;

extern volatile uint64_t tick_count;
extern uint64_t pit_freq;

static void sysrq_emit(const char *s, int fb_ok) {
    size_t len;
    int cur;

    len = strlen(s);
    serial_write_direct(s, len);
    if (!fb_ok) return;
    cur = console_is_initialized() ? console_get_current() : 0;
    if (cur >= 0) console_write_to_fb_only(cur, s, len);
}

void sysrq_handle_key(char c, int from_irq) {
    char line[160];
    task_t *t;
    char st;

    if (c == 'h' || c == 'H' || c == '?') {
        sysrq_emit("SysRq: h help s sync u sync b reboot o off c crash e term i kill f oom m mem t tasks w blocked\n", 1);
        return;
    }
    if (c == 's' || c == 'S' || c == 'u' || c == 'U') {
        if (from_irq) {
            sysrq_sync_pending = 1;
            sysrq_emit("SysRq: sync scheduled\n", 1);
        } else {
            vfs_sync_all(0);
            sysrq_emit("SysRq: emergency sync done\n", 1);
        }
        return;
    }
    if (c == 'b' || c == 'B') {
        sysrq_emit("SysRq: rebooting\n", 1);
        if (from_irq) {
            __asm__ volatile ("cli");
            outb(0x64, 0xFE);
            outb(0x0CF9, 0x06);
            for (;;) __asm__ volatile ("hlt");
        }
        power_reboot();
        return;
    }
    if (c == 'o' || c == 'O') {
        sysrq_emit("SysRq: powering off\n", 1);
        if (from_irq) {
            __asm__ volatile ("cli");
            outw(0x604, 0x2000);
            outw(0xB004, 0x2000);
            outw(0x4004, 0x3400);
            for (;;) __asm__ volatile ("hlt");
        }
        power_shutdown();
        return;
    }
    if (c == 'c' || c == 'C') {
        sysrq_emit("SysRq: crashing\n", 1);
        kernel_panic("SysRq: crash requested", NULL);
        return;
    }
    if (c == 'e' || c == 'E' || c == 'i' || c == 'I') {
        pid_t last;
        pid_t next;
        task_t *target;
        int sig;

        sig = (c == 'e' || c == 'E') ? 15 : 9;
        sysrq_emit(sig == 15 ? "SysRq: terminating all tasks\n" :
                               "SysRq: killing all tasks\n", 1);
        last = 0;
        for (;;) {
            next = 0;
            lock_scheduler();
            t = all_tasks_head;
            while (t) {
                uint64_t address = (uint64_t)t;
                if (address < KERNEL_VMA) break;
                if ((address & 0xFFFF0000u) == 0xFEFE0000u) break;
                if (t->pid > last && t->pid != 1 && t->is_user &&
                    (next == 0 || t->pid < next)) next = t->pid;
                t = t->all_next;
            }
            unlock_scheduler();
            if (next <= 0) break;
            last = next;
            target = task_find(next);
            if (target) deliver_signal_to_task(target, sig);
        }
        return;
    }
    if (c == 'f' || c == 'F') {
        int victim;

        victim = task_oom_kill_one();
        snprintf(line, sizeof(line), "SysRq oom: killed %d\n", victim);
        sysrq_emit(line, 1);
        return;
    }
    if (c == 'm' || c == 'M') {
        snprintf(line, sizeof(line),
                 "SysRq mem: total %lu kB free %lu kB uptime %lu s\n",
                 pfa_get_total_ram_kb(), pfa_count_free() * 4,
                 pit_freq ? tick_count / pit_freq : 0);
        sysrq_emit(line, 1);
        return;
    }
    if (c == 't' || c == 'T' || c == 'w' || c == 'W') {
        int cur;

        cur = from_irq ? -1 :
              (console_is_initialized() ? console_get_current() : 0);
        lock_scheduler();
        t = all_tasks_head;
        while (t) {
            if ((c == 'w' || c == 'W') && t->state != TASK_BLOCKED) {
                t = t->all_next;
                continue;
            }
            st = (t->state == TASK_RUNNING || t->state == TASK_READY) ? 'R' :
                 t->state == TASK_BLOCKED ? 'S' :
                 t->state == TASK_STOPPED ? 'T' :
                 t->state == TASK_DEAD ? 'Z' : '?';
            snprintf(line, sizeof(line), "%d %c %s\n", t->pid, st,
                     t->name[0] ? t->name : "?");
            serial_write_direct(line, strlen(line));
            if (cur >= 0)
                console_write_to_fb_only(cur, line, strlen(line));
            t = t->all_next;
        }
        unlock_scheduler();
        return;
    }
    snprintf(line, sizeof(line), "SysRq: unknown key '%c' (h for help)\n", c);
    sysrq_emit(line, 1);
}

#define KEYBOARD_BUFFER_INITIAL 8

typedef struct {
    char *buffer;
    unsigned int capacity;
    volatile unsigned int head;
    volatile unsigned int tail;
    volatile int sigint_pending;
} kbd_console_t;

static kbd_console_t *kbd_consoles;
static int kbd_num_consoles;
static int kbd_ps2_present;
static int kbd_irq_state;
static int sigint_dispatch_pending;

static bool left_shift_pressed = false;
static bool right_shift_pressed = false;
static uint8_t ctrl_pressed;
static uint8_t alt_pressed;
static unsigned int pause_prefix;
static bool caps_lock = false;
static bool caps_pressed;
static bool e0_prefix = false;

static keyboard_observer_t kbd_observer = NULL;
int (*keyboard_usb_recent)(void);

extern void serial_write_direct(const char *buf, size_t len);

int keyboard_get_modifier_state(void) {
    int state = 0;
    if (ctrl_pressed) state |= 1;
    if (alt_pressed) state |= 2;
    if (left_shift_pressed || right_shift_pressed) state |= 4;
    return state;
}

void keyboard_register_observer(keyboard_observer_t observer) {
    kbd_observer = observer;
}

void keyboard_unregister_observer(void) {
    kbd_observer = NULL;
}

#define SCANCODE_CTRL  0x1D
#define SCANCODE_ALT   0x38
#define SCANCODE_CAPS  0x3A

#define SCANCODE_LSHIFT 0x2A
#define SCANCODE_RSHIFT 0x36
#define SCANCODE_C      0x2E
#define SCANCODE_Z      0x2C

static const char qwerty_lowercase[128] = {
    0,   27,  '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b', '\t',
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\r', 0,   'a', 's',
    'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'','`', 0,  '\\', 'z', 'x', 'c', 'v',
    'b', 'n', 'm', ',', '.', '/', 0,   '*', 0,   ' ', 0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   '-', 0,   0,   0,   '+', 0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0
};

static const char qwerty_uppercase[128] = {
    0,   27,  '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b', '\t',
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\r', 0,   'A', 'S',
    'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0,   '|', 'Z', 'X', 'C', 'V',
    'B', 'N', 'M', '<', '>', '?', 0,   '*', 0,   ' ', 0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   '-', 0,   0,   0,   '+', 0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0
};

static inline bool shift_is_down(void) {
    return left_shift_pressed || right_shift_pressed;
}

static inline bool is_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static inline char apply_caps_shift(char c, bool shift) {
    if (c >= 'a' && c <= 'z' && caps_lock != shift)
        return (char)(c - 'a' + 'A');
    return c;
}

static int buffer_grow(kbd_console_t *console) {
    char *grown;
    unsigned int old_capacity;
    unsigned int new_capacity;
    unsigned int count;
    unsigned int i;

    old_capacity = console->capacity;
    if (old_capacity == 0) {
        new_capacity = KEYBOARD_BUFFER_INITIAL;
    } else {
        if (old_capacity > UINT32_MAX / 2) return 0;
        new_capacity = old_capacity * 2;
    }
    grown = (char *)kmalloc(new_capacity);
    if (!grown) return 0;
    count = 0;
    if (console->buffer && old_capacity != 0) {
        i = console->tail;
        while (i != console->head) {
            grown[count++] = console->buffer[i];
            i = (i + 1) % old_capacity;
        }
    }
    kfree(console->buffer);
    console->buffer = grown;
    console->capacity = new_capacity;
    console->tail = 0;
    console->head = count;
    return 1;
}

static spinlock_t keyboard_input_lock;

static uint64_t keyboard_lock_input(void) {
    uint64_t flags;

    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    spin_lock(&keyboard_input_lock);
    return flags;
}

static void keyboard_unlock_input(uint64_t flags) {
    spin_unlock(&keyboard_input_lock);
    if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
}

static void buffer_put(char c) {
    kbd_console_t *console;
    int cur;
    unsigned int next;
    uint64_t flags;

    if (!kbd_consoles) return;
    cur = console_is_initialized() ? console_get_current() : 0;
    if (cur < 0 || cur >= kbd_num_consoles) return;
    console = &kbd_consoles[cur];
    flags = keyboard_lock_input();
    if (!console->buffer && !buffer_grow(console)) goto out;
    next = (console->head + 1) % console->capacity;
    if (next == console->tail) {
        if (!buffer_grow(console)) goto out;
        next = (console->head + 1) % console->capacity;
    }
    console->buffer[console->head] = c;
    console->head = next;
out:
    keyboard_unlock_input(flags);
}

static void buffer_put_seq(const char *seq, int len) {
    int i;
    for (i = 0; i < len; i++) {
        buffer_put(seq[i]);
    }
}

int keyboard_has_data(void) {
    int cur = console_is_initialized() ? console_get_current() : 0;
    return keyboard_has_data_for(cur);
}

int keyboard_getchar_nb(void) {
    int cur = console_is_initialized() ? console_get_current() : 0;
    return keyboard_getchar_nb_for(cur);
}

int keyboard_has_data_for(int console_id) {
    return keyboard_pending_bytes_for(console_id) != 0;
}

int keyboard_pending_bytes_for(int console_id) {
    kbd_console_t *console;
    uint64_t flags;
    unsigned int count;

    if (!kbd_consoles || console_id < 0 ||
        console_id >= kbd_num_consoles) return 0;
    flags = keyboard_lock_input();
    console = &kbd_consoles[console_id];
    if (console->head >= console->tail) count = console->head - console->tail;
    else count = console->capacity - console->tail + console->head;
    keyboard_unlock_input(flags);
    return count;
}

int keyboard_scan_for(int console_id, int (*match)(int, void *), void *context) {
    kbd_console_t *console;
    unsigned int index;
    uint64_t flags;
    int found;

    if (!kbd_consoles || console_id < 0 ||
        console_id >= kbd_num_consoles) return 0;
    console = &kbd_consoles[console_id];
    flags = keyboard_lock_input();
    for (index = console->tail; index != console->head;
         index = (index + 1) % console->capacity) {
        if (match((unsigned char)console->buffer[index], context)) break;
    }
    found = index != console->head;
    keyboard_unlock_input(flags);
    return found;
}

int keyboard_getchar_nb_for(int console_id) {
    kbd_console_t *console;
    uint64_t flags;
    int c;

    if (!kbd_consoles || console_id < 0 ||
        console_id >= kbd_num_consoles) return -1;
    console = &kbd_consoles[console_id];
    flags = keyboard_lock_input();
    c = -1;
    if (console->head != console->tail) {
        c = (unsigned char)console->buffer[console->tail];
        console->tail = (console->tail + 1) % console->capacity;
    }
    keyboard_unlock_input(flags);
    return c;
}

void keyboard_flush_for(int console_id) {
    uint64_t flags;

    if (!kbd_consoles || console_id < 0 ||
        console_id >= kbd_num_consoles) return;
    flags = keyboard_lock_input();
    kbd_consoles[console_id].head = 0;
    kbd_consoles[console_id].tail = 0;
    kbd_consoles[console_id].sigint_pending = 0;
    keyboard_unlock_input(flags);
}

int getchar(void) {
    while (!keyboard_has_data()) asm volatile("hlt");
    return keyboard_getchar_nb();
}

void keyboard_feed_ps2(uint8_t scancode) {
    static const char *f6_seqs[] = {
        "\033[17~", "\033[18~", "\033[19~", "\033[20~", "\033[21~"
    };
    static const uint8_t pause_tail[] = {0x1d, 0x45, 0xe1, 0x9d, 0xc5};
    struct keyboard_event kev;
    uint8_t code;
    int was_e0;
    int console_num;
    int cur;
    bool is_release;
    bool shift;
    char seq[4];
    char cc;
    char c;

    if (pause_prefix) {
        if (scancode == pause_tail[pause_prefix - 1]) {
            if (++pause_prefix > sizeof(pause_tail)) {
                pause_prefix = 0;
                if (kbd_observer) {
                    kev = (struct keyboard_event){0};
                    kev.scancode = 0x45;
                    kev.is_extended = 1;
                    kev.ctrl_held = ctrl_pressed != 0;
                    kev.alt_held = alt_pressed != 0;
                    kev.shift_held = shift_is_down();
                    kbd_observer(kev);
                    kev.is_release = 1;
                    kbd_observer(kev);
                }
            }
            return;
        }
        pause_prefix = 0;
    }
    if (scancode == 0xe1) {
        e0_prefix = false;
        pause_prefix = 1;
        return;
    }
    if (scancode == 0xE0) {
        e0_prefix = true;
        return;
    }

    was_e0 = e0_prefix;
    e0_prefix = false;

    is_release = (scancode & 0x80) != 0;
    code = scancode & 0x7F;

    if (kbd_observer) {
        kev.scancode = code;
        kev.is_release = is_release ? 1 : 0;
        kev.is_extended = was_e0 ? 1 : 0;
        kev.ctrl_held = ctrl_pressed ? 1 : 0;
        kev.alt_held = alt_pressed ? 1 : 0;
        kev.shift_held = shift_is_down() ? 1 : 0;
        kbd_observer(kev);
    }

    if (was_e0) {
        if (is_release) {
            if (code == SCANCODE_CTRL) ctrl_pressed &= ~2u;
            else if (code == SCANCODE_ALT) {
                alt_pressed &= ~2u;
                if (!alt_pressed) sysrq_armed = 0;
            }
            return;
        }
        if (code == SCANCODE_CTRL) { ctrl_pressed |= 2u; return; }
        if (code == SCANCODE_ALT) { alt_pressed |= 2u; return; }
        if (code == 0x37 && alt_pressed) { sysrq_armed = 1; return; }
        if (code == 0x53 && ctrl_pressed && alt_pressed) {
            sysrq_handle_key('b', 1);
            return;
        }
        if (console_is_initialized() &&
            console_get_graphics_mode(console_get_current())) return;
        if (code == 0x48) { buffer_put_seq("\033[A", 3); goto wake; }
        if (code == 0x50) { buffer_put_seq("\033[B", 3); goto wake; }
        if (code == 0x4D) { buffer_put_seq("\033[C", 3); goto wake; }
        if (code == 0x4B) { buffer_put_seq("\033[D", 3); goto wake; }
        if (code == 0x47) { buffer_put_seq("\033[H", 3); goto wake; }
        if (code == 0x4F) { buffer_put_seq("\033[F", 3); goto wake; }
        if (code == 0x53) { buffer_put_seq("\033[3~", 4); goto wake; }
        if (code == 0x52) { buffer_put_seq("\033[2~", 4); goto wake; }
        if (code == 0x49) { buffer_put_seq("\033[5~", 4); goto wake; }
        if (code == 0x51) { buffer_put_seq("\033[6~", 4); goto wake; }
        if (code == 0x1c) { buffer_put('\n'); goto wake; }
        if (code == 0x35) { buffer_put('/'); goto wake; }
        return;
    }

    if (is_release) {
        if (code == SCANCODE_LSHIFT) left_shift_pressed = false;
        else if (code == SCANCODE_RSHIFT) right_shift_pressed = false;
        else if (code == SCANCODE_CAPS) caps_pressed = false;
        else if (code == SCANCODE_CTRL) ctrl_pressed &= ~1u;
        else if (code == SCANCODE_ALT) {
            alt_pressed &= ~1u;
            if (!alt_pressed) sysrq_armed = 0;
        }
        return;
    }

    if (code == SCANCODE_LSHIFT) { left_shift_pressed = true; return; }
    if (code == SCANCODE_RSHIFT) { right_shift_pressed = true; return; }
    if (code == SCANCODE_CTRL) { ctrl_pressed |= 1u; return; }
    if (code == SCANCODE_ALT) { alt_pressed |= 1u; return; }
    if (code == SCANCODE_CAPS) {
        if (!caps_pressed) caps_lock = !caps_lock;
        caps_pressed = true;
        return;
    }

    if (ctrl_pressed && alt_pressed &&
        (!console_is_initialized() ||
         !console_get_graphics_mode(console_get_current()))) {
        console_num = -1;
        if (code >= SCANCODE_F1 && code <= SCANCODE_F10)
            console_num = code - SCANCODE_F1;
        else if (code == SCANCODE_F11) console_num = 10;
        else if (code == SCANCODE_F12) console_num = 11;
        if (console_num >= 0 && console_num < console_get_count()) {
            console_switch_via_interrupt(console_num);
            return;
        }
    }

    if (console_is_initialized() &&
        console_get_graphics_mode(console_get_current())) return;

    if (code >= 0x3B && code <= 0x3F && !ctrl_pressed && !alt_pressed) {
        seq[0] = '\033';
        seq[1] = '[';
        seq[2] = '[';
        seq[3] = 'A' + (code - 0x3B);
        buffer_put_seq(seq, 4);
        goto wake;
    }
    if (code >= 0x40 && code <= 0x44 && !ctrl_pressed && !alt_pressed) {
        buffer_put_seq(f6_seqs[code - 0x40], 5);
        goto wake;
    }
    if (code == 0x57 && !ctrl_pressed && !alt_pressed) {
        buffer_put_seq("\033[23~", 5);
        goto wake;
    }
    if (code == 0x58 && !ctrl_pressed && !alt_pressed) {
        buffer_put_seq("\033[24~", 5);
        goto wake;
    }

    if (ctrl_pressed && code == SCANCODE_Z) {
        cur = console_is_initialized() ? console_get_current() : 0;
        if (cur >= 0 && cur < kbd_num_consoles) {
            __atomic_store_n(&kbd_consoles[cur].sigint_pending, 20,
                             __ATOMIC_RELEASE);
            __atomic_store_n(&sigint_dispatch_pending, 1, __ATOMIC_RELEASE);
        }
        buffer_put(0x1A);
        goto wake;
    }

    if (ctrl_pressed && code == SCANCODE_C) {
        cur = console_is_initialized() ? console_get_current() : 0;
        if (cur >= 0 && cur < kbd_num_consoles) {
            __atomic_store_n(&kbd_consoles[cur].sigint_pending, 2,
                             __ATOMIC_RELEASE);
            __atomic_store_n(&sigint_dispatch_pending, 1, __ATOMIC_RELEASE);
        }
        if (tty_echo_enabled(cur)) {
            if (cur == 0) serial_write_direct("^C\n", 3);
            console_write_to_fb_only(cur, "^C\n", 3);
        }
        buffer_put(0x03);
        goto wake;
    }

    if (ctrl_pressed) {
        cc = qwerty_lowercase[code];
        if (cc >= 'a' && cc <= 'z') {
            buffer_put((char)(cc - 'a' + 1));
            goto wake;
        }
    }

    shift = shift_is_down();
    c = qwerty_lowercase[code];
    if (!is_alpha(c) && shift) {
        c = qwerty_uppercase[code];
    }
    c = apply_caps_shift(c, shift);
    if (c != 0) {
        if (sysrq_armed && alt_pressed) {
            sysrq_armed = 0;
            sysrq_handle_key(c, 1);
            return;
        }
        buffer_put(c);
        goto wake;
    }
    return;

wake:
    descriptor_ready_notify_irq();
}

void keyboard_handler(registers_t* regs) {
    uint8_t status;
    uint8_t sc;

    status = inb(0x64);
    if (!(status & 0x01)) return;
    if (regs && !kbd_irq_state) kbd_irq_state = 1;
#if CONFIG_DRIVER_PS2_MOUSE
    if (status & 0x20) {
        mouse_handler(regs);
        return;
    }
#endif
    sc = inb(0x60);
    if (keyboard_usb_recent && keyboard_usb_recent()) return;
    keyboard_feed_ps2(sc);
}

void keyboard_poll(void) {
    static int stuck;
    uint8_t status;

    if (!kbd_ps2_present || kbd_irq_state > 0) return;
    status = inb(0x64);
    if (status == 0xFF || !(status & 0x01)) {
        stuck = 0;
        return;
    }
    if (!kbd_irq_state && !stuck++) return;
    stuck = 0;
    kbd_irq_state = -1;
    keyboard_handler(NULL);
}

int keyboard_polling(void) {
    return kbd_ps2_present && kbd_irq_state < 0;
}

static int KERNEL_INIT kbd_wait_input(void) {
    int timeout = 100000;
    while (timeout--) {
        if ((inb(0x64) & 0x02) == 0)
            return 0;
    }
    return -1;
}

static int KERNEL_INIT kbd_wait_output(void) {
    int timeout = 100000;
    while (timeout--) {
        if (inb(0x64) & 0x01)
            return 0;
    }
    return -1;
}

static void KERNEL_INIT kbd_drain_output(void) {
    int timeout = 100000;
    while (timeout--) {
        if (!(inb(0x64) & 0x01))
            return;
        inb(0x60);
    }
}

static void KERNEL_INIT kbd_ctl(uint8_t cmd) {
    if (kbd_wait_input() == 0) outb(0x64, cmd);
}

static uint8_t KERNEL_INIT kbd_send(uint8_t data) {
    if (kbd_wait_input() < 0) return 0;
    outb(0x60, data);
    if (kbd_wait_output() < 0) return 0;
    return inb(0x60);
}

void KERNEL_INIT keyboard_init(void) {
    uint64_t flags;
    uint8_t cmd;
    uint8_t master_mask;

    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    kbd_ps2_present = inb(0x64) != 0xFF;
    if (kbd_ps2_present) {
        kbd_ctl(0xAD);
        kbd_ctl(0xA7);
        kbd_drain_output();

        cmd = 0x47;
        kbd_ctl(0x20);
        if (kbd_wait_output() == 0)
            cmd = inb(0x60);
        cmd |= 0x40;
        cmd &= ~0x13;
        kbd_ctl(0x60);
        if (kbd_wait_input() == 0)
            outb(0x60, cmd);

        kbd_ctl(0xAE);
        if (kbd_send(0xF5)) {
            if (kbd_send(0xF0) == 0xFA)
                kbd_send(0x02);
            kbd_send(0xF4);
        }
        kbd_drain_output();

        kbd_ctl(0x60);
        if (kbd_wait_input() == 0)
            outb(0x60, cmd | 0x01);
        kbd_drain_output();
    }
    if (flags & (1ULL << 9)) __asm__ volatile("sti" ::: "memory");

    kbd_num_consoles = console_get_count();
    if (kbd_num_consoles <= 0) kbd_num_consoles = 1;
    kbd_consoles = kmalloc(kbd_num_consoles * sizeof(kbd_console_t));
    if (kbd_consoles) {
        memset(kbd_consoles, 0, kbd_num_consoles * sizeof(kbd_console_t));
    } else kbd_num_consoles = 0;

    master_mask = inb(0x21);
    master_mask &= ~(1 << 1);
    outb(0x21, master_mask);
}

static pid_t keyboard_next_sigint_target(int console_id, pid_t foreground_pgid,
                                         pid_t after)
{
    task_t *task;
    pid_t task_pgid;
    pid_t join_pid;
    pid_t next;
    uintptr_t address;

    next = 0;
    lock_scheduler();
    task = all_tasks_head;
    while (task) {
        address = (uintptr_t)task;
        if (address < KERNEL_VMA)
            break;
        if ((address & 0xFFFF0000u) == 0xFEFE0000u)
            break;

        task_pgid = task->pgid ? task->pgid : task->pid;
        if (task_pgid == foreground_pgid && task->is_user &&
                task->state != TASK_DEAD && task->pid > after &&
                (next == 0 || task->pid < next))
            next = task->pid;

        if (task->is_user && task->state == TASK_BLOCKED &&
                (task->waiting_for_any_child || task->join_target) &&
                task->join_target && task->console_id == console_id) {
            join_pid = task->join_target->pid;
            if (join_pid > after && (next == 0 || join_pid < next))
                next = join_pid;
        }

        task = task->all_next;
    }
    unlock_scheduler();
    return next;
}

void keyboard_process_sigint(void)
{
    extern struct termios *tty_termios;
    extern int *tty_pgrp;
    extern int tty_count;
    extern int deliver_signal_to_task(task_t *target, int sig);
    extern void syscall_core_flush_tty_input(int con_id);
    int i;
    int fg;
    int sig;
    task_t *target;
    pid_t last_pid;
    pid_t next_pid;

    if (!__atomic_load_n(&sigint_dispatch_pending, __ATOMIC_ACQUIRE)) return;
    if (!kbd_consoles || !tty_termios || !tty_pgrp) return;
    if (!__atomic_exchange_n(&sigint_dispatch_pending, 0, __ATOMIC_ACQ_REL)) return;

    for (i = 0; i < kbd_num_consoles; i++) {
        if (i >= tty_count)
            break;
        sig = __atomic_exchange_n(&kbd_consoles[i].sigint_pending, 0,
                                  __ATOMIC_ACQ_REL);
        if (!sig)
            continue;

        fg = tty_get_foreground_pgrp(i);
        if (!(tty_termios[i].c_lflag & ISIG))
            continue;

        if (!(tty_termios[i].c_lflag & NOFLSH)) {
            keyboard_flush_for(i);
            syscall_core_flush_tty_input(i);
        }

        last_pid = 0;
        for (;;) {
            next_pid = keyboard_next_sigint_target(i, (pid_t)fg, last_pid);
            if (next_pid <= 0)
                break;
            last_pid = next_pid;
            target = task_find(next_pid);
            if (target && target->is_user && target->state != TASK_DEAD) {
                deliver_signal_to_task(target, sig);
            }
        }
    }
}
