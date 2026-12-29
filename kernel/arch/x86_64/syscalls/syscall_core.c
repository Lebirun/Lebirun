#include "syscall_defs.h"
#include <lebirun/ring_copy.h>
#include <lebirun/common.h>
#include <lebirun/mem_map.h>
#include <lebirun/cmdline.h>
#include <lebirun/panic.h>
#include <lebirun/evdev.h>
#include <lebirun/pit.h>
#include <lebirun/vring.h>
#include <lebirun/uaccess.h>

extern mutex_t print_lock;
extern void serial_write_direct(const char *buf, size_t len);
extern int task_has_pending_signals(void);
extern int socket_read(int fd, void *buf, int len);
extern int event_descriptor_write(int fd, const void *buffer, int length);
extern int event_descriptor_read(int fd, void *buffer, int length);

#define LINE_BUF_INITIAL 16
#define LINE_BUF_FALLBACK 256
static char **line_buffers;
static int *line_len;
static int *line_cursor;
static int *line_ready;
static int *line_last_cr;
static int *line_capacity;

#define SYS_RW_STACK_BUF 512
#define SYS_RW_HEAP_MIN 65536
static char ***history;
static int *history_count;
static int *history_browse;
static char **history_saved;
static int *history_saved_len;

static int *esc_state;
static int *esc_len;

static uint8_t *sys_rw_buffer(task_fd_t *tfd, uint64_t *size) {
    uint64_t max;
    uint8_t *buf;

    max = SYS_RW_HEAP_MIN;
    if (*size > max && tfd && tfd->type == FD_TYPE_FILE) {
        max = pfa_count_free() / 64 * PAGE_SIZE;
        if (max < SYS_RW_HEAP_MIN) max = SYS_RW_HEAP_MIN;
    }
    if (*size > max) *size = max;
    for (;;) {
        buf = *size >= PAGE_SIZE ? (uint8_t *)slab_page_alloc(*size) :
                                   (uint8_t *)kmalloc(*size);
        if (buf || *size <= SYS_RW_HEAP_MIN) return buf;
        *size /= 2;
    }
}

static void sys_rw_free(uint8_t *buf, uint64_t size) {
    if (size >= PAGE_SIZE) slab_page_free(buf, size);
    else kfree(buf);
}

static int syscall_core_interrupted(void) {
    return task_has_pending_signals();
}

static int *in_line_editing;
static int *serial_displayed_len;
static int syscall_console_count;

static char line_buffers_fallback[1][LINE_BUF_FALLBACK]
    KERNEL_INIT_OPTIONAL_BSS;
static char *line_buffers_fallback_ptr[1] KERNEL_INIT_OPTIONAL_BSS;
static int line_len_fallback[1] KERNEL_INIT_OPTIONAL_BSS;
static int line_cursor_fallback[1] KERNEL_INIT_OPTIONAL_BSS;
static int line_ready_fallback[1] KERNEL_INIT_OPTIONAL_BSS;
static int line_last_cr_fallback[1] KERNEL_INIT_OPTIONAL_BSS;
static int line_capacity_fallback[1] KERNEL_INIT_OPTIONAL_BSS;
static int history_count_fallback[1] KERNEL_INIT_OPTIONAL_BSS;
static int history_browse_fallback[1] KERNEL_INIT_OPTIONAL_BSS;
static int history_saved_len_fallback[1] KERNEL_INIT_OPTIONAL_BSS;
static int esc_state_fallback[1] KERNEL_INIT_OPTIONAL_BSS;
static int esc_len_fallback[1] KERNEL_INIT_OPTIONAL_BSS;
static int in_line_editing_fallback[1] KERNEL_INIT_OPTIONAL_BSS;
static int serial_displayed_len_fallback[1] KERNEL_INIT_OPTIONAL_BSS;
static int syscall_core_fallback_active = 1;

int syscall_core_fallback_reclaimable(void) {
    return !syscall_core_fallback_active;
}

static int syscall_core_console_count(void) {
    int count;

    count = syscall_console_count;
    if (count < 1) count = 1;
    return count;
}

static int syscall_core_clamp_console(int con_id) {
    int count;

    count = syscall_core_console_count();
    if (con_id < 0 || con_id >= count) con_id = console_get_current();
    if (con_id < 0 || con_id >= count) con_id = 0;
    return con_id;
}

typedef struct {
    tcflag_t input_flags;
    int last_cr;
    int escape;
} console_input_scan_t;

static int console_map_input(int c, tcflag_t flags, int *last_cr) {
    int raw_cr;

    if (flags & ISTRIP) c &= 0x7F;
    raw_cr = c == '\r';
    if ((flags & IGNCR) && raw_cr) {
        *last_cr = 0;
        return -1;
    }
    if ((flags & ICRNL) && raw_cr) c = '\n';
    else if ((flags & INLCR) && c == '\n') c = '\r';
    if (*last_cr && !raw_cr && c == '\n') {
        *last_cr = 0;
        return -1;
    }
    *last_cr = raw_cr && c == '\n';
    return c;
}

static int console_line_delimiter(int c, void *context) {
    console_input_scan_t *scan;

    scan = context;
    c = console_map_input(c, scan->input_flags, &scan->last_cr);
    if (c < 0) return 0;
    if (scan->escape == 1) {
        scan->escape = c == '[' ? 2 : 0;
    } else if (scan->escape == 2) {
        if (c < '0' || c > '9') scan->escape = 0;
    } else if (c == 27) {
        scan->escape = 1;
    } else {
        return c == '\n' || c == '\r' || c == 4 || c == 3;
    }
    return 0;
}

int syscall_console_readable(int console_id) {
    console_input_scan_t scan;
    struct kernel_termios *termios;

    console_id = syscall_core_clamp_console(console_id);
    if (!tty_termios) return 0;
    termios = &tty_termios[console_id];
    if (!(termios->c_lflag & ICANON)) return keyboard_has_data_for(console_id);
    if (line_ready && line_ready[console_id]) return 1;
    scan.input_flags = termios->c_iflag;
    scan.last_cr = line_last_cr ? line_last_cr[console_id] : 0;
    scan.escape = esc_state ? esc_state[console_id] : 0;
    return keyboard_scan_for(console_id, console_line_delimiter, &scan);
}


static int syscall_core_valid_console(int con_id) {
    return con_id >= 0 && con_id < syscall_core_console_count();
}

static int history_tables_ready(void) {
    uint64_t count;

    if (history) return 1;
    count = (uint64_t)syscall_core_console_count();
    history = (char ***)kmalloc(count * sizeof(*history));
    if (!history) return 0;
    memset(history, 0, count * sizeof(*history));
    return 1;
}

static int history_console_ready(int con_id) {
    if (!syscall_core_valid_console(con_id)) return 0;
    if (!history_tables_ready()) return 0;
    return 1;
}

static int line_buffer_ready(int con_id) {
    if (!syscall_core_valid_console(con_id)) return 0;
    if (!line_buffers) return 0;
    if (!line_buffers[con_id]) {
        line_buffers[con_id] = (char *)kmalloc(LINE_BUF_INITIAL);
        if (!line_buffers[con_id]) return 0;
        memset(line_buffers[con_id], 0, LINE_BUF_INITIAL);
        line_capacity[con_id] = LINE_BUF_INITIAL;
    }
    return 1;
}

static int line_buffer_reserve(int con_id, int needed) {
    char *grown;
    int capacity;
    int new_capacity;

    if (!line_buffer_ready(con_id)) return 0;
    if (needed <= line_capacity[con_id]) return 1;
    if (needed < 0) return 0;
    capacity = line_capacity[con_id];
    if (capacity < 1) capacity = 1;
    new_capacity = capacity;
    while (new_capacity < needed) {
        if (new_capacity > INT32_MAX / 2) {
            new_capacity = needed;
            break;
        }
        new_capacity *= 2;
    }
    grown = (char *)krealloc(line_buffers[con_id], (uint64_t)new_capacity);
    if (!grown) return 0;
    line_buffers[con_id] = grown;
    line_capacity[con_id] = new_capacity;
    return 1;
}

void syscall_core_flush_tty_input(int con_id) {
    if (!syscall_core_valid_console(con_id)) return;
    if (!line_buffers || !line_len || !line_cursor || !line_ready) return;
    line_len[con_id] = 0;
    line_cursor[con_id] = 0;
    line_ready[con_id] = 0;
    if (line_last_cr) line_last_cr[con_id] = 0;
    if (esc_state) esc_state[con_id] = 0;
    if (esc_len) esc_len[con_id] = 0;
    if (in_line_editing) in_line_editing[con_id] = 0;
    if (serial_displayed_len) serial_displayed_len[con_id] = 0;
    if (line_buffers[con_id] && line_capacity[con_id] > 0)
        memset(line_buffers[con_id], 0, (uint64_t)line_capacity[con_id]);
}

static int user_range_mapped_locked(uint64_t addr, uint64_t len, int empty_mapped) {
    uint64_t end;
    uint64_t p;
    uint64_t pd;
    uint64_t phys;

    if (len == 0) return empty_mapped;
    if (!current_task) return 0;
    if (addr < 0x1000 || addr >= KERNEL_VMA) return 0;
    if (addr + len < addr || addr + len > KERNEL_VMA) return 0;
    pd = current_task->cr3 ? current_task->cr3 : current_task->pml4_phys;
    if (!pd) return 0;

    end = addr + len - 1;
    p = addr & ~0xFFFULL;
    while (p <= end) {
        if (vmm_get_phys_in_pml4(pd, p) == 0) {
            if (!task_handle_file_page_fault(current_task, p)) {
                if ((p >= USER_STACK_FLOOR && p < USER_STACK_TOP) ||
                        (p >= 0x1000u && p < current_task->vm->user_brk)) {
                    phys = pfa_alloc();
                    if (!phys) return 0;
                    pmm_zero_page_phys(phys);
                    vmm_map_page_in_pml4(pd, p, phys, 0x7);
                    if (vmm_get_phys_in_pml4(pd, p) == 0) {
                        pfa_free(phys);
                        return 0;
                    }
                    current_task->vm->user_pages_count++;
                } else {
                    return 0;
                }
            }
            if (vmm_get_phys_in_pml4(pd, p) == 0) return 0;
        }
        if (p + 0x1000ULL <= p) return 0;
        p += 0x1000ULL;
    }
    return 1;
}

