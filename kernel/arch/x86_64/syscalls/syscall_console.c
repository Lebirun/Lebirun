#include "syscall_defs.h"
#include <lebirun/creds.h>

static int console_admin_ok(int console_num) {
    int own;
    if (!current_task) return 0;
    if (creds_has_capability(current_task, 21)) return 1;
    own = current_task->console_id >= 0 ? current_task->console_id : console_get_current();
    return console_num == own;
}

static int sys_console_switch(int console_num, const char *unused1, int unused2) {
    (void)unused1; (void)unused2;
    if (console_num < 0 || console_num >= console_get_count()) return -EINVAL;
    if (!console_admin_ok(console_num)) return -EPERM;
    console_switch(console_num);
    return 0;
}

static int sys_console_getcur(int unused1, const char *unused2, int unused3) {
    (void)unused1; (void)unused2; (void)unused3;
    return console_get_current();
}

static int sys_console_clear(int console_num, const char *unused1, int unused2) {
    (void)unused1; (void)unused2;
    if (console_num < 0 || console_num >= console_get_count()) return -EINVAL;
    if (!console_admin_ok(console_num)) return -EPERM;
    console_clear(console_num);
    return 0;
}

static int sys_console_setcursor(int x, const char *y_ptr, int unused) {
    int y;
    int con_id;

    (void)unused;
    y = (int)(uintptr_t)y_ptr;
    con_id = (current_task && current_task->console_id >= 0) ? current_task->console_id : console_get_current();
    console_setcursor(con_id, x, y);
    return 0;
}

static int sys_console_setid(int console_num, const char *unused1, int unused2) {
    (void)unused1; (void)unused2;
    if (console_num < 0 || console_num >= console_get_count()) return -EINVAL;
    if (!current_task || !console_admin_ok(console_num)) return -EPERM;
    if (console_alloc(console_num) < 0) return -ENOMEM;
    current_task->console_id = console_num;
    return 0;
}

void syscalls_console_init(void) {
    syscall_table_set(SYSCALL_CONSOLE_SWITCH, (void *)(sys_console_switch));
    syscall_table_set(SYSCALL_CONSOLE_GETCUR, (void *)(sys_console_getcur));
    syscall_table_set(SYSCALL_CONSOLE_CLEAR, (void *)(sys_console_clear));
    syscall_table_set(SYSCALL_CONSOLE_SETCURSOR, (void *)(sys_console_setcursor));
    syscall_table_set(SYSCALL_CONSOLE_SETID, (void *)(sys_console_setid));
}
