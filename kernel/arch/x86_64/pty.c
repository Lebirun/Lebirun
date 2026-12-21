#include <lebirun/pty.h>
#include <lebirun/ring_copy.h>
#include <lebirun/pit.h>
#include <lebirun/tty.h>
#include <lebirun/task.h>
#include <lebirun/mutex.h>
#include <lebirun/mem_map.h>
#include <lebirun/vfs.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define PTY_INIT_COUNT 1
#define PTY_FLOW_INPUT 1
#define PTY_FLOW_IOCTL 2
#define PTY_KEY(i) (0x5054590000000000ULL | (uint64_t)(i))
typedef struct {
    int in_use;
    int master_refs;
    int slave_refs;
    int unlocked;
    uint8_t packet_mode;
    uint8_t packet_status;
    uint8_t output_stop;
    size_t master_capacity;
    size_t slave_capacity;
    uint8_t *master_buf;
    uint64_t master_head;
    uint64_t master_tail;
    uint8_t *slave_buf;
    uint64_t slave_head;
    uint64_t slave_tail;
    uint64_t master_sequence;
    uint64_t slave_sequence;
    struct termios termios;
    struct winsize winsize;
    pid_t session;
    pid_t pgrp;
} pty_t;

static pty_t *ptys = NULL;
static int pty_capacity = 0;
#define PTY_MASTER(index) ((index) * 2 + 2)
#define PTY_SLAVE(index) (PTY_MASTER(index) + 1)
#define PTY_INDEX(endpoint) (((endpoint) - 2) / 2)
static mutex_t pty_lock;
extern volatile uint64_t tick_count;

static void init_default_termios(struct termios *t) {
    memset(t, 0, sizeof(*t));
    t->c_iflag = ICRNL | IXON;
    t->c_oflag = OPOST | ONLCR;
    t->c_cflag = B38400 | CS8 | CREAD | HUPCL;
    t->c_lflag = ECHO | ECHOE | ECHOK | ECHOCTL | ICANON | ISIG | IEXTEN;
    t->c_cc[VINTR] = 3;
    t->c_cc[VQUIT] = 28;
    t->c_cc[VERASE] = 127;
    t->c_cc[VKILL] = 21;
    t->c_cc[VEOF] = 4;
    t->c_cc[VTIME] = 0;
    t->c_cc[VMIN] = 1;
    t->c_cc[VSTART] = 17;
    t->c_cc[VSTOP] = 19;
    t->c_cc[VSUSP] = 26;
    t->c_cc[VEOL] = 0;
    t->c_cc[VREPRINT] = 18;
    t->c_cc[VDISCARD] = 15;
    t->c_cc[VWERASE] = 23;
    t->c_cc[VLNEXT] = 22;
    t->c_cc[VEOL2] = 0;
}

static int pty_grow(void) {
    pty_t *new_arr;
    int new_cap;

    new_arr = krealloc_grow_array(ptys, pty_capacity, &new_cap,
                                  PTY_INIT_COUNT, sizeof(*new_arr));
    if (!new_arr) return -1;
    ptys = new_arr;
    pty_capacity = new_cap;
    return 0;
}

static int alloc_pty(void) {
    int i;

    for (i = 0; i < pty_capacity; i++) {
        if (!ptys[i].in_use) goto found;
    }
    if (pty_capacity > (INT32_MAX - 3) / 2 || pty_grow() < 0) return -1;
    i = pty_capacity / 2;
found:
    memset(&ptys[i], 0, sizeof(pty_t));
    ptys[i].in_use = 1;
    ptys[i].master_refs = 1;
    ptys[i].slave_refs = -1;
    init_default_termios(&ptys[i].termios);
    ptys[i].winsize.ws_row = 24;
    ptys[i].winsize.ws_col = 80;
    return i;
}

static int pty_reserve_buffer(uint8_t **buffer, size_t *capacity,
                              uint64_t *head, uint64_t *tail,
                              size_t additional) {
    uint64_t used;
    uint64_t required;
    size_t new_capacity;
    uint8_t *new_buffer;

    used = *tail - *head;
    if (used > SIZE_MAX || additional > SIZE_MAX - (size_t)used) return -12;
    required = used + additional;
    if (required <= *capacity) return 0;
    new_capacity = *capacity <= SIZE_MAX - *capacity / 2 ?
                   *capacity + *capacity / 2 : (size_t)required;
    if (new_capacity < required) new_capacity = (size_t)required;
    new_buffer = (uint8_t *)kmalloc(new_capacity);
    if (!new_buffer && new_capacity != required) {
        new_capacity = (size_t)required;
        new_buffer = (uint8_t *)kmalloc(new_capacity);
    }
    if (!new_buffer) return -12;
    ring_copy_out(new_buffer, *buffer, *capacity, *head, used);
    kfree(*buffer);
    *buffer = new_buffer;
    *capacity = new_capacity;
    *head = 0;
    *tail = used;
    return 0;
}

static uint8_t *pty_detach_empty_buffer(uint8_t **buffer, size_t *capacity,
                                        uint64_t *head, uint64_t *tail) {
    uint64_t used;
    uint8_t *released;

    used = *tail - *head;
    if (used != 0) return NULL;
    released = *buffer;
    *buffer = NULL;
    *capacity = 0;
    *head = 0;
    *tail = 0;
    return released;
}

static int pty_ensure_master_buf(pty_t *pty, size_t additional) {
    return pty_reserve_buffer(&pty->master_buf, &pty->master_capacity,
                              &pty->master_head, &pty->master_tail,
                              additional);
}