int syscall_user_range_mapped(uint64_t addr, uint64_t len, int empty_mapped) {
    int result;

    if (!current_task) return 0;
    task_vm_lock(current_task);
    result = user_range_mapped_locked(addr, len, empty_mapped);
    task_vm_unlock(current_task);
    if (result) user_access_begin();
    return result;
}

int syscall_user_range_present(uint64_t addr, uint64_t len,
                               int empty_mapped, int fallback_pd) {
    uint64_t end;
    uint64_t page;
    uint64_t last;
    uint64_t pd;

    if (!current_task) return 0;
    if (len == 0) return empty_mapped;
    if (addr < 0x1000 || addr >= KERNEL_VMA) return 0;
    end = addr + len - 1;
    if (end < addr || end >= KERNEL_VMA) return 0;
    pd = current_task->cr3;
    if (!pd && fallback_pd) pd = current_task->pml4_phys;
    if (!pd) return 0;
    page = addr & ~0xFFFULL;
    last = end & ~0xFFFULL;
    for (;;) {
        if (!vmm_get_phys_in_pml4(pd, page)) return 0;
        if (page == last) break;
        page += PAGE_SIZE;
    }
    user_access_begin();
    return 1;
}

static void serial_write_move_back(int n) {
    char esc[16];
    int digits;
    int temp;
    int esc_len_local;
    if (n <= 0) return;
    esc[0] = '\033';
    esc[1] = '[';
    digits = 0;
    temp = n;
    do { digits++; temp /= 10; } while (temp > 0);
    esc_len_local = 2 + digits + 1;
    temp = n;
    {
        int d = 2 + digits - 1;
        do { esc[d--] = '0' + (temp % 10); temp /= 10; } while (temp > 0);
    }
    esc[2 + digits] = 'D';
    serial_write_direct(esc, (size_t)esc_len_local);
}

static void tty_echo_char(int con_id, char c) {
    framebuffer_t *fb = fb_get();
    if (fb && (fb->font || fb->cols) && console_is_initialized()) {
        if (con_id == 0 && in_line_editing[0]) {
            console_write_to_fb_only(con_id, &c, 1);
        } else {
            console_write_to(con_id, &c, 1);
        }
    } else {
        terminal_putchar(c);
    }
}

static void tty_echo_str(int con_id, const char *s, int len) {
    framebuffer_t *fb = fb_get();
    if (fb && (fb->font || fb->cols) && console_is_initialized()) {
        if (con_id == 0 && in_line_editing[0]) {
            console_write_to_fb_only(con_id, s, (size_t)len);
        } else {
            console_write_to(con_id, s, (size_t)len);
        }
    } else {
        int i;
        for (i = 0; i < len; i++) terminal_putchar(s[i]);
    }
}

static void serial_redraw_line(int con_id) {
    if (!syscall_core_valid_console(con_id)) return;
    if (con_id != 0) return;
    serial_write_move_back(serial_displayed_len[con_id]);
    serial_write_direct("\033[K", 3);
    if (line_len[con_id] > 0) {
        serial_write_direct(line_buffers[con_id], (size_t)line_len[con_id]);
    }
    serial_displayed_len[con_id] = line_len[con_id];
    if (line_cursor[con_id] < line_len[con_id]) {
        serial_write_move_back(line_len[con_id] - line_cursor[con_id]);
    }
}

static void line_redraw_from_cursor(int con_id, int echo) {
    int i;
    int trailing;
    if (!syscall_core_valid_console(con_id)) return;
    if (!echo) return;
    for (i = line_cursor[con_id]; i < line_len[con_id]; i++) {
        tty_echo_char(con_id, line_buffers[con_id][i]);
    }
    trailing = line_len[con_id] - line_cursor[con_id];
    tty_echo_char(con_id, ' ');
    for (i = 0; i <= trailing; i++) {
        tty_echo_str(con_id, "\033[D", 3);
    }
}

static void history_add(int con_id, const char *line, int len) {
    char *entry;
    char **entries;
    int copy_len;

    if (!syscall_core_valid_console(con_id)) return;
    if (len <= 0) return;
    if (len == 1 && line[0] == '\n') return;
    if (!history_console_ready(con_id)) return;
    copy_len = len;
    if (copy_len > 0 && line[copy_len - 1] == '\n') copy_len--;
    if (copy_len <= 0) return;
    entry = (char *)kmalloc((uint64_t)copy_len + 1);
    if (!entry) return;
    memcpy(entry, line, copy_len);
    entry[copy_len] = '\0';
    if (history_count[con_id] == INT32_MAX ||
        (uint64_t)(history_count[con_id] + 1) >
        SIZE_MAX / sizeof(*entries)) {
        kfree(entry);
        return;
    }
    entries = (char **)krealloc(history[con_id],
                                (uint64_t)(history_count[con_id] + 1) *
                                sizeof(*entries));
    if (!entries) {
        kfree(entry);
        return;
    }
    history[con_id] = entries;
    history[con_id][history_count[con_id]] = entry;
    history_count[con_id]++;
}

static void history_replace_line(int con_id, const char *new_line, int new_len, int echo) {
    int i;

    if (!syscall_core_valid_console(con_id)) return;
    for (i = line_cursor[con_id]; i > 0; i--) {
        if (echo) tty_echo_str(con_id, "\033[D", 3);
    }
    for (i = 0; i < line_len[con_id]; i++) {
        if (echo) tty_echo_char(con_id, ' ');
    }
    for (i = 0; i < line_len[con_id]; i++) {
        if (echo) tty_echo_str(con_id, "\033[D", 3);
    }
    if (new_len < 0 || new_len == INT32_MAX) return;
    if (!line_buffer_reserve(con_id, new_len + 1)) return;
    memcpy(line_buffers[con_id], new_line, new_len);
    line_len[con_id] = new_len;
    line_cursor[con_id] = new_len;
    if (echo) tty_echo_str(con_id, new_line, new_len);
}

static int history_save_line(int con_id, const char *line, int len) {
    char *saved;
    uint64_t count;

    if (!syscall_core_valid_console(con_id)) return 0;
    count = (uint64_t)syscall_core_console_count();
    if (!history_saved) {
        history_saved = (char **)kmalloc(count * sizeof(*history_saved));
        if (!history_saved) return 0;
        memset(history_saved, 0, count * sizeof(*history_saved));
    }
    saved = (char *)kmalloc((uint64_t)len + 1);
    if (!saved) return 0;
    if (len > 0) memcpy(saved, line, len);
    saved[len] = '\0';
    if (history_saved[con_id]) kfree(history_saved[con_id]);
    history_saved[con_id] = saved;
    history_saved_len[con_id] = len;
    return 1;
}

static int syscall_core_vfs_name_is(const char name[VFS_MAX_NAME], const char *lit) {
    size_t n;

    n = strlen(lit);
    if (n >= VFS_MAX_NAME) return 0;
    if (memcmp(name, lit, n) != 0) return 0;
    return name[n] == '\0';
}

static int syscall_core_vfs_name_is_tty(const char name[VFS_MAX_NAME]) {
    int i;

    if (syscall_core_vfs_name_is(name, "tty")) return 1;
    if (name[0] != 't' || name[1] != 't' || name[2] != 'y') return 0;
    i = 3;
    if (name[i] < '0' || name[i] > '9') return 0;
    while (name[i] >= '0' && name[i] <= '9') i++;
    return name[i] == '\0';
}

static int syscall_core_vfs_name_is_stdio_alias(const char name[VFS_MAX_NAME]) {
    if (syscall_core_vfs_name_is(name, "stdout")) return 1;
    if (syscall_core_vfs_name_is(name, "stderr")) return 1;
    return 0;
}

static int syscall_core_fd_is_console_output(int fd, task_fd_t *tfd) {
    vfs_node_t *node;
    uint64_t type;

    if (fd != 1 && fd != 2) return 0;
    if (!tfd) return 1;
    if (tfd->type == FD_TYPE_STDOUT || tfd->type == FD_TYPE_STDERR) return 1;
    if (tfd->type != FD_TYPE_FILE || !tfd->node) return 0;
    node = (vfs_node_t *)tfd->node;
    type = VFS_GET_TYPE(node->flags);
    if (type == VFS_CHARDEVICE &&
            (syscall_core_vfs_name_is_tty(vfs_node_name(node)) ||
             syscall_core_vfs_name_is(vfs_node_name(node), "console"))) {
        return 1;
    }
    if (type == VFS_SYMLINK && syscall_core_vfs_name_is_stdio_alias(vfs_node_name(node))) return 1;
    return 0;
}

static int sys_exit(int code, const char *unused1, int unused2) {
    (void)unused1;
    (void)unused2;
    asm volatile("cli");
    asm volatile("sti");
    task_exit_deferred((uint8_t)code);
    schedule();
    for (;;) asm volatile ("hlt");
    return 0;
}

static int sys_exit_group(int code) {
    task_exit_group((uint8_t)code);
    return 0;
}

static int syscall_core_console_write_user(const char *buf, int len) {
    uint64_t buf_addr;
    uint64_t active_cr3;
    uint64_t expected_cr3;
    uint64_t remaining;
    uint64_t total;
    uint64_t chunk;
    uint8_t stack_buf[64];
    int con_id;
    int written;
    framebuffer_t *fb;

    buf_addr = (uint64_t)buf;
    active_cr3 = read_cr3() & ~0xFFFULL;
    expected_cr3 = current_task ? current_task->pml4_phys & ~0xFFFULL : 0;
    if (expected_cr3 && active_cr3 != expected_cr3) {
        kernel_panic_custom("SYSCALL ADDRESS SPACE",
                            "pid=%d active=0x%lX expected=0x%lX",
                            current_task->pid, active_cr3, expected_cr3);
    }
    remaining = (uint64_t)len;
    total = 0;
    con_id = current_task ? current_task->console_id : 0;
    con_id = syscall_core_clamp_console(con_id);
    fb = fb_get();
    while (remaining > 0) {
        while (tty_output_is_stopped(con_id)) {
            sleep_ticks(1);
            if (task_has_pending_signals())
                return total ? (int)total : -EINTR;
        }
        chunk = remaining;
        if (fb && (fb->font || fb->cols) && console_is_initialized()) {
            if (chunk > PAGE_SIZE) chunk = PAGE_SIZE;
            written = console_write_from_user(con_id, (const char *)(buf_addr + total),
                                              (size_t)chunk);
            if (written < 0) return total ? (int)total : written;
            if (!written) return total ? (int)total : -ENOMEM;
            chunk = (size_t)written;
        } else {
            if (chunk > sizeof(stack_buf)) chunk = sizeof(stack_buf);
            if (copy_from_user(stack_buf, (const void *)(buf_addr + total),
                               (size_t)chunk) != 0)
                return total ? (int)total : -EFAULT;
            asm volatile("cli" ::: "memory");
            terminal_write((const char *)stack_buf, (size_t)chunk);
            asm volatile("sti" ::: "memory");
        }
        total += chunk;
        remaining -= chunk;
        if (remaining && chunk == PAGE_SIZE) yield();
    }
    return len;
}

static int pipe_resize_buffer(pipe_t *pipe, uint64_t required);

static void pipe_shrink_after_read(pipe_t *pipe) {
    uint64_t target;

    if (!pipe || !pipe->buffer || pipe->buf_size == 0) return;
    if (pipe->count == 0) {
        kfree(pipe->buffer);
        pipe->buffer = NULL;
        pipe->buf_size = 0;
        pipe->read_pos = 0;
        pipe->write_pos = 0;
        return;
    }
    if (pipe->count > pipe->buf_size / 4) return;
    target = pipe->count * 2;
    if (target >= pipe->buf_size) return;
    pipe_resize_buffer(pipe, target);
}

static int pipe_resize_buffer(pipe_t *pipe, uint64_t required) {
    uint8_t *new_buffer;
    uint64_t capacity;
    uint64_t first;

    if (!pipe) return -ENOMEM;
    if (required == pipe->buf_size || required == 0) return 0;
    if (required < pipe->count || required > SIZE_MAX) return -ENOMEM;
    capacity = required;
    if (required > pipe->buf_size && pipe->buf_size <= SIZE_MAX / 2 &&
        capacity < pipe->buf_size * 2)
        capacity = pipe->buf_size * 2;
    if (capacity > PIPE_CAPACITY && required <= PIPE_CAPACITY)
        capacity = PIPE_CAPACITY;
    new_buffer = (uint8_t *)kmalloc(capacity);
    if (!new_buffer) return -ENOMEM;
    if (pipe->count) {
        first = pipe->buf_size - pipe->read_pos;
        if (first > pipe->count) first = pipe->count;
        memcpy(new_buffer, pipe->buffer + pipe->read_pos, first);
        memcpy(new_buffer + first, pipe->buffer, pipe->count - first);
    }
    kfree(pipe->buffer);
    pipe->buffer = new_buffer;
    pipe->buf_size = capacity;
    pipe->read_pos = 0;
    pipe->write_pos = pipe->count == capacity ? 0 : pipe->count;
    return 0;
}

struct iovec {
    void *iov_base;
    uint64_t iov_len;
};

static int sys_rw_copy_vectors(const struct iovec *vectors, int count,
                             uint8_t *buffer, size_t length, int write) {
    struct iovec vector;
    size_t done;
    size_t chunk;
    int result;
    int i;

    for (done = 0, i = 0; i < count && done < length; i++, done += chunk) {
        if (copy_from_user(&vector, &vectors[i], sizeof(vector)) < 0)
            return done ? (int)done : -EFAULT;
        chunk = vector.iov_len;
        if (chunk > length - done) chunk = length - done;
        if (!chunk) continue;
        result = write ? copy_from_user(buffer + done, vector.iov_base, chunk) :
                         copy_to_user(vector.iov_base, buffer + done, chunk);
        if (result < 0) return done ? (int)done : -EFAULT;
    }
    return (int)done;
}

int syscall_pipe_write_kernel(pipe_t *pipe, const uint8_t *buffer, uint64_t chunk,
                              uint64_t atomic_size, int nonblocking) {
    uint64_t done;
    uint64_t space;
    uint64_t bytes;
    uint64_t first;
    uint64_t pipe_flags;

    done = 0;
    while (done < chunk) {
        pipe_flags = pipe_lock_irqsave(pipe);
        if (pipe->readers <= 0) {
            pipe_unlock_irqrestore(pipe, pipe_flags);
            return done ? (int)done : -EPIPE;
        }
        bytes = chunk - done;
        bytes = bytes > PIPE_CAPACITY - pipe->count ? PIPE_CAPACITY :
                pipe->count + bytes;
        if (bytes > pipe->buf_size &&
            pipe_resize_buffer(pipe, bytes) < 0 &&
            (!pipe->buf_size || (atomic_size && pipe->buf_size < atomic_size))) {
            pipe_unlock_irqrestore(pipe, pipe_flags);
            return done ? (int)done : -ENOMEM;
        }
        if (!pipe->buffer || pipe->buf_size == 0) {
            pipe_unlock_irqrestore(pipe, pipe_flags);
            return done ? (int)done : -EIO;
        }
        space = pipe->buf_size - pipe->count;
        if (space == 0 || space < atomic_size) {
            if (nonblocking) {
                pipe_unlock_irqrestore(pipe, pipe_flags);
                return done ? (int)done : -EAGAIN;
            }
            lock_scheduler();
            waitq_add(&pipe->write_waitq, current_task);
            if (syscall_core_interrupted()) wake_task(current_task);
            unlock_scheduler();
            pipe_unlock_irqrestore(pipe, pipe_flags);
            schedule();
            if (syscall_core_interrupted()) return done ? (int)done : -EINTR;
            continue;
        }
        bytes = chunk - done;
        if (bytes > space) bytes = space;
        first = pipe->buf_size - pipe->write_pos;
        if (first > bytes) first = bytes;
        memcpy(pipe->buffer + pipe->write_pos, buffer + done, first);
        memcpy(pipe->buffer, buffer + done + first, bytes - first);
        if (first == pipe->buf_size - pipe->write_pos)
            pipe->write_pos = bytes - first;
        else
            pipe->write_pos += bytes;
        pipe->count += bytes;
        pipe->read_sequence++;
        done += bytes;
        if (pipe->read_waitq.head) waitq_wake_all(&pipe->read_waitq);
        pipe_unlock_irqrestore(pipe, pipe_flags);
        descriptor_ready_notify_key((uint64_t)(uintptr_t)pipe);
    }
    return (int)done;
}

static void pipe_consume_locked(pipe_t *pipe, size_t count) {
    pipe->read_pos = (pipe->read_pos + count) % pipe->buf_size;
    pipe->count -= count;
    pipe_shrink_after_read(pipe);
    pipe->write_sequence++;
    waitq_wake_all(&pipe->write_waitq);
}

int syscall_pipe_peek_kernel(pipe_t *pipe, void *buffer, size_t count, int nonblock) {
    uint64_t flags;
    uint64_t generation;

    for (;;) {
        generation = descriptor_ready_generation();
        flags = pipe_lock_irqsave(pipe);
        if (!pipe->read_reserved && pipe->count) {
            if (count > pipe->count) count = pipe->count;
            ring_copy_out(buffer, pipe->buffer, pipe->buf_size, pipe->read_pos, count);
            pipe->read_reserved = 1;
            pipe_unlock_irqrestore(pipe, flags);
            return (int)count;
        }
        if (!pipe->count && !pipe->writers) {
            pipe_unlock_irqrestore(pipe, flags);
            return 0;
        }
        pipe_unlock_irqrestore(pipe, flags);
        if (nonblock) return -EAGAIN;
        if (syscall_core_interrupted()) return -EINTR;
        descriptor_ready_wait_key(generation, UINT64_MAX, (uint64_t)(uintptr_t)pipe);
    }
}

void syscall_pipe_finish_read(pipe_t *pipe, size_t count) {
    uint64_t flags;

    flags = pipe_lock_irqsave(pipe);
    if (count) pipe_consume_locked(pipe, count);
    pipe->read_reserved = 0;
    waitq_wake_all(&pipe->read_waitq);
    pipe_unlock_irqrestore(pipe, flags);
    descriptor_ready_notify_key((uint64_t)(uintptr_t)pipe);
}

int syscall_pipe_transfer(pipe_t *in, pipe_t *out, size_t len, int nonblock,
                          int consume) {
    pipe_t *first;
    pipe_t *second;
    uint64_t first_flags;
    uint64_t second_flags;
    uint64_t generation;
    uint64_t count;
    uint64_t part;
    int result;

    first = (uintptr_t)in < (uintptr_t)out ? in : out;
    second = first == in ? out : in;
    for (;;) {
        generation = descriptor_ready_generation();
        first_flags = pipe_lock_irqsave(first);
        second_flags = pipe_lock_irqsave(second);
        result = -EAGAIN;
        if (!out->readers) {
            result = -EPIPE;
        } else if (!in->count && !in->writers) {
            result = 0;
        } else if (!in->read_reserved && in->count && out->count < PIPE_CAPACITY) {
            count = len < in->count ? len : in->count;
            if (count > PIPE_CAPACITY - out->count) count = PIPE_CAPACITY - out->count;
            if (out->buf_size < out->count + count)
                pipe_resize_buffer(out, out->count + count);
            if (count > out->buf_size - out->count) count = out->buf_size - out->count;
            if (count) {
                part = in->buf_size - in->read_pos;
                if (part > count) part = count;
                ring_copy_in(out->buffer, out->buf_size, out->write_pos,
                             in->buffer + in->read_pos, part);
                ring_copy_in(out->buffer, out->buf_size, out->write_pos + part,
                             in->buffer, count - part);
                out->write_pos = (out->write_pos + count) % out->buf_size;
                out->count += count;
                out->read_sequence++;
                waitq_wake_all(&out->read_waitq);
                if (consume) pipe_consume_locked(in, count);
                result = (int)count;
            } else if (!out->buf_size) {
                result = -ENOMEM;
            }
        }
        pipe_unlock_irqrestore(second, second_flags);
        pipe_unlock_irqrestore(first, first_flags);
        if (result > 0) {
            descriptor_ready_notify_key((uint64_t)(uintptr_t)out);
            if (consume) descriptor_ready_notify_key((uint64_t)(uintptr_t)in);
        }
        if (result != -EAGAIN || nonblock) return result;
        if (syscall_core_interrupted()) return -EINTR;
        descriptor_ready_wait_borrowed_keys(generation, UINT64_MAX, NULL, 0);
    }
}