static int pty_ensure_slave_buf(pty_t *pty, size_t additional) {
    return pty_reserve_buffer(&pty->slave_buf, &pty->slave_capacity,
                              &pty->slave_head, &pty->slave_tail,
                              additional);
}

static pty_t *get_pty_by_master(int fd) {
    int idx;

    if (fd < 2 || (fd & 1)) return NULL;
    idx = PTY_INDEX(fd);
    if (idx < 0 || idx >= pty_capacity) return NULL;
    if (!ptys[idx].in_use) return NULL;
    return &ptys[idx];
}

static pty_t *get_pty_by_slave(int fd) {
    int idx;

    if (fd < 2 || !(fd & 1)) return NULL;
    idx = PTY_INDEX(fd);
    if (idx < 0 || idx >= pty_capacity) return NULL;
    if (!ptys[idx].in_use) return NULL;
    return &ptys[idx];
}

int pty_open_master(void) {
    int idx;
    int fd;
    mutex_lock(&pty_lock);
    idx = alloc_pty();
    if (idx < 0) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    fd = PTY_MASTER(idx);
    mutex_unlock(&pty_lock);
    return fd;
}

int pty_open_slave(int master_fd) {
    pty_t *pty;
    int fd;

    mutex_lock(&pty_lock);
    pty = get_pty_by_master(master_fd);
    if (!pty) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    if (!pty->unlocked) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    if (pty->slave_refs < 0)
        pty->slave_refs = 1;
    else
        pty->slave_refs++;
    fd = PTY_SLAVE((int)(pty - ptys));
    mutex_unlock(&pty_lock);
    descriptor_ready_notify();
    return fd;
}

int pty_grant(int master_fd) {
    int found;

    mutex_lock(&pty_lock);
    found = get_pty_by_master(master_fd) != NULL;
    mutex_unlock(&pty_lock);
    return found ? 0 : -1;
}

int pty_unlock(int master_fd) {
    pty_t *pty;

    mutex_lock(&pty_lock);
    pty = get_pty_by_master(master_fd);
    if (!pty) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    pty->unlocked = 1;
    mutex_unlock(&pty_lock);
    descriptor_ready_notify();
    return 0;
}

int pty_path_supported(const char *path) {
    const char *digits;

    if (!path) return 0;
    if (strcmp(path, "/dev/ptmx") == 0) return 1;
    if (strcmp(path, "/dev/tty") == 0) return 1;
    if (strcmp(path, "/dev/stdin") == 0) return 1;
    if (strcmp(path, "/dev/stdout") == 0) return 1;
    if (strcmp(path, "/dev/stderr") == 0) return 1;
    if (strncmp(path, "/dev/pts/", 9) != 0) return 0;
    digits = path + 9;
    if (!*digits) return 0;
    while (*digits) {
        if (*digits < '0' || *digits > '9') return 0;
        digits++;
    }
    return 1;
}

static int pty_open_task_alias(const char *path, int flags) {
    task_fd_t *source;
    pty_t *pty;
    pid_t session;
    int source_fd;
    int endpoint;
    int descriptor_type;
    int fd;
    int i;

    source_fd = -1;
    endpoint = -1;
    descriptor_type = FD_TYPE_PTY_SLAVE;
    if (strcmp(path, "/dev/stdin") == 0) source_fd = 0;
    if (strcmp(path, "/dev/stdout") == 0) source_fd = 1;
    if (strcmp(path, "/dev/stderr") == 0) source_fd = 2;
    if (source_fd >= 0) {
        source = task_fd_get(current_task, source_fd);
        if (!source || !FD_TYPE_IS_PTY(source->type))
            return PTY_OPEN_FALLBACK;
        endpoint = (int)(uintptr_t)source->private_data;
        descriptor_type = source->type;
        if (pty_retain_endpoint(endpoint) < 0) return -1;
    } else if (strcmp(path, "/dev/tty") == 0) {
        session = current_task->sid ? current_task->sid : current_task->pid;
        mutex_lock(&pty_lock);
        for (i = 0; i < pty_capacity; i++) {
            pty = &ptys[i];
            if (!pty->in_use || pty->session != session ||
                pty->slave_refs <= 0)
                continue;
            pty->slave_refs++;
            endpoint = PTY_SLAVE(i);
            break;
        }
        mutex_unlock(&pty_lock);
        if (endpoint < 0)
            return current_task->console_id >= 0 ?
                   PTY_OPEN_FALLBACK : PTY_OPEN_NOCTTY;
    } else {
        return PTY_OPEN_FALLBACK;
    }
    fd = task_fd_alloc(current_task, 0);
    if (fd < 0) {
        if (descriptor_type == FD_TYPE_PTY_MASTER)
            pty_close_master(endpoint);
        else
            pty_close_slave(endpoint);
        return -1;
    }
    current_task->fds[fd].type = descriptor_type;
    current_task->fds[fd].flags = (uint64_t)flags;
    current_task->fds[fd].private_data = (void *)(uintptr_t)endpoint;
    return fd;
}

static int pty_has_controlling_session(pid_t session, pty_t *candidate) {
    int i;

    for (i = 0; i < pty_capacity; i++) {
        if (!ptys[i].in_use || &ptys[i] == candidate) continue;
        if (ptys[i].session == session) return 1;
    }
    return 0;
}