static int __attribute__((optimize("Oz"))) sys_write_impl(
        int fd, const char *buf, int len, const task_fd_t *append_fd,
        const struct iovec *vectors, int vector_count) {
    uint64_t buf_addr;
    uint64_t work_size;
    uint64_t remaining;
    uint64_t total;
    uint64_t chunk;
    uint64_t bytes;
    task_fd_io_t append_io __attribute__((cleanup(task_fd_io_end))) = {0};
    uint64_t generation;
    uint64_t position;
    int append;
    uint8_t stack_buf[SYS_RW_STACK_BUF];
    uint8_t *kbuf;
    int heap_buf;
    int result;
    int console_output;
    task_fd_t *tfd;
    vfs_node_t *node;
    pipe_t *p;
    int pty_endpoint;
    uint8_t kernel_stage;

    if (len == 0) return 0;
    if (!buf && !vectors) return -EFAULT;
    if (len < 0) return -EINVAL;
    buf_addr = (uint64_t)buf;
    if (!vectors && (buf_addr >= KERNEL_VMA || buf_addr < 0x1000 ||
        buf_addr + (uint64_t)len < buf_addr || buf_addr + (uint64_t)len >= KERNEL_VMA))
        return -EFAULT;
    tfd = task_fd_get(current_task, fd);
    if (tfd && tfd->type == FD_TYPE_PATH) return -EBADF;
    if (vectors && (!tfd || tfd->type == FD_TYPE_PIPE_R ||
                    !FD_TYPE_IS_PIPE(tfd->type))) return -EBADF;
    if (append_fd && (!tfd || tfd->identity != append_fd->identity ||
                      tfd->node != append_fd->node)) return -EBADF;
    if (event_descriptor_is_entry(tfd))
        return event_descriptor_write(fd, buf, len);
    console_output = syscall_core_fd_is_console_output(fd, tfd);

    if (console_output) {
        return syscall_core_console_write_user(buf, len);
    }

    pty_endpoint = tfd && FD_TYPE_IS_PTY(tfd->type) ?
        pty_task_endpoint(fd) : -1;
    if (pty_endpoint >= 0) {
        kernel_stage = current_task->kernel_stage;
        current_task->kernel_stage = TASK_KERNEL_STAGE_PTY_WRITE;
        total = 0;
        remaining = (uint64_t)len;
        while (remaining > 0) {
            chunk = remaining;
            if (chunk > sizeof(stack_buf)) chunk = sizeof(stack_buf);
            if (copy_from_user(stack_buf,
                               (const void *)(uintptr_t)(buf_addr + total),
                               (size_t)chunk) < 0) {
                current_task->kernel_stage = kernel_stage;
                if (total > 0) return (int)total;
                return -EFAULT;
            }
            for (;;) {
                generation = descriptor_ready_generation();
                if (tfd->type == FD_TYPE_PTY_MASTER)
                    result = (int)pty_master_write(pty_endpoint, stack_buf,
                                                   (size_t)chunk);
                else
                    result = (int)pty_slave_write(pty_endpoint, stack_buf,
                                                  (size_t)chunk);
                if (result != -EAGAIN || total ||
                    (task_fd_status_flags(tfd) & VFS_O_NONBLOCK))
                    break;
                descriptor_ready_wait_borrowed_keys(generation, UINT64_MAX,
                                                    NULL, 0);
                if (syscall_core_interrupted()) {
                    result = -EINTR;
                    break;
                }
            }
            if (result <= 0) {
                current_task->kernel_stage = kernel_stage;
                if (total > 0) return (int)total;
                return result;
            }
            total += (uint64_t)result;
            remaining -= (uint64_t)result;
            if ((uint64_t)result < chunk) break;
        }
        current_task->kernel_stage = kernel_stage;
        return (int)total;
    }

    if (tfd && tfd->type == FD_TYPE_SOCKET && socket_datagram_fd(fd))
        return socket_write_user(fd, buf, len);

    work_size = (uint64_t)len;
    heap_buf = 0;
    if (work_size <= SYS_RW_STACK_BUF) {
        kbuf = stack_buf;
    } else {
        kbuf = sys_rw_buffer(tfd, &work_size);
        if (!kbuf) return -ENOMEM;
        heap_buf = 1;
    }

    total = 0;
    remaining = (uint64_t)len;

    if (tfd && tfd->type == FD_TYPE_SOCKET) {
        while (remaining > 0) {
            chunk = remaining;
            if (chunk > work_size) chunk = work_size;
            if (copy_from_user(kbuf, (const void *)(buf_addr + total), chunk) < 0) {
                if (heap_buf) sys_rw_free(kbuf, work_size);
                if (total > 0) return (int)total;
                return -EFAULT;
            }
            result = socket_write(fd, kbuf, (int)chunk);
            if (result <= 0) {
                if (heap_buf) sys_rw_free(kbuf, work_size);
                if (total > 0) return (int)total;
                if (result == 0) return -EIO;
                if (result == -EPIPE) deliver_signal_to_task(current_task, 13);
                return result;
            }
            total += (uint64_t)result;
            remaining -= (uint64_t)result;
            if ((uint64_t)result < chunk) break;
        }
        if (heap_buf) sys_rw_free(kbuf, work_size);
        return (int)total;
    }

    if (tfd) {
        if (tfd->type == FD_TYPE_PIPE_W || tfd->type == FD_TYPE_PIPE_RW) {
            p = (pipe_t *)tfd->private_data;
            if (!p) {
                if (heap_buf) sys_rw_free(kbuf, work_size);
                return -EBADF;
            }
            while (remaining > 0) {
                chunk = remaining;
                if (chunk > work_size) chunk = work_size;
                result = vectors ? sys_rw_copy_vectors(vectors, vector_count, kbuf, chunk, 1) :
                                   copy_from_user(kbuf, (const void *)(buf_addr + total), chunk);
                if (result < 0 || (vectors && (uint64_t)result != chunk)) {
                    if (heap_buf) sys_rw_free(kbuf, work_size);
                    if (total > 0) return (int)total;
                    return -EFAULT;
                }
                result = syscall_pipe_write_kernel(p, kbuf, chunk,
                    (uint64_t)len <= PIPE_BUF_SIZE ? (uint64_t)len : 0,
                    (task_fd_status_flags(tfd) & VFS_O_NONBLOCK) != 0);
                if (result < 0 || (uint64_t)result < chunk) {
                    if (heap_buf) sys_rw_free(kbuf, work_size);
                    if (result > 0) return (int)(total + (uint64_t)result);
                    if (total) return (int)total;
                    if (result == -EPIPE) deliver_signal_to_task(current_task, 13);
                    return result;
                }
                total += chunk;
                remaining -= chunk;
            }
            if (heap_buf) sys_rw_free(kbuf, work_size);
            return (int)total;
        }
        if (tfd->type == FD_TYPE_FILE && tfd->node) {
            if ((tfd->flags & 3) == VFS_O_RDONLY) {
                if (heap_buf) sys_rw_free(kbuf, work_size);
                return -EBADF;
            }
            node = (vfs_node_t *)tfd->node;
            append = append_fd || ((task_fd_status_flags(tfd) & VFS_O_APPEND) &&
                                   VFS_GET_TYPE(node->flags) == VFS_FILE);
            if (append && !append_fd) {
                user_access_ok(buf, len, UACCESS_READ);
                user_access_end();
                task_fd_io_begin_node(&append_io, node);
            }
            position = append ? node->length : task_fd_position_get(tfd);
            while (remaining > 0) {
                chunk = remaining;
                if (chunk > work_size) chunk = work_size;
                result = append ?
                    copy_from_user_nofault(kbuf, (const void *)(buf_addr + total), chunk) :
                    copy_from_user(kbuf, (const void *)(buf_addr + total), chunk);
                if (result < 0) {
                    if (heap_buf) sys_rw_free(kbuf, work_size);
                    if (total) task_fd_position_set(tfd, position + total);
                    return total ? (int)total : -EFAULT;
                }
                bytes = vfs_write(node, position + total, chunk, kbuf);
                if ((int64_t)bytes < 0 && (int64_t)bytes >= -4095) {
                    if (heap_buf) sys_rw_free(kbuf, work_size);
                    if (total) task_fd_position_set(tfd, position + total);
                    return total ? (int)total : (int)(int64_t)bytes;
                }
                if (bytes == 0) {
                    if (heap_buf) sys_rw_free(kbuf, work_size);
                    if (total > 0) {
                        task_fd_position_set(tfd, position + total);
                        return (int)total;
                    }
                    return -EIO;
                }
                total += bytes;
                remaining -= bytes;
                if (bytes < chunk) break;
            }
            task_fd_position_set(tfd, position + total);
            if (heap_buf) sys_rw_free(kbuf, work_size);
            return (int)total;
        }
        if (tfd->type != FD_TYPE_STDOUT && tfd->type != FD_TYPE_STDERR) {
            if (heap_buf) sys_rw_free(kbuf, work_size);
            return -EBADF;
        }
    }

    if (heap_buf) sys_rw_free(kbuf, work_size);
    return -EBADF;
}

static int sys_write_accounted(int fd, const char *buf, uint64_t len,
                               const task_fd_t *append_fd,
                               const struct iovec *vectors, int vector_count) {
    task_fd_t *descriptor;
    int result;

    result = sys_write_impl(fd, buf, len > 0x7FFFF000 ? 0x7FFFF000 : (int)len,
                            append_fd, vectors, vector_count);
    if (!current_task) return result;
    current_task->write_calls++;
    if (result <= 0) return result;
    current_task->written_characters += (uint64_t)result;
    descriptor = task_fd_get(current_task, fd);
    if (descriptor && descriptor->type == FD_TYPE_FILE)
        current_task->file_write_bytes += (uint64_t)result;
    return result;
}

int syscall_fd_write(int fd, const char *buf, uint64_t len) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};

    task_fd_io_begin(&io, task_fd_get(current_task, fd), NULL);
    return sys_write_accounted(fd, buf, len, NULL, NULL, 0);
}

static int syscall_core_read_console_raw(int con_id, struct kernel_termios *termios,
                                         char *buffer, int count, int nonblocking) {
    uint64_t generation;
    uint64_t deadline;
    uint64_t delay;
    uint64_t now;
    uint64_t wait_ticks;
    int total;
    int minimum;
    int key;
    int foreground;
    char c;

    total = 0;
    minimum = termios->c_cc[VMIN];
    if (minimum > count) minimum = count;
    delay = ((uint64_t)termios->c_cc[VTIME] * pit_freq + 9) / 10;
    deadline = delay && !minimum ? pit_get_ticks() + delay : 0;
    while (total < count) {
        generation = descriptor_ready_generation();
        key = keyboard_getchar_nb_for(con_id);
        if (key < 0) {
            if (nonblocking) return total ? total : -EAGAIN;
            if (total >= minimum && (total || !delay)) break;
            if (syscall_core_interrupted()) return total ? total : -EINTR;
            wait_ticks = UINT64_MAX;
            if (deadline) {
                now = pit_get_ticks();
                if (now >= deadline) break;
                wait_ticks = deadline - now;
            }
            descriptor_ready_wait_owned_keys(generation, wait_ticks, NULL, 0);
            continue;
        }

        c = (char)key;
        if ((termios->c_lflag & ISIG) && c == 0x03) {
            foreground = tty_get_foreground_pgrp(con_id);
            if (foreground > 0) deliver_signal_to_pgrp((pid_t)foreground, 2);
            return total ? total : -EINTR;
        }
        if ((termios->c_lflag & ISIG) && c == 0x1A) continue;
        if (termios->c_iflag & ISTRIP) c &= 0x7F;
        if ((termios->c_iflag & IGNCR) && c == '\r') continue;
        if ((termios->c_iflag & ICRNL) && c == '\r') c = '\n';
        else if ((termios->c_iflag & INLCR) && c == '\n') c = '\r';
        if (copy_to_user(buffer + total, &c, 1) < 0)
            return total ? total : -EFAULT;
        total++;
        if (delay && minimum) deadline = pit_get_ticks() + delay;
    }
    return total;
}