static void pty_acquire_controlling_terminal(int fd, int flags) {
    pty_t *pty;
    pid_t session;
    pid_t pgrp;

    if (!current_task || (flags & VFS_O_NOCTTY)) return;
    session = current_task->sid ? current_task->sid : current_task->pid;
    if (session != current_task->pid) return;
    pgrp = current_task->pgid ? current_task->pgid : current_task->pid;
    mutex_lock(&pty_lock);
    pty = get_pty_by_slave(fd);
    if (pty && pty->session == 0 &&
        !pty_has_controlling_session(session, pty)) {
        pty->session = session;
        pty->pgrp = pgrp;
    }
    mutex_unlock(&pty_lock);
}

int pty_open_path(const char *path, int flags) {
    const char *digits;
    int index;
    int digit;
    int endpoint;
    int descriptor_type;
    int fd;

    if (!current_task || !path) return -1;
    if (strcmp(path, "/dev/tty") == 0 ||
        strcmp(path, "/dev/stdin") == 0 ||
        strcmp(path, "/dev/stdout") == 0 ||
        strcmp(path, "/dev/stderr") == 0)
        return pty_open_task_alias(path, flags);
    if (strcmp(path, "/dev/ptmx") == 0) {
        endpoint = pty_open_master();
        descriptor_type = FD_TYPE_PTY_MASTER;
    } else if (strncmp(path, "/dev/pts/", 9) == 0) {
        digits = path + 9;
        index = 0;
        if (!*digits) return -1;
        while (*digits) {
            if (*digits < '0' || *digits > '9') return -1;
            digit = *digits - '0';
            if (index > (INT32_MAX - digit) / 10) return -1;
            index = index * 10 + digit;
            digits++;
        }
        if (index > (INT32_MAX - 3) / 2) return -1;
        endpoint = pty_open_slave(PTY_MASTER(index));
        descriptor_type = FD_TYPE_PTY_SLAVE;
    } else {
        return -1;
    }
    if (endpoint < 0) return -1;
    fd = task_fd_alloc(current_task, 0);
    if (fd < 0) {
        if (descriptor_type == FD_TYPE_PTY_MASTER)
            pty_close_master(endpoint);
        else pty_close_slave(endpoint);
        return -1;
    }
    current_task->fds[fd].type = descriptor_type;
    current_task->fds[fd].flags = (uint64_t)flags;
    current_task->fds[fd].private_data = (void *)(uintptr_t)endpoint;
    if (descriptor_type == FD_TYPE_PTY_SLAVE)
        pty_acquire_controlling_terminal(endpoint, flags);
    return fd;
}

int pty_retain_endpoint(int fd) {
    pty_t *pty;

    mutex_lock(&pty_lock);
    pty = get_pty_by_master(fd);
    if (pty) {
        pty->master_refs++;
        mutex_unlock(&pty_lock);
        return 0;
    }
    pty = get_pty_by_slave(fd);
    if (pty) {
        pty->slave_refs++;
        mutex_unlock(&pty_lock);
        return 0;
    }
    mutex_unlock(&pty_lock);
    return -1;
}

int pty_task_endpoint(int fd) {
    task_fd_t *descriptor;
    int endpoint;

    if (!current_task || !current_task->fds || fd < 0 ||
        fd >= current_task->fds_capacity) return -1;
    descriptor = &current_task->fds[fd];
    if (!descriptor->in_use || !FD_TYPE_IS_PTY(descriptor->type) ||
        !descriptor->private_data) return -1;
    endpoint = (int)(uintptr_t)descriptor->private_data;
    if (descriptor->type == FD_TYPE_PTY_MASTER &&
        !is_pty_master(endpoint)) return -1;
    if (descriptor->type == FD_TYPE_PTY_SLAVE &&
        !is_pty_slave(endpoint)) return -1;
    return endpoint;
}

int pty_name(int master_fd, char *buffer, size_t size) {
    char tmp[16];
    int idx;
    int len;
    int i;
    int t;

    if (!buffer || size < 11) return -1;
    mutex_lock(&pty_lock);
    if (!get_pty_by_master(master_fd)) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    idx = PTY_INDEX(master_fd);
    strcpy(buffer, "/dev/pts/");
    len = 9;
    if (idx == 0) {
        buffer[len++] = '0';
    } else {
        i = 0;
        t = idx;
        while (t > 0) {
            tmp[i++] = '0' + (t % 10);
            t /= 10;
        }
        while (i > 0) {
            if ((size_t)(len + 1) >= size) {
                mutex_unlock(&pty_lock);
                return -1;
            }
            buffer[len++] = tmp[--i];
        }
    }
    buffer[len] = '\0';
    mutex_unlock(&pty_lock);
    return 0;
}

static size_t buf_used(uint64_t head, uint64_t tail) {
    return tail - head;
}

static int pty_cc_matches(pty_t *pty, int index, uint8_t c) {
    return pty->termios.c_cc[index] != 0 &&
           c == pty->termios.c_cc[index];
}

static size_t pty_slave_readable(pty_t *pty, int *end_of_file) {
    size_t available;
    size_t i;
    size_t slot;
    uint8_t c;

    if (end_of_file) *end_of_file = 0;
    available = buf_used(pty->master_head, pty->master_tail);
    if (pty->termios.c_lflag & ICANON) {
        if (!available) return 0;
        slot = pty->master_head % pty->master_capacity;
        for (i = 0; i < available; i++) {
            c = pty->master_buf[slot];
            if (++slot == pty->master_capacity) slot = 0;
            if (pty_cc_matches(pty, VEOF, c)) {
                if (end_of_file) *end_of_file = 1;
                return i;
            }
            if (c == '\n' || pty_cc_matches(pty, VEOL, c))
                return i + 1;
        }
        return 0;
    }
    if (!pty->termios.c_cc[VTIME] && pty->termios.c_cc[VMIN] > 0 &&
        available < pty->termios.c_cc[VMIN])
        return 0;
    return available;
}

static int pty_append_slave_output(pty_t *pty, uint8_t c) {
    size_t needed;

    needed = (pty->termios.c_oflag & OPOST) && c == '\n' &&
             (pty->termios.c_oflag & ONLCR) ? 2 : 1;
    if (pty_ensure_slave_buf(pty, needed) < 0) return -12;
    if (needed == 2) {
        pty->slave_buf[pty->slave_tail % pty->slave_capacity] = '\r';
        pty->slave_tail++;
        pty->slave_sequence++;
    }
    pty->slave_buf[pty->slave_tail % pty->slave_capacity] = c;
    pty->slave_tail++;
    pty->slave_sequence++;
    return 0;
}

static int pty_echo_control(pty_t *pty, uint8_t c) {
    return (pty->termios.c_lflag & ECHOCTL) && c != '\n' && c != '\t' &&
           (c < 32 || c == 127);
}

static void pty_echo_input(pty_t *pty, uint8_t c) {
    if (pty_echo_control(pty, c)) {
        pty_append_slave_output(pty, '^');
        pty_append_slave_output(pty, c == 127 ? '?' : (uint8_t)(c + '@'));
        return;
    }
    pty_append_slave_output(pty, c);
}

static void pty_echo_erase(pty_t *pty, uint8_t erased) {
    int columns;

    if (!(pty->termios.c_lflag & ECHO)) return;
    if (!(pty->termios.c_lflag & ECHOE)) {
        pty_echo_input(pty, pty->termios.c_cc[VERASE]);
        return;
    }
    columns = pty_echo_control(pty, erased) ? 2 : 1;
    while (columns--) {
        pty_append_slave_output(pty, '\b');
        pty_append_slave_output(pty, ' ');
        pty_append_slave_output(pty, '\b');
    }
}

static int pty_erase_input(pty_t *pty) {
    size_t slot;
    uint8_t erased;

    if (pty->master_tail == pty->master_head) return 0;
    slot = (pty->master_tail - 1) % pty->master_capacity;
    erased = pty->master_buf[slot];
    if (erased == '\n' || pty_cc_matches(pty, VEOL, erased) ||
        pty_cc_matches(pty, VEOF, erased)) return 0;
    pty->master_tail--;
    pty_echo_erase(pty, erased);
    return 1;
}

static void pty_packet_event(pty_t *pty, uint8_t bits, uint8_t clear) {
    if (!pty->packet_mode) return;
    pty->packet_status = (pty->packet_status & ~clear) | bits;
    pty->slave_sequence++;
}

static int pty_set_flow(pty_t *pty, uint8_t reason, int stop) {
    int was_stopped;

    was_stopped = pty->output_stop != 0;
    if (stop) pty->output_stop |= reason;
    else pty->output_stop &= ~reason;
    if (was_stopped == (pty->output_stop != 0)) return 0;
    pty_packet_event(pty, pty->output_stop ? TIOCPKT_STOP : TIOCPKT_START,
                     TIOCPKT_STOP | TIOCPKT_START);
    return 1;
}

static int pty_standard_flow(const struct termios *termios) {
    return (termios->c_iflag & IXON) &&
           termios->c_cc[VSTART] == 17 && termios->c_cc[VSTOP] == 19;
}

ssize_t pty_master_read(int fd, void *buf, size_t count) {
    size_t available;
    size_t to_read;
    uint8_t *released;
    pty_t *pty;
    int closed;
    size_t header;

    if (!count) return 0;
    mutex_lock(&pty_lock);
    pty = get_pty_by_master(fd);
    if (!pty) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    if (pty->packet_status) {
        *(uint8_t *)buf = pty->packet_status;
        pty->packet_status = 0;
        mutex_unlock(&pty_lock);
        return 1;
    }
    available = buf_used(pty->slave_head, pty->slave_tail);
    if (available == 0) {
        closed = pty->slave_refs == 0;
        mutex_unlock(&pty_lock);
        if (closed) return -5;
        return -11;
    }
    
    header = pty->packet_mode;
    if (header) *(uint8_t *)buf = TIOCPKT_DATA;
    to_read = count - header < available ? count - header : available;
    if (to_read)
        ring_copy_out((uint8_t *)buf + header, pty->slave_buf,
                      pty->slave_capacity, pty->slave_head, to_read);
    pty->slave_head += to_read;
    released = pty_detach_empty_buffer(&pty->slave_buf,
                                       &pty->slave_capacity,
                                       &pty->slave_head,
                                       &pty->slave_tail);
    
    mutex_unlock(&pty_lock);
    kfree(released);
    descriptor_ready_notify_key(PTY_KEY(PTY_INDEX(fd)));
    return to_read + header;
}