static int __attribute__((optimize("Oz"))) sys_read_impl(
        int fd, char *buf, int len, const struct iovec *vectors, int vector_count) {
    uint64_t buf_addr;
    uint64_t work_size;
    uint64_t remaining;
    uint64_t total;
    uint64_t chunk;
    uint64_t avail;
    uint64_t to_read;
    uint64_t bytes;
    uint64_t first;
    uint8_t stack_buf[SYS_RW_STACK_BUF];
    uint8_t *kbuf;
    int heap_buf;
    int result;
    task_fd_t *tfd;
    vfs_node_t *node;
    pipe_t *p;
    uint64_t pipe_flags;
    uint64_t generation;
    int pty_endpoint;
    pty_read_wait_t pty_wait;
    int nonblocking;
    int to_copy;
    uint8_t kernel_stage;
    int con_id;
    struct kernel_termios *t;
    int canonical;
    int echo;
    int key;
    char c;
    int idx;
    int i;
    int mapped;
    int fg;

    if (len == 0) return 0;
    if (!buf && !vectors) return -EFAULT;
    if (len < 0) return -EINVAL;
    buf_addr = (uint64_t)buf;
    if (!vectors && (buf_addr >= KERNEL_VMA || buf_addr < 0x1000 ||
        buf_addr + (uint64_t)len < buf_addr || buf_addr + (uint64_t)len >= KERNEL_VMA))
        return -EFAULT;
    tfd = task_fd_get(current_task, fd);
    if (tfd && tfd->type == FD_TYPE_PATH) return -EBADF;
    if (vectors && (!tfd || (tfd->type != FD_TYPE_SOCKET &&
        tfd->type != FD_TYPE_PIPE_R && tfd->type != FD_TYPE_PIPE_RW))) return -EBADF;
    if (event_descriptor_is_entry(tfd))
        return event_descriptor_read(fd, buf, len);

    if (tfd) {
        pty_endpoint = FD_TYPE_IS_PTY(tfd->type) ?
            pty_task_endpoint(fd) : -1;
        if (pty_endpoint >= 0) {
            kernel_stage = current_task->kernel_stage;
            current_task->kernel_stage = TASK_KERNEL_STAGE_PTY_READ;
            to_read = (uint64_t)len;
            if (to_read > sizeof(stack_buf)) to_read = sizeof(stack_buf);
            if (!user_access_ok((void *)(uintptr_t)buf_addr,
                                (size_t)to_read, UACCESS_WRITE)) {
                current_task->kernel_stage = kernel_stage;
                return -EFAULT;
            }
            user_access_end();
            memset(&pty_wait, 0, sizeof(pty_wait));
            pty_wait.wait_ticks = UINT64_MAX;
            for (;;) {
                generation = descriptor_ready_generation();
                nonblocking = task_fd_status_flags(tfd) & VFS_O_NONBLOCK;
                if (tfd->type == FD_TYPE_PTY_MASTER)
                    result = (int)pty_master_read(pty_endpoint, stack_buf,
                                                  (size_t)to_read);
                else
                    result = (int)pty_slave_read(pty_endpoint, stack_buf,
                                                 (size_t)to_read,
                                                 nonblocking ? NULL : &pty_wait);
                if (result != -EAGAIN) {
                    if (result > 0 &&
                        copy_to_user((void *)(uintptr_t)buf_addr, stack_buf,
                                     (size_t)result) < 0) {
                        current_task->kernel_stage = kernel_stage;
                        return -EFAULT;
                    }
                    current_task->kernel_stage = kernel_stage;
                    return result;
                }
                if (nonblocking) {
                    current_task->kernel_stage = kernel_stage;
                    return -EAGAIN;
                }
                if (syscall_core_interrupted()) {
                    current_task->kernel_stage = kernel_stage;
                    return -EINTR;
                }
                descriptor_ready_wait_owned_keys(generation, pty_wait.wait_ticks,
                                                 NULL, 0);
                if (syscall_core_interrupted()) {
                    current_task->kernel_stage = kernel_stage;
                    return -EINTR;
                }
            }
        }
    }

    if (tfd && tfd->type == FD_TYPE_FILE && tfd->node) {
        if ((tfd->flags & 3) == VFS_O_WRONLY) return -EBADF;
        node = tfd->node;
        if (evdev_is_node(node)) {
            if (len > SYS_RW_STACK_BUF) len = SYS_RW_STACK_BUF;
            result = evdev_read(fd, tfd->identity, stack_buf, len, 0);
            if (result > 0 && copy_to_user(buf, stack_buf, result) < 0)
                return -EFAULT;
            return result;
        }
        if (node->flags & VFS_USER_READ) {
            bytes = vfs_read(node, task_fd_position_get(tfd),
                             (uint64_t)len, (uint8_t *)buf);
            if ((int64_t)bytes < 0) return (int)(int64_t)bytes;
            task_fd_position_add(tfd, bytes);
            return (int)bytes;
        }
        if (VFS_GET_TYPE(node->flags) == VFS_FILE && node->length == 0 &&
            task_fd_position_is_eof(tfd)) return 0;
        if (node->length > 0 && task_fd_position_get(tfd) >= node->length) return 0;
    }

    work_size = (uint64_t)len;
    heap_buf = 0;
    kbuf = stack_buf;
    if (work_size > SYS_RW_STACK_BUF && tfd &&
        (tfd->type == FD_TYPE_SOCKET || (tfd->type == FD_TYPE_FILE && tfd->node))) {
        kbuf = sys_rw_buffer(tfd, &work_size);
        if (!kbuf) return -ENOMEM;
        heap_buf = 1;
    } else if (work_size > SYS_RW_STACK_BUF) {
        work_size = SYS_RW_STACK_BUF;
    }
    total = 0;
    remaining = (uint64_t)len;

    if (tfd && tfd->type == FD_TYPE_SOCKET) {
        result = socket_read(fd, kbuf, (int)work_size);
        if (result > 0) {
            if (vectors) {
                result = sys_rw_copy_vectors(vectors, vector_count, kbuf, result, 0);
            } else if (copy_to_user(buf, kbuf, result) < 0) {
                result = -EFAULT;
            }
        }
        if (heap_buf) sys_rw_free(kbuf, work_size);
        return result;
    }

    if (tfd) {
        if (tfd->type == FD_TYPE_PIPE_R || tfd->type == FD_TYPE_PIPE_RW) {
            p = (pipe_t *)tfd->private_data;
            if (!p) {
                if (heap_buf) sys_rw_free(kbuf, work_size);
                return -EBADF;
            }
            pipe_flags = pipe_lock_irqsave(p);
pipe_wait:
            while (!p->count || p->read_reserved) {
                if (!p->count && p->writers <= 0) {
                    pipe_unlock_irqrestore(p, pipe_flags);
                    if (heap_buf) sys_rw_free(kbuf, work_size);
                    return 0;
                }
                if (task_fd_status_flags(tfd) & VFS_O_NONBLOCK) {
                    pipe_unlock_irqrestore(p, pipe_flags);
                    if (heap_buf) sys_rw_free(kbuf, work_size);
                    return -EAGAIN;
                }
                lock_scheduler();
                waitq_add(&p->read_waitq, current_task);
                if (syscall_core_interrupted()) wake_task(current_task);
                unlock_scheduler();
                pipe_unlock_irqrestore(p, pipe_flags);
                schedule();
                if (syscall_core_interrupted()) {
                    if (heap_buf) sys_rw_free(kbuf, work_size);
                    return -EINTR;
                }
                pipe_flags = pipe_lock_irqsave(p);
            }
            if (!p->buffer || p->buf_size == 0) {
                p->count = 0;
                p->read_pos = 0;
                p->write_pos = 0;
                pipe_unlock_irqrestore(p, pipe_flags);
                if (heap_buf) sys_rw_free(kbuf, work_size);
                return -EIO;
            }
            if (!heap_buf && p->count > work_size && p->count <= (uint64_t)len &&
                p->count == p->buf_size && p->read_pos == 0) {
                to_read = p->count;
                kbuf = p->buffer;
                p->buffer = NULL;
                p->buf_size = 0;
                p->write_pos = 0;
                p->count = 0;
                goto pipe_consumed;
            }
            if (!heap_buf && (uint64_t)len > work_size && p->count > work_size) {
                work_size = p->count < (uint64_t)len ? p->count : (uint64_t)len;
                pipe_unlock_irqrestore(p, pipe_flags);
                kbuf = sys_rw_buffer(tfd, &work_size);
                if (!kbuf) return -ENOMEM;
                heap_buf = 1;
                pipe_flags = pipe_lock_irqsave(p);
                goto pipe_wait;
            }
            avail = p->count;
            to_read = (uint64_t)len;
            if (to_read > avail) to_read = avail;
            if (to_read > work_size) to_read = work_size;
            first = p->buf_size - p->read_pos;
            if (first > to_read) first = to_read;
            memcpy(kbuf, p->buffer + p->read_pos, first);
            memcpy(kbuf + first, p->buffer, to_read - first);
            if (first == p->buf_size - p->read_pos)
                p->read_pos = to_read - first;
            else
                p->read_pos += to_read;
            p->count -= to_read;
            pipe_shrink_after_read(p);
pipe_consumed:
            p->write_sequence++;
            if (p->write_waitq.head) waitq_wake_all(&p->write_waitq);
            pipe_unlock_irqrestore(p, pipe_flags);
            descriptor_ready_notify_key((uint64_t)(uintptr_t)p);
            result = vectors ? sys_rw_copy_vectors(vectors, vector_count, kbuf, to_read, 0) :
                               copy_to_user((void *)buf_addr, kbuf, to_read);
            if (heap_buf) sys_rw_free(kbuf, work_size);
            else if (kbuf != stack_buf) kfree(kbuf);
            if (result < 0) return -EFAULT;
            return vectors ? result : (int)to_read;
        }
        if (tfd->type == FD_TYPE_FILE && tfd->node) {
            node = (vfs_node_t *)tfd->node;
            while (remaining > 0) {
                chunk = remaining;
                if (chunk > work_size) chunk = work_size;
                bytes = vfs_read(node, task_fd_position_get(tfd) + total, chunk, kbuf);
                if ((int64_t)bytes < 0 && !total) {
                    if (heap_buf) sys_rw_free(kbuf, work_size);
                    return (int)(int64_t)bytes;
                }
                if (bytes > chunk) bytes = 0;
                if (bytes == 0) break;
                if (copy_to_user((void *)(buf_addr + total), kbuf, bytes) < 0) {
                    if (heap_buf) sys_rw_free(kbuf, work_size);
                    if (total > 0) {
                        task_fd_position_add(tfd, total);
                        return (int)total;
                    }
                    return -EFAULT;
                }
                total += bytes;
                remaining -= bytes;
                if (bytes < chunk) break;
            }
            task_fd_position_add(tfd, total);
            if (VFS_GET_TYPE(node->flags) == VFS_FILE &&
                node->length == 0 && total < (uint64_t)len)
                task_fd_position_mark_eof(tfd);
            if (heap_buf) sys_rw_free(kbuf, work_size);
            return (int)total;
        }
        if (tfd->type != FD_TYPE_STDIN) {
            if (heap_buf) sys_rw_free(kbuf, work_size);
            return -EBADF;
        }
    }

    if (heap_buf) sys_rw_free(kbuf, work_size);

    if (fd == 0 || (tfd && tfd->type == FD_TYPE_STDIN)) {
        con_id = current_task ? current_task->console_id : console_get_current();
        con_id = syscall_core_clamp_console(con_id);
        
        t = &tty_termios[con_id];
        canonical = (t->c_lflag & ICANON) != 0;
        echo = (t->c_lflag & ECHO) != 0;
        
        if (canonical) {
            if (!line_buffer_ready(con_id)) {
                return -ENOMEM;
            }
            if (line_ready[con_id]) goto canonical_ready;
            
            if (!in_line_editing[con_id]) {
                history_browse[con_id] = -1;
                in_line_editing[con_id] = 1;
                serial_displayed_len[con_id] = 0;
            }

            while (!line_ready[con_id]) {
                while (!keyboard_has_data_for(con_id)) {
                    if (task_fd_status_flags(tfd) & VFS_O_NONBLOCK)
                        return -EAGAIN;
                    generation = descriptor_ready_generation();
                    if (keyboard_has_data_for(con_id)) break;
                    descriptor_ready_wait(generation, UINT64_MAX);
                    if (syscall_core_interrupted()) {
                        return -EINTR;
                    }
                }
                
                key = keyboard_getchar_nb_for(con_id);
                if (key < 0) continue;
                
                mapped = console_map_input(key, t->c_iflag, &line_last_cr[con_id]);
                if (mapped < 0) continue;
                c = (char)mapped;

                if (esc_state[con_id] == 1) {
                    if (c == '[') {
                        esc_state[con_id] = 2;
                        esc_len[con_id] = 0;
                    } else {
                        esc_state[con_id] = 0;
                    }
                    continue;
                }
                
                if (esc_state[con_id] == 2) {
                    if (c >= '0' && c <= '9') {
                        if (esc_len[con_id] <=
                            (INT32_MAX - (c - '0')) / 10)
                            esc_len[con_id] = esc_len[con_id] * 10 +
                                              (c - '0');
                        else
                            esc_len[con_id] = INT32_MAX;
                        continue;
                    }
                    esc_state[con_id] = 0;
                    
                    if (c == 'A') {
                        if (history_count[con_id] == 0) continue;
                        if (!history_console_ready(con_id)) continue;
                        if (history_browse[con_id] < 0) {
                            if (!history_save_line(con_id, line_buffers[con_id], line_len[con_id])) continue;
                            history_browse[con_id] = 0;
                        } else if (history_browse[con_id] < history_count[con_id] - 1) {
                            history_browse[con_id]++;
                        } else {
                            continue;
                        }
                        idx = history_count[con_id] - 1 - history_browse[con_id];
                        history_replace_line(con_id, history[con_id][idx], strlen(history[con_id][idx]), echo);
                        serial_redraw_line(con_id);
                        continue;
                    }
                    
                    if (c == 'B') {
                        if (history_browse[con_id] < 0) continue;
                        if (!history_console_ready(con_id)) continue;
                        if (!history_saved || !history_saved[con_id]) continue;
                        history_browse[con_id]--;
                        if (history_browse[con_id] < 0) {
                            history_replace_line(con_id, history_saved[con_id], history_saved_len[con_id], echo);
                        } else {
                            idx = history_count[con_id] - 1 - history_browse[con_id];
                            history_replace_line(con_id, history[con_id][idx], strlen(history[con_id][idx]), echo);
                        }
                        serial_redraw_line(con_id);
                        continue;
                    }
                    
                    if (c == 'C') {
                        if (line_cursor[con_id] < line_len[con_id]) {
                            line_cursor[con_id]++;
                            if (echo) tty_echo_str(con_id, "\033[C", 3);
                        }
                        continue;
                    }
                    
                    if (c == 'D') {
                        if (line_cursor[con_id] > 0) {
                            line_cursor[con_id]--;
                            if (echo) tty_echo_str(con_id, "\033[D", 3);
                        }
                        continue;
                    }
                    
                    if (c == 'H') {
                        while (line_cursor[con_id] > 0) {
                            line_cursor[con_id]--;
                            if (echo) tty_echo_str(con_id, "\033[D", 3);
                        }
                        continue;
                    }
                    
                    if (c == 'F') {
                        while (line_cursor[con_id] < line_len[con_id]) {
                            line_cursor[con_id]++;
                            if (echo) tty_echo_str(con_id, "\033[C", 3);
                        }
                        continue;
                    }
                    
                    if (c == '~' && esc_len[con_id] == 3) {
                        if (line_cursor[con_id] < line_len[con_id]) {
                            memmove(&line_buffers[con_id][line_cursor[con_id]],
                                    &line_buffers[con_id][line_cursor[con_id] + 1],
                                    line_len[con_id] - line_cursor[con_id] - 1);
                            line_len[con_id]--;
                            line_redraw_from_cursor(con_id, echo);
                            serial_redraw_line(con_id);
                        }
                        continue;
                    }
                    
                    continue;
                }
                
                if (c == '\033') {
                    esc_state[con_id] = 1;
                    esc_len[con_id] = 0;
                    continue;
                }
                
                if (c == '\b' || c == 127) {
                    if (line_cursor[con_id] > 0) {
                        memmove(&line_buffers[con_id][line_cursor[con_id] - 1],
                                &line_buffers[con_id][line_cursor[con_id]],
                                line_len[con_id] - line_cursor[con_id]);
                        line_cursor[con_id]--;
                        line_len[con_id]--;
                        if (echo) {
                            tty_echo_str(con_id, "\033[D", 3);
                            line_redraw_from_cursor(con_id, echo);
                            serial_redraw_line(con_id);
                        }
                    }
                } else if (c == '\n' || c == '\r') {
                    in_line_editing[con_id] = 0;
                    if (echo) {
                        history_add(con_id, line_buffers[con_id], line_len[con_id]);
                    }
                    if (line_len[con_id] < INT32_MAX &&
                        line_buffer_reserve(con_id, line_len[con_id] + 1)) {
                        line_buffers[con_id][line_len[con_id]++] = '\n';
                    }
                    line_cursor[con_id] = line_len[con_id];
                    line_ready[con_id] = 1;
                    if (echo) {
                        if (con_id == 0) {
                            serial_write_direct("\n", 1);
                            console_write_to_fb_only(con_id, "\n", 1);
                        } else {
                            tty_echo_char(con_id, '\n');
                        }
                    }
                } else if (c == 0x03) {
                    line_len[con_id] = 0;
                    line_cursor[con_id] = 0;
                    line_ready[con_id] = 0;
                    if (t->c_lflag & ISIG) {
                        fg = tty_get_foreground_pgrp(con_id);
                        if (fg > 0)
                            deliver_signal_to_pgrp((pid_t)fg, 2);
                    }
                    in_line_editing[con_id] = 0;
                    return -EINTR;
                } else if (c == 4) {
                    in_line_editing[con_id] = 0;
                    if (line_len[con_id] == 0) {
                        return 0;
                    }
                    line_ready[con_id] = 1;
                } else if (c == 1) {
                    while (line_cursor[con_id] > 0) {
                        line_cursor[con_id]--;
                        if (echo) tty_echo_str(con_id, "\033[D", 3);
                    }
                } else if (c == 5) {
                    while (line_cursor[con_id] < line_len[con_id]) {
                        line_cursor[con_id]++;
                        if (echo) tty_echo_str(con_id, "\033[C", 3);
                    }
                } else if (c == 21) {
                    for (i = line_cursor[con_id]; i > 0; i--) {
                        if (echo) tty_echo_str(con_id, "\033[D", 3);
                    }
                    for (i = 0; i < line_len[con_id]; i++) {
                        if (echo) tty_echo_char(con_id, ' ');
                    }
                    for (i = 0; i < line_len[con_id]; i++) {
                        if (echo) tty_echo_str(con_id, "\033[D", 3);
                    }
                    line_len[con_id] = 0;
                    line_cursor[con_id] = 0;
                    serial_redraw_line(con_id);
                } else if (c >= 32 && c < 127) {
                    if (line_len[con_id] < INT32_MAX &&
                        line_buffer_reserve(con_id, line_len[con_id] + 1)) {
                        if (line_cursor[con_id] < line_len[con_id]) {
                            memmove(&line_buffers[con_id][line_cursor[con_id] + 1],
                                    &line_buffers[con_id][line_cursor[con_id]],
                                    line_len[con_id] - line_cursor[con_id]);
                        }
                        line_buffers[con_id][line_cursor[con_id]] = c;
                        line_len[con_id]++;
                        line_cursor[con_id]++;
                        if (echo) {
                            if (line_cursor[con_id] == line_len[con_id]) {
                                tty_echo_char(con_id, c);
                                if (con_id == 0) {
                                    serial_write_direct(&c, 1);
                                    serial_displayed_len[con_id] =
                                        line_len[con_id];
                                }
                            } else {
                                tty_echo_char(con_id, c);
                                line_redraw_from_cursor(con_id, echo);
                                serial_redraw_line(con_id);
                            }
                        }
                    }
                }
            }
            
canonical_ready:
            to_copy = line_len[con_id];
            if (to_copy > len) to_copy = len;
            if (copy_to_user((void *)buf_addr, line_buffers[con_id],
                             to_copy) < 0) return -EFAULT;

            if (to_copy < line_len[con_id]) {
                memmove(line_buffers[con_id], line_buffers[con_id] + to_copy,
                        line_len[con_id] - to_copy);
                line_len[con_id] -= to_copy;
            } else {
                line_len[con_id] = 0;
                line_cursor[con_id] = 0;
                line_ready[con_id] = 0;
            }
            return to_copy;
        }
        return syscall_core_read_console_raw(con_id, t, (char *)buf_addr, len,
                                             task_fd_status_flags(tfd) & VFS_O_NONBLOCK);
    }

    return initrd_read(fd, (void *)buf_addr, (uint64_t)len);
}