ssize_t pty_master_write(int fd, const void *buf, size_t count) {
    size_t to_write;
    const uint8_t *src;
    size_t i;
    uint8_t c;
    pty_t *pty;
    uint8_t *released;
    uint8_t *released_output;
    int signal_number;
    int sig;
    pid_t signal_pgrp;
    uint8_t previous;
    int word;

    signal_number = 0;
    signal_pgrp = 0;

    mutex_lock(&pty_lock);
    pty = get_pty_by_master(fd);
    if (!pty) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    if (pty->slave_refs <= 0) {
        mutex_unlock(&pty_lock);
        return -32;
    }
    to_write = count;
    if (to_write > 0 && pty_ensure_master_buf(pty, to_write) < 0) {
        mutex_unlock(&pty_lock);
        return -12;
    }
    src = (const uint8_t *)buf;
    
    for (i = 0; i < to_write; i++) {
        c = src[i];
        if (pty->termios.c_iflag & ISTRIP) c &= 0x7F;
        if (pty->termios.c_iflag & IXON) {
            if (pty_cc_matches(pty, VSTART, c)) {
                pty_set_flow(pty, PTY_FLOW_INPUT, 0);
                continue;
            }
            if (pty_cc_matches(pty, VSTOP, c)) {
                pty_set_flow(pty, PTY_FLOW_INPUT, 1);
                continue;
            }
            if (pty->termios.c_iflag & IXANY)
                pty_set_flow(pty, PTY_FLOW_INPUT, 0);
        }
        if ((pty->termios.c_iflag & IGNCR) && c == '\r') {
            continue;
        }
        if ((pty->termios.c_iflag & ICRNL) && c == '\r') {
            c = '\n';
        } else if ((pty->termios.c_iflag & INLCR) && c == '\n') {
            c = '\r';
        }

        if (pty->termios.c_lflag & ISIG) {
            sig = pty_cc_matches(pty, VINTR, c) ? 2 :
                  pty_cc_matches(pty, VQUIT, c) ? 3 :
                  pty_cc_matches(pty, VSUSP, c) ? 20 : 0;
            if (sig) {
                signal_number = sig;
                signal_pgrp = pty->pgrp;
                if (!(pty->termios.c_lflag & NOFLSH)) {
                    pty->master_tail = pty->master_head;
                    pty->slave_tail = pty->slave_head;
                    pty_packet_event(pty, TIOCPKT_FLUSHREAD | TIOCPKT_FLUSHWRITE, 0);
                }
                pty_set_flow(pty, PTY_FLOW_INPUT, 0);
                if (pty->termios.c_lflag & ECHO)
                    pty_echo_input(pty, c);
                continue;
            }
        }

        if ((pty->termios.c_lflag & ICANON) &&
            (pty_cc_matches(pty, VERASE, c) ||
             (c == '\b' && pty->termios.c_cc[VERASE] == 127))) {
            pty_erase_input(pty);
            continue;
        }
        if ((pty->termios.c_lflag & (ICANON | IEXTEN)) == (ICANON | IEXTEN) &&
            pty_cc_matches(pty, VWERASE, c)) {
            word = 0;
            while (pty->master_tail != pty->master_head) {
                previous = pty->master_buf[(pty->master_tail - 1) %
                                           pty->master_capacity];
                if (previous == ' ' || previous == '\t') {
                    if (word) break;
                } else {
                    word = 1;
                }
                if (!pty_erase_input(pty)) break;
            }
            continue;
        }
        if ((pty->termios.c_lflag & ICANON) &&
            pty_cc_matches(pty, VKILL, c)) {
            while (pty_erase_input(pty)) {}
            if ((pty->termios.c_lflag & ECHOK) &&
                !(pty->termios.c_lflag & ECHOE))
                pty_append_slave_output(pty, '\n');
            continue;
        }
        
        pty->master_buf[pty->master_tail % pty->master_capacity] = c;
        pty->master_tail++;
        pty->master_sequence++;
        if ((pty->termios.c_lflag & ICANON) &&
            pty_cc_matches(pty, VEOF, c)) continue;
        if ((pty->termios.c_lflag & ECHO) ||
            (c == '\n' && (pty->termios.c_lflag & ECHONL)))
            pty_echo_input(pty, c);
    }
    released = pty_detach_empty_buffer(&pty->master_buf,
                                       &pty->master_capacity,
                                       &pty->master_head,
                                       &pty->master_tail);
    
    released_output = pty_detach_empty_buffer(&pty->slave_buf,
                                              &pty->slave_capacity,
                                              &pty->slave_head,
                                              &pty->slave_tail);
    mutex_unlock(&pty_lock);
    kfree(released);
    kfree(released_output);
    if (signal_number && signal_pgrp > 0)
        deliver_signal_to_pgrp(signal_pgrp, signal_number);
    descriptor_ready_notify_key(PTY_KEY(PTY_INDEX(fd)));
    return to_write;
}

ssize_t pty_slave_read(int fd, void *buf, size_t count, pty_read_wait_t *wait) {
    size_t available;
    size_t to_read;
    pty_t *pty;
    uint8_t *released;
    cc_t vmin;
    cc_t vtime;
    size_t required;
    int eof_delimiter;
    uint64_t now;
    uint64_t delay;

    if (wait) wait->wait_ticks = UINT64_MAX;
    mutex_lock(&pty_lock);
    pty = get_pty_by_slave(fd);
    if (!pty) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    if (pty->master_refs == 0) {
        mutex_unlock(&pty_lock);
        return 0;
    }
    if (count == 0) {
        mutex_unlock(&pty_lock);
        return 0;
    }
    eof_delimiter = 0;
    if (pty->termios.c_lflag & ICANON) {
        available = pty_slave_readable(pty, &eof_delimiter);
        if (!available && !eof_delimiter) {
            mutex_unlock(&pty_lock);
            return -11;
        }
    } else {
        available = buf_used(pty->master_head, pty->master_tail);
        vmin = pty->termios.c_cc[VMIN];
        vtime = pty->termios.c_cc[VTIME];
        required = vmin;
        if (required > count) required = count;

        if (wait && vtime && available < (required ? required : 1)) {
            if (!required || available) {
                now = tick_count;
                if (!wait->deadline ||
                    (required && wait->input_sequence != pty->master_sequence)) {
                    delay = ((uint64_t)vtime * pit_freq + 9) / 10;
                    wait->deadline = now + (delay ? delay : 1);
                    wait->input_sequence = pty->master_sequence;
                }
                if (now < wait->deadline) {
                    wait->wait_ticks = wait->deadline - now;
                    mutex_unlock(&pty_lock);
                    return -11;
                }
                required = 0;
            } else {
                wait->deadline = 0;
            }
        }
        if (!available || (wait && available < required)) {
            mutex_unlock(&pty_lock);
            return !required && (wait || !vtime) ? 0 : -11;
        }
    }
    to_read = (count < available) ? count : available;
    ring_copy_out(buf, pty->master_buf, pty->master_capacity, pty->master_head, to_read);
    pty->master_head += to_read;
    if (eof_delimiter && to_read == available) pty->master_head++;
    released = pty_detach_empty_buffer(&pty->master_buf,
                                       &pty->master_capacity,
                                       &pty->master_head,
                                       &pty->master_tail);
    
    mutex_unlock(&pty_lock);
    kfree(released);
    descriptor_ready_notify_key(PTY_KEY(PTY_INDEX(fd)));
    return to_read;
}