static int sys_read_accounted(int fd, char *buf, uint64_t len,
                              const struct iovec *vectors, int vector_count) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    task_fd_t *descriptor;
    int result;

    task_fd_io_begin(&io, task_fd_get(current_task, fd), NULL);
    result = sys_read_impl(fd, buf, len > 0x7FFFF000 ? 0x7FFFF000 : (int)len,
                           vectors, vector_count);
    if (!current_task) return result;
    current_task->read_calls++;
    if (result <= 0) return result;
    current_task->read_characters += (uint64_t)result;
    descriptor = task_fd_get(current_task, fd);
    if (descriptor && descriptor->type == FD_TYPE_FILE)
        current_task->file_read_bytes += (uint64_t)result;
    return result;
}

int syscall_fd_read(int fd, char *buf, uint64_t len) {
    return sys_read_accounted(fd, buf, len, NULL, 0);
}

int syscall_core_read_vectors(int fd, const void *iov, int count, int len) {
    return sys_read_accounted(fd, NULL, len, iov, count);
}

static int sys_read_nb(int fd, char *buf, int len) {
    uint64_t buf_addr;
    int bytes;
    task_fd_t *tfd;
    vfs_node_t *node;
    struct kernel_termios *t;
    uint8_t stack_buf[SYS_RW_STACK_BUF];
    int con_id;
    int key;
    char c;

    if (!buf || len <= 0) return -1;
    buf_addr = (uint64_t)buf;
    if (buf_addr >= KERNEL_VMA || buf_addr < 0x1000) return -1;
    if (buf_addr + (uint64_t)len < buf_addr || buf_addr + (uint64_t)len >= KERNEL_VMA) return -1;

    tfd = NULL;
    if (current_task && current_task->fds && fd >= 0 &&
        fd < current_task->fds_capacity && current_task->fds[fd].in_use)
        tfd = &current_task->fds[fd];
    if (tfd && tfd->type == FD_TYPE_FILE && tfd->node) {
        node = (vfs_node_t *)tfd->node;
        if (evdev_is_node(node)) {
            if (len > SYS_RW_STACK_BUF) len = SYS_RW_STACK_BUF;
            bytes = evdev_read(fd, tfd->identity, stack_buf, len, 1);
            if (bytes > 0 && copy_to_user((void *)buf_addr, stack_buf, bytes) < 0)
                return -EFAULT;
            return bytes == -EAGAIN ? 0 : bytes;
        }
    }

    if (tfd && tfd->type == FD_TYPE_STDIN) {
        con_id = current_task ? current_task->console_id : console_get_current();
        if (con_id < 0 || con_id >= syscall_core_console_count())
            con_id = console_get_current();
        if (con_id < 0 || con_id >= syscall_core_console_count()) con_id = 0;
        
        if (!keyboard_has_data_for(con_id)) {
            return 0;
        }

        t = &tty_termios[con_id];
        key = keyboard_getchar_nb_for(con_id);
        if (key >= 0) {
            c = (char)key;
            if (t->c_iflag & ISTRIP) c &= 0x7F;
            if ((t->c_iflag & IGNCR) && c == '\r') return 0;
            if ((t->c_iflag & ICRNL) && c == '\r') c = '\n';
            else if ((t->c_iflag & INLCR) && c == '\n') c = '\r';
            return copy_to_user((void *)buf_addr, &c, 1) < 0 ? -EFAULT : 1;
        }
        return 0;
    }
    
    return -1;
}

static int vfs_name_is(const char name[VFS_MAX_NAME], const char *lit) {
    return syscall_core_vfs_name_is(name, lit);
}

static int sys_isatty(int fd, const char *unused, int unused2) {
    int t;
    int endpoint;
    uint64_t a;
    vfs_node_t *node;

    (void)unused; (void)unused2;
    if (!current_task) return 0;
    if (fd < 0 || !current_task->fds || fd >= current_task->fds_capacity) return 0;
    if (!current_task->fds[fd].in_use) return 0;
    t = current_task->fds[fd].type;
    if (t == FD_TYPE_STDIN || t == FD_TYPE_STDOUT || t == FD_TYPE_STDERR) return 1;
    if (FD_TYPE_IS_PTY(t)) {
        endpoint = pty_task_endpoint(fd);
        return endpoint >= 0 ? 1 : 0;
    }
    if (t == FD_TYPE_FILE && current_task->fds[fd].node) {
        node = (vfs_node_t *)current_task->fds[fd].node;
        a = (uint64_t)node;
        if ((a & 0xFFFF0000u) == 0xFEFE0000u) return 0;
        if (a >= KERNEL_VMA &&
            vmm_get_phys_in_pml4(vmm_get_kernel_cr3(), a) != 0 &&
            vmm_get_phys_in_pml4(vmm_get_kernel_cr3(), a + (uint64_t)sizeof(vfs_node_t) - 1) != 0) {
            if (VFS_GET_TYPE(node->flags) == VFS_CHARDEVICE && (syscall_core_vfs_name_is_tty(vfs_node_name(node)) || vfs_name_is(vfs_node_name(node), "console"))) return 1;
        }
    }
    return 0;
}

static void close_writev_node(vfs_node_t **node) {
    if (*node) vfs_close(*node);
}

static int sys_writev(int fd, const char *iov_ptr, int iovcnt) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    vfs_node_t *node __attribute__((cleanup(close_writev_node))) = NULL;
    task_fd_io_t append_io __attribute__((cleanup(task_fd_io_end))) = {0};
    const struct iovec *vectors;
    task_fd_t *descriptor;
    task_fd_t append_fd;
    int locked;
    int copied;
    uint64_t iov_addr;
    uint64_t iov_end;
    struct iovec iov;
    uint64_t base;
    uint64_t len;
    uint64_t vector_len;
    int total;
    int written;
    int pipe_write;
    int i;

    if (iovcnt < 0) return -EINVAL;
    if (!iovcnt) {
        descriptor = task_fd_get(current_task, fd);
        if (!descriptor || descriptor->type == FD_TYPE_PIPE_R ||
            (descriptor->type == FD_TYPE_FILE &&
             (task_fd_status_flags(descriptor) & 3) == VFS_O_RDONLY))
            return -EBADF;
        return 0;
    }
    if (socket_datagram_fd(fd))
        return socket_write_vectors(fd, (const void *)iov_ptr, iovcnt);
    
    iov_addr = (uint64_t)iov_ptr;
    if (iov_addr >= KERNEL_VMA || iov_addr < 0x1000) return -EFAULT;
    iov_end = iov_addr + (uint64_t)iovcnt * sizeof(struct iovec);
    if (iov_end < iov_addr || iov_end >= KERNEL_VMA) return -EFAULT;
    if (!syscall_user_range_mapped(iov_addr, (uint64_t)iovcnt * sizeof(struct iovec), 1)) return -EFAULT;

    task_fd_io_begin(&io, task_fd_get(current_task, fd), NULL);
    vectors = (const struct iovec *)(uintptr_t)iov_addr;
    locked = task_fd_lock(current_task);
    descriptor = task_fd_get(current_task, fd);
    if (!descriptor || descriptor->type == FD_TYPE_PIPE_R ||
        (descriptor->type == FD_TYPE_FILE &&
         (task_fd_status_flags(descriptor) & 3) == VFS_O_RDONLY)) {
        task_fd_unlock(locked);
        return -EBADF;
    }
    pipe_write = FD_TYPE_IS_PIPE(descriptor->type);
    if (descriptor && descriptor->type == FD_TYPE_FILE && descriptor->node &&
        VFS_GET_TYPE(((vfs_node_t *)descriptor->node)->flags) == VFS_FILE &&
        (task_fd_status_flags(descriptor) & VFS_O_APPEND)) {
        append_fd = *descriptor;
        node = append_fd.node;
        vfs_open(node, 0);
    }
    task_fd_unlock(locked);

    if (pipe_write) {
        total = 0;
        for (i = 0; i < iovcnt && total <= PIPE_BUF_SIZE; i++) {
            if (copy_from_user(&iov, &vectors[i], sizeof(iov)) < 0)
                return -EFAULT;
            if (iov.iov_len > (uint64_t)(PIPE_BUF_SIZE - total)) break;
            total += (int)iov.iov_len;
        }
        if (i == iovcnt)
            return total ? sys_write_accounted(fd, NULL, total, NULL, vectors, iovcnt) : 0;
    }
    if (node) {
        total = 0;
        for (i = 0; i < iovcnt && total < INT32_MAX; i++) {
            if (copy_from_user(&iov, &vectors[i], sizeof(iov)) < 0 ||
                iov.iov_len > INT32_MAX) break;
            len = iov.iov_len;
            if (len > (uint64_t)(INT32_MAX - total)) len = INT32_MAX - total;
            if (len && !user_access_ok(iov.iov_base, len, UACCESS_READ)) break;
            user_access_end();
            total += len;
        }
        task_fd_io_begin_node(&append_io, node);
    }
    total = 0;
    
    for (i = 0; i < iovcnt; i++) {
        copied = node ? copy_from_user_nofault(&iov, &vectors[i], sizeof(iov)) :
                        copy_from_user(&iov, &vectors[i], sizeof(iov));
        if (copied < 0) return total > 0 ? total : -EFAULT;
        base = (uint64_t)iov.iov_base;
        vector_len = iov.iov_len;
        len = vector_len;

        if (len == 0) continue;
        if (len > 0x7FFFFFFFULL)
            return total > 0 ? total : -EINVAL;
        if (base >= KERNEL_VMA || base < 0x1000)
            return total > 0 ? total : -EFAULT;
        if (base + len < base || base + len >= KERNEL_VMA)
            return total > 0 ? total : -EFAULT;
        if (len > (uint64_t)(0x7FFFFFFF - total))
            len = (uint64_t)(0x7FFFFFFF - total);
        if (len == 0) return total;
        
        written = node ? sys_write_accounted(fd, (const char *)base, len, &append_fd, NULL, 0) :
                         syscall_fd_write(fd, (const char *)base, len);
        if (written < 0)
            return total > 0 ? total : written;
        if (written == 0)
            return total > 0 ? total : -EIO;
        total += written;
        if ((uint64_t)written < len || len < vector_len)
            return total;
    }
    
    return total;
}

static int64_t sys_lseek(uint64_t fd_u, uint64_t off_u, uint64_t wh_u) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    int fd;
    int64_t offset;
    int whence;
    task_fd_t *tfd;
    vfs_node_t *node;
    uint64_t pos;
    uint64_t base;
    int64_t new_off;

    fd = (int)fd_u;
    offset = (int64_t)off_u;
    whence = (int)wh_u;
    if (!current_task) return -ESRCH;
    if (fd < 0 || !current_task->fds || fd >= current_task->fds_capacity || !current_task->fds[fd].in_use) return -EBADF;
    tfd = &current_task->fds[fd];
    if (FD_TYPE_IS_PTY(tfd->type)) return -ESPIPE;
    if (tfd->type != FD_TYPE_FILE || !tfd->node) return -ESPIPE;
    task_fd_io_begin(&io, tfd, NULL);
    node = (vfs_node_t *)tfd->node;
    if (whence == VFS_SEEK_SET) {
        if (offset < 0) return -EINVAL;
        new_off = offset;
    } else if (whence == VFS_SEEK_CUR) {
        pos = task_fd_position_get(tfd);
        if (offset >= 0) {
            if ((uint64_t)offset > (uint64_t)(INT64_MAX - (int64_t)pos)) return -EOVERFLOW;
            new_off = (int64_t)pos + offset;
        } else {
            if ((uint64_t)(-(offset + 1)) > pos) return -EINVAL;
            new_off = (int64_t)(pos + (uint64_t)offset);
        }
    } else if (whence == VFS_SEEK_END) {
        if (node->length > (uint64_t)INT64_MAX) return -EOVERFLOW;
        base = node->length;
        if (offset >= 0) {
            if ((uint64_t)offset > (uint64_t)(INT64_MAX - (int64_t)base)) return -EOVERFLOW;
            new_off = (int64_t)base + offset;
        } else {
            if ((uint64_t)(-(offset + 1)) > base) return -EINVAL;
            new_off = (int64_t)(base + (uint64_t)offset);
        }
    } else return -EINVAL;
    if (new_off < 0) return -EINVAL;
    task_fd_position_set(tfd, (uint64_t)new_off);
    return (int64_t)task_fd_position_get(tfd);
}

void syscalls_core_init(void) {
    int i;
    int count;
    uint64_t count_bytes;
    uint64_t state_bytes;
    uint64_t off;
    uint8_t *state;

    syscall_table_set(SYSCALL_EXIT, (void *)(sys_exit));
    syscall_table_set(SYSCALL_EXIT_GROUP, (void *)(sys_exit_group));
    syscall_table_set(SYSCALL_WRITE, (void *)(syscall_fd_write));
    syscall_table_set(SYSCALL_READ, (void *)(syscall_fd_read));
    syscall_table_set(SYSCALL_READ_NB, (void *)(sys_read_nb));
    syscall_table_set(SYSCALL_ISATTY, (void *)(sys_isatty));
    syscall_table_set(SYSCALL_WRITEV, (void *)(sys_writev));
    syscall_table_set(SYSCALL_LSEEK, (void *)(sys_lseek));

    count = console_get_count();
    if (count < 1) count = 1;
    syscall_console_count = count;

    count_bytes = (uint64_t)count * sizeof(int);
    state_bytes = (uint64_t)count * sizeof(*line_buffers) +
                  count_bytes * 12;
    state = (uint8_t *)kmalloc(state_bytes);

    if (state) {
        syscall_core_fallback_active = 0;
        off = 0;
        line_buffers = (void *)(state + off);
        off += (uint64_t)count * sizeof(*line_buffers);
        line_len = (void *)(state + off);
        off += count_bytes;
        line_cursor = (void *)(state + off);
        off += count_bytes;
        line_ready = (void *)(state + off);
        off += count_bytes;
        line_last_cr = (void *)(state + off);
        off += count_bytes;
        line_capacity = (void *)(state + off);
        off += count_bytes;
        history_count = (void *)(state + off);
        off += count_bytes;
        history_browse = (void *)(state + off);
        off += count_bytes;
        history_saved_len = (void *)(state + off);
        off += count_bytes;
        esc_state = (void *)(state + off);
        off += count_bytes;
        esc_len = (void *)(state + off);
        off += count_bytes;
        in_line_editing = (void *)(state + off);
        off += count_bytes;
        serial_displayed_len = (void *)(state + off);
        off += count_bytes;
        history = NULL;
        history_saved = NULL;
    } else {
        syscall_core_fallback_active = 1;
        line_buffers_fallback_ptr[0] = line_buffers_fallback[0];
        line_buffers = line_buffers_fallback_ptr;
        line_len = line_len_fallback;
        line_cursor = line_cursor_fallback;
        line_ready = line_ready_fallback;
        line_last_cr = line_last_cr_fallback;
        line_capacity = line_capacity_fallback;
        history_count = history_count_fallback;
        history_browse = history_browse_fallback;
        history_saved_len = history_saved_len_fallback;
        esc_state = esc_state_fallback;
        esc_len = esc_len_fallback;
        in_line_editing = in_line_editing_fallback;
        serial_displayed_len = serial_displayed_len_fallback;
        syscall_console_count = 1;
        count = 1;
        count_bytes = sizeof(int);
        history = NULL;
        history_saved = NULL;
    }
    
    memset(line_buffers, 0, (uint64_t)count * sizeof(*line_buffers));
    memset(line_len, 0, count_bytes);
    memset(line_cursor, 0, count_bytes);
    memset(line_ready, 0, count_bytes);
    memset(line_last_cr, 0, count_bytes);
    memset(line_capacity, 0, count_bytes);
    memset(history_count, 0, count_bytes);
    memset(history_browse, 0, count_bytes);
    memset(history_saved_len, 0, count_bytes);
    memset(esc_state, 0, count_bytes);
    memset(esc_len, 0, count_bytes);
    memset(in_line_editing, 0, count_bytes);
    memset(serial_displayed_len, 0, count_bytes);

    if (line_buffers == line_buffers_fallback_ptr) {
        line_buffers[0] = line_buffers_fallback[0];
        line_capacity[0] = LINE_BUF_FALLBACK;
    }

    for (i = 0; i < count; i++) {
        line_len[i] = 0;
        line_cursor[i] = 0;
        line_ready[i] = 0;
        line_last_cr[i] = 0;
        history_count[i] = 0;
        history_browse[i] = -1;
        history_saved_len[i] = 0;
        esc_state[i] = 0;
        esc_len[i] = 0;
    }
}