ssize_t pty_slave_write(int fd, const void *buf, size_t count) {
    size_t consumed;
    size_t output_size;
    size_t slot;
    size_t span;
    const uint8_t *src;
    size_t i;
    uint8_t c;
    pty_t *pty;

    mutex_lock(&pty_lock);
    pty = get_pty_by_slave(fd);
    if (!pty) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    if (pty->master_refs == 0) {
        mutex_unlock(&pty_lock);
        return -32;
    }
    
    if (count && pty->output_stop) {
        mutex_unlock(&pty_lock);
        return -11;
    }

    consumed = count;
    if (!count) goto done;
    src = buf;
    output_size = count;
    if ((pty->termios.c_oflag & OPOST) && (pty->termios.c_oflag & ONLCR)) {
        output_size = 0;
        for (consumed = 0; consumed < count; consumed++) {
            span = src[consumed] == '\n' ? 2 : 1;
            if (span > SIZE_MAX - output_size) break;
            output_size += span;
        }
    }
    if (pty_ensure_slave_buf(pty, output_size) < 0) {
        mutex_unlock(&pty_lock);
        return -12;
    }
    if (output_size == consumed) {
        ring_copy_in(pty->slave_buf, pty->slave_capacity, pty->slave_tail, src, consumed);
    } else {
        slot = pty->slave_tail % pty->slave_capacity;
        for (i = 0; i < consumed; i++) {
            c = src[i];
            if (c == '\n') {
                pty->slave_buf[slot] = '\r';
                if (++slot == pty->slave_capacity) slot = 0;
            }
            pty->slave_buf[slot] = c;
            if (++slot == pty->slave_capacity) slot = 0;
        }
    }
    pty->slave_tail += output_size;
    pty->slave_sequence += output_size;
done:
    mutex_unlock(&pty_lock);
    descriptor_ready_notify_key(PTY_KEY(PTY_INDEX(fd)));
    return consumed;
}

int pty_ioctl(int fd, unsigned long request, void *arg) {
    pty_t *pty;
    int index;
    int lock_value;
    int changed;
    int queue;
    int standard_flow;
    int previous_flow;
    uint8_t flow_char;
    pid_t signal_pgrp;
    size_t available;
    size_t readable;
    uint8_t *released_master;
    uint8_t *released_slave;

    changed = 0;
    signal_pgrp = 0;
    released_master = NULL;
    released_slave = NULL;

    mutex_lock(&pty_lock);
    pty = get_pty_by_master(fd);
    if (!pty) pty = get_pty_by_slave(fd);
    if (!pty) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    switch (request) {
        case TCGETS:
            if (arg) memcpy(arg, &pty->termios, sizeof(struct termios));
            break;
        case TCSETS:
        case TCSETSW:
        case TCSETSF:
            if (arg && memcmp(&pty->termios, arg,
                              sizeof(struct termios)) != 0) {
                previous_flow = pty_standard_flow(&pty->termios);
                memcpy(&pty->termios, arg, sizeof(struct termios));
                standard_flow = pty_standard_flow(&pty->termios);
                if (previous_flow != standard_flow)
                    pty_packet_event(pty, standard_flow ? TIOCPKT_DOSTOP : TIOCPKT_NOSTOP,
                                     TIOCPKT_DOSTOP | TIOCPKT_NOSTOP);
                if (!(pty->termios.c_iflag & IXON))
                    pty_set_flow(pty, PTY_FLOW_INPUT, 0);
                changed = 1;
            }
            if (request == TCSETSF && arg) {
                pty->master_head = pty->master_tail;
                released_master = pty_detach_empty_buffer(
                    &pty->master_buf, &pty->master_capacity,
                    &pty->master_head, &pty->master_tail);
                pty_packet_event(pty, TIOCPKT_FLUSHREAD, 0);
                changed = 1;
            }
            break;
        case TIOCGWINSZ:
            if (arg) memcpy(arg, &pty->winsize, sizeof(struct winsize));
            break;
        case TIOCSWINSZ:
            if (arg && memcmp(&pty->winsize, arg,
                              sizeof(struct winsize)) != 0) {
                memcpy(&pty->winsize, arg, sizeof(struct winsize));
                changed = 1;
                if (pty->pgrp > 0)
                    signal_pgrp = pty->pgrp;
            }
            break;
        case TIOCGPGRP:
            if (arg) *(pid_t *)arg = pty->pgrp;
            break;
        case FIONREAD:
            if (!arg) {
                mutex_unlock(&pty_lock);
                return -22;
            }
            if (get_pty_by_master(fd)) {
                available = buf_used(pty->slave_head, pty->slave_tail);
                readable = available;
            } else {
                readable = pty_slave_readable(pty, NULL);
            }
            if (readable > INT32_MAX) readable = INT32_MAX;
            *(int *)arg = (int)readable;
            break;
        case TIOCSPGRP:
            if (arg && *(pid_t *)arg <= 0) {
                mutex_unlock(&pty_lock);
                return -22;
            }
            if (arg && pty->pgrp != *(pid_t *)arg) {
                pty->pgrp = *(pid_t *)arg;
                changed = 1;
            }
            break;
        case TIOCGSID:
            if (arg) *(pid_t *)arg = pty->session;
            break;
        case TIOCSCTTY:
            if (pty->session != 0 &&
                pty->session != (current_task->sid ? current_task->sid :
                                 current_task->pid) &&
                current_task->euid != 0) {
                mutex_unlock(&pty_lock);
                return -1;
            }
            if (pty->session != (current_task->sid ? current_task->sid :
                                current_task->pid) ||
                pty->pgrp != (current_task->pgid ? current_task->pgid :
                              current_task->pid)) {
                pty->session = current_task->sid ? current_task->sid :
                               current_task->pid;
                pty->pgrp = current_task->pgid ? current_task->pgid :
                            current_task->pid;
                changed = 1;
            }
            break;
        case TIOCNOTTY:
            if (pty->session != 0 || pty->pgrp != 0) {
                pty->session = 0;
                pty->pgrp = 0;
                changed = 1;
            }
            break;
        case TCSBRK:
            break;
        case TCXONC:
            queue = (int)(uintptr_t)arg;
            if (queue < TCOOFF || queue > TCION) {
                mutex_unlock(&pty_lock);
                return -22;
            }
            if (queue == TCOOFF || queue == TCOON) {
                changed = pty_set_flow(pty, PTY_FLOW_IOCTL, queue == TCOOFF);
            } else {
                flow_char = pty->termios.c_cc[queue == TCIOFF ? VSTOP : VSTART];
                if (flow_char && pty_append_slave_output(pty, flow_char) < 0) {
                    mutex_unlock(&pty_lock);
                    return -12;
                }
                changed = flow_char != 0;
            }
            break;
        case TCFLSH:
            queue = (int)(uintptr_t)arg;
            if (queue < TCIFLUSH || queue > TCIOFLUSH) {
                mutex_unlock(&pty_lock);
                return -22;
            }
            if (queue == TCIFLUSH || queue == TCIOFLUSH) {
                pty->master_head = pty->master_tail;
                released_master = pty_detach_empty_buffer(
                    &pty->master_buf, &pty->master_capacity,
                    &pty->master_head, &pty->master_tail);
                pty_packet_event(pty, TIOCPKT_FLUSHREAD, 0);
                changed = 1;
            }
            if (queue == TCOFLUSH || queue == TCIOFLUSH) {
                pty->slave_head = pty->slave_tail;
                released_slave = pty_detach_empty_buffer(
                    &pty->slave_buf, &pty->slave_capacity,
                    &pty->slave_head, &pty->slave_tail);
                pty_packet_event(pty, TIOCPKT_FLUSHWRITE, 0);
                changed = 1;
            }
            break;
        case TIOCPKT:
        case TIOCGPKT:
            if (!arg || !get_pty_by_master(fd)) {
                mutex_unlock(&pty_lock);
                return -25;
            }
            if (request == TIOCGPKT) {
                *(int *)arg = pty->packet_mode;
            } else if (pty->packet_mode != (*(int *)arg != 0)) {
                pty->packet_mode = *(int *)arg != 0;
                pty->packet_status = 0;
                changed = 1;
            }
            break;
        case TIOCGPTN:
            if (!arg || !get_pty_by_master(fd)) {
                mutex_unlock(&pty_lock);
                return -22;
            }
            index = PTY_INDEX(fd);
            *(int *)arg = index;
            break;
        case TIOCSPTLCK:
            if (!arg || !get_pty_by_master(fd)) {
                mutex_unlock(&pty_lock);
                return -22;
            }
            lock_value = *(int *)arg;
            if (pty->unlocked != (lock_value ? 0 : 1)) {
                pty->unlocked = lock_value ? 0 : 1;
                changed = 1;
            }
            break;
        default:
            mutex_unlock(&pty_lock);
            return -22;
    }
    mutex_unlock(&pty_lock);
    kfree(released_master);
    kfree(released_slave);
    if (signal_pgrp > 0)
        deliver_signal_to_pgrp(signal_pgrp, 28);
    if (changed)
        descriptor_ready_notify_key(PTY_KEY(PTY_INDEX(fd)));
    return 0;
}

static void pty_release(pty_t *pty) {
    if (!pty || pty->master_refs != 0 || pty->slave_refs > 0) return;
    pty->in_use = 0;
    kfree(pty->master_buf);
    kfree(pty->slave_buf);
    pty->master_buf = NULL;
    pty->slave_buf = NULL;
    pty->master_capacity = 0;
    pty->slave_capacity = 0;
}

static void pty_reclaim_storage(void) {
    int new_capacity;
    pty_t *new_ptys;

    new_capacity = pty_capacity;
    while (new_capacity > 0 && !ptys[new_capacity - 1].in_use)
        new_capacity--;
    if (new_capacity == pty_capacity) return;
    if (new_capacity == 0) {
        kfree(ptys);
        ptys = NULL;
        pty_capacity = 0;
        return;
    }
    new_ptys = (pty_t *)krealloc(
        ptys, (size_t)new_capacity * sizeof(pty_t));
    if (!new_ptys) return;
    ptys = new_ptys;
    pty_capacity = new_capacity;
}

int pty_close_master(int fd) {
    pty_t *pty;
    pid_t pgrp;

    mutex_lock(&pty_lock);
    pty = get_pty_by_master(fd);
    if (!pty) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    if (pty->master_refs <= 0) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    pty->master_refs--;
    pgrp = !pty->master_refs && pty->session ? pty->pgrp : 0;
    if (!pty->master_refs) {
        pty->session = 0;
        pty->pgrp = 0;
    }
    pty_release(pty);
    pty_reclaim_storage();
    mutex_unlock(&pty_lock);
    if (pgrp > 0) {
        deliver_signal_to_pgrp(pgrp, 1);
        deliver_signal_to_pgrp(pgrp, 18);
    }
    descriptor_ready_notify();
    return 0;
}

int pty_close_slave(int fd) {
    pty_t *pty;

    mutex_lock(&pty_lock);
    pty = get_pty_by_slave(fd);
    if (!pty) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    if (pty->slave_refs <= 0) {
        mutex_unlock(&pty_lock);
        return -1;
    }
    pty->slave_refs--;
    pty_release(pty);
    pty_reclaim_storage();
    mutex_unlock(&pty_lock);
    descriptor_ready_notify();
    return 0;
}

int is_pty_master(int fd) {
    int found;

    mutex_lock(&pty_lock);
    found = get_pty_by_master(fd) != NULL;
    mutex_unlock(&pty_lock);
    return found;
}

int is_pty_slave(int fd) {
    int found;

    mutex_lock(&pty_lock);
    found = get_pty_by_slave(fd) != NULL;
    mutex_unlock(&pty_lock);
    return found;
}

int pty_has_data_for_master(int fd) {
    size_t available;
    pty_t *pty;

    mutex_lock(&pty_lock);
    pty = get_pty_by_master(fd);
    if (!pty) {
        mutex_unlock(&pty_lock);
        return 0;
    }
    available = buf_used(pty->slave_head, pty->slave_tail);
    available = pty->packet_status || available > 0 || pty->slave_refs == 0;
    mutex_unlock(&pty_lock);
    return available ? 1 : 0;
}

int pty_has_data_for_slave(int fd) {
    size_t available;
    pty_t *pty;
    int end_of_file;

    mutex_lock(&pty_lock);
    pty = get_pty_by_slave(fd);
    if (!pty) {
        mutex_unlock(&pty_lock);
        return 0;
    }
    available = pty_slave_readable(pty, &end_of_file);
    available = available > 0 || end_of_file || pty->master_refs == 0;
    mutex_unlock(&pty_lock);
    return available ? 1 : 0;
}

int pty_can_write(int fd) {
    pty_t *pty;
    int writable;

    mutex_lock(&pty_lock);
    pty = get_pty_by_master(fd);
    if (pty) {
        writable = pty->slave_refs > 0;
        mutex_unlock(&pty_lock);
        return writable;
    }
    pty = get_pty_by_slave(fd);
    if (pty) {
        writable = pty->master_refs > 0 && !pty->output_stop;
        mutex_unlock(&pty_lock);
        return writable;
    }
    mutex_unlock(&pty_lock);
    return 0;
}

uint64_t pty_poll_key(int fd) {
    uint64_t key;

    mutex_lock(&pty_lock);
    key = get_pty_by_master(fd) || get_pty_by_slave(fd) ? PTY_KEY(PTY_INDEX(fd)) : 0;
    mutex_unlock(&pty_lock);
    return key;
}

uint64_t pty_poll_sequence(int fd) {
    pty_t *pty;
    uint64_t sequence;

    mutex_lock(&pty_lock);
    pty = get_pty_by_master(fd);
    if (pty) sequence = pty->slave_sequence;
    else {
        pty = get_pty_by_slave(fd);
        sequence = pty ? pty->master_sequence : 0;
    }
    mutex_unlock(&pty_lock);
    return sequence;
}

int pty_poll_events(int fd) {
    int events;
    pty_t *pty;
    int end_of_file;

    mutex_lock(&pty_lock);
    pty = get_pty_by_master(fd);
    if (pty) {
        events = (buf_used(pty->slave_head, pty->slave_tail) > 0 ||
                  pty->slave_refs == 0) ? 0x01 : 0;
        if (pty->packet_status) events |= 0x03;
        if (pty->slave_refs > 0) events |= 0x04;
        if (pty->slave_refs == 0) events |= 0x10;
        mutex_unlock(&pty_lock);
        return events;
    }
    pty = get_pty_by_slave(fd);
    if (pty) {
        events = (pty_slave_readable(pty, &end_of_file) > 0 ||
                  end_of_file ||
                  pty->master_refs == 0) ? 0x01 : 0;
        if (pty->master_refs > 0 && !pty->output_stop) events |= 0x04;
        if (pty->master_refs == 0) events |= 0x10;
        mutex_unlock(&pty_lock);
        return events;
    }
    mutex_unlock(&pty_lock);
    return -1;
}

void KERNEL_INIT pty_init(void) {
    pty_capacity = 0;
    ptys = NULL;
    mutex_init(&pty_lock);
}
