#include <lebirun/mem_map.h>
#include <lebirun/vfs.h>
#include <lebirun/task.h>
#include <lebirun/inotify.h>
#include <lebirun/about.h>
#include <lebirun/cmdline.h>
#include <lebirun/drivers/net/e1000/e1000.h>
#include <lebirun/drivers/sata/ahci.h>
#include <lebirun/timekeeping.h>
#include <lebirun/vring.h>
#include <lebirun/overlayfs.h>
#include <lebirun/squashfs.h>
#include <lebirun/fs/ext4/ext4.h>
#include <lebirun/kstack.h>
#include <lebirun/spinlock.h>
#include <lebirun/common.h>
#include <lebirun/smp.h>
#include <lebirun/creds.h>
#include <lebirun/console.h>
#include <lebirun/mouse.h>
#include <lebirun/evdev.h>
#include <lebirun/keyboard.h>
#include <lebirun/rng.h>
#include <lebirun/ramfs.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

extern task_t *current_task;
extern void sysfs_reclaim_unused(void);

static vfs_node_t procfs_root;
static vfs_node_t *proc_self;
static vfs_node_t *proc_self_exe;
static vfs_node_t *proc_self_cwd;
static vfs_node_t *proc_self_fd;
static vfs_node_t *proc_self_maps;
static vfs_node_t *proc_self_smaps_rollup;
static vfs_node_t *proc_self_status;
static vfs_node_t *proc_self_cmdline;
static vfs_node_t *proc_self_environ;
static vfs_node_t *proc_self_stat;
static vfs_node_t *proc_self_statm;
static vfs_node_t *proc_self_comm;
static vfs_node_t *proc_self_limits;
static vfs_node_t *proc_self_io;
static vfs_node_t *proc_version;
static vfs_node_t *proc_uptime;
static vfs_node_t *proc_meminfo;
static vfs_node_t *proc_cpuinfo;
static vfs_node_t *proc_loadavg;
static vfs_node_t *proc_stat;
static vfs_node_t *proc_mounts;
static vfs_node_t *proc_filesystems;
static vfs_node_t *proc_cmdline;
static vfs_node_t *proc_devices;
static vfs_node_t *proc_interrupts;
static vfs_node_t *proc_vmstat;
static vfs_node_t *proc_memdetail;
static vfs_node_t *proc_kmsg;
static vfs_node_t *proc_sysrq_trigger;
static vfs_node_t *proc_schedstat;
static vfs_node_t *proc_boot_id;
static vfs_node_t *proc_sys;
static vfs_node_t *proc_sys_fs;
static vfs_node_t *proc_sys_fs_inotify;
static vfs_node_t *proc_inotify_max_instances;
static vfs_node_t *proc_inotify_max_watches;
static vfs_node_t *proc_inotify_max_queued;
static uint64_t proc_memdetail_exec_reclaimed;

static dirent_t proc_dirent;
static dirent_t proc_self_dirent;

typedef struct proc_stream {
    uint64_t offset;
    uint64_t size;
    uint64_t position;
    uint64_t copied;
    uint8_t *buffer;
} proc_stream_t;

static dirent_t *proc_task_readdir(vfs_node_t *node, uint64_t index);
static vfs_node_t *proc_task_finddir(vfs_node_t *node, const char *name);
static dirent_t *proc_task_thread_readdir(vfs_node_t *node, uint64_t index);
static vfs_node_t *proc_task_thread_finddir(vfs_node_t *node, const char *name);
static vfs_node_t *procfs_get_self(void);
static vfs_node_t *procfs_get_self_exe(void);
static vfs_node_t *procfs_get_self_cwd(void);
static vfs_node_t *procfs_get_self_fd(void);

static void procfs_init_node(vfs_node_t *n, const char *name, uint64_t flags, vfs_node_t *parent) {
    uint64_t type;

    memset(n, 0, sizeof(vfs_node_t));
    n->flags = flags;
    vfs_node_set_name(n, name);
    n->parent = parent;
    n->ref_count = 1;
    type = VFS_GET_TYPE(flags);
    if (type == VFS_DIRECTORY) {
        n->mask = 0555;
    } else if (type == VFS_SYMLINK) {
        n->mask = 0777;
    } else {
        n->mask = 0444;
    }
}

static vfs_node_t *procfs_lazy_node(vfs_node_t **slot, const char *name, uint64_t flags, vfs_node_t *parent, read_type_t read, readdir_type_t readdir, finddir_type_t finddir) {
    vfs_node_t *n;

    if (*slot) return *slot;
    if (!parent) return NULL;
    n = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
    if (!n) return NULL;
    procfs_init_node(n, name, flags, parent);
    n->read = read;
    n->readdir = readdir;
    n->finddir = finddir;
    *slot = n;
    return n;
}

static pid_t procfs_node_pid(vfs_node_t *node) {
    pid_t pid;
    int64_t inode;

    inode = (int64_t)node->inode;
    if (VFS_GET_TYPE(node->flags) == VFS_FILE && inode >= 100) {
        pid = (pid_t)(inode / 100);
    } else if (VFS_GET_TYPE(node->flags) == VFS_FILE && inode < 0) {
        pid = (pid_t)((inode - 99) / 100);
    } else {
        pid = (pid_t)inode;
    }
    return pid == 0 && current_task ? current_task->pid : pid;
}

static task_t *procfs_get_task(vfs_node_t *node) {
    pid_t pid;

    pid = procfs_node_pid(node);
    return current_task && current_task->pid == pid ? current_task : task_find(pid);
}

extern volatile uint64_t tick_count;
extern uint64_t pit_freq;
extern uint64_t pt_vmm_pt_count;
extern uint64_t pt_get_heap_pt_count(void);
extern void console_memory_stats(uint64_t *buffers, uint64_t *bytes);

static void proc_stream_append(proc_stream_t *stream, const char *text,
                               uint64_t length) {
    uint64_t request_end;
    uint64_t text_start;
    uint64_t text_end;
    uint64_t copy_start;
    uint64_t copy_end;
    uint64_t copy_length;

    if (!stream || !text) return;
    text_start = stream->position;
    text_end = text_start + length;
    request_end = stream->offset + stream->size;
    if (request_end < stream->offset) request_end = UINT64_MAX;
    copy_start = text_start > stream->offset ? text_start : stream->offset;
    copy_end = text_end < request_end ? text_end : request_end;
    if (copy_end > copy_start && stream->buffer) {
        copy_length = copy_end - copy_start;
        memcpy(stream->buffer + stream->copied,
               text + copy_start - text_start, copy_length);
        stream->copied += copy_length;
    }
    stream->position = text_end;
}

static void proc_stream_named_value(proc_stream_t *stream, const char *name,
                                    uint64_t value) {
    char line[64];
    int length;
    int width;

    width = 27 - (int)strlen(name);
    if (width < 1) width = 1;
    length = snprintf(line, sizeof(line), "%s:%*lu\n", name, width, value);
    if (length <= 0) return;
    if ((uint64_t)length >= sizeof(line)) length = sizeof(line) - 1;
    proc_stream_append(stream, line, (uint64_t)length);
}

static void proc_format_octal4(char *output, uint64_t value) {
    int index;

    for (index = 3; index >= 0; index--) {
        output[index] = (char)('0' + (value & 7));
        value >>= 3;
    }
    output[4] = '\0';
}

static uint64_t proc_self_status_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char buf[2048];
    char umask_text[5];
    int len;
    uint64_t remaining;
    task_t *task;
    uint64_t ruid, rgid;
    uint64_t vm_kb;
    uint64_t data_kb;
    uint64_t rss_kb;
    uint64_t pending;
    uint64_t blocked;
    unsigned long signal_limit;
    task_state_t state;

    len = 0;
    task = procfs_get_task(node);
    
    if (task) {
        state = task->state;
        ruid = task->uid;
        rgid = task->gid;
        if (!task->is_user) {
            ruid = 999;
            rgid = 999;
        }
        vm_kb = task_user_memory_bytes(task) / 1024;
        rss_kb = task->vm->user_pages_count * 4;
        data_kb = task->vm->user_brk > task->vm->user_brk_start ?
                  (task->vm->user_brk - task->vm->user_brk_start) / 1024 : 0;
        pending = signal_pending_mask(task);
        blocked = signal_blocked_mask(task);
        signal_limit = task_rlimit_get(task, 11, 0);
        proc_format_octal4(umask_text, task->creation_mask);
        len = snprintf(buf, sizeof(buf),
            "Name:\t%.15s\n"
            "Umask:\t%s\n"
            "State:\t%c (%s)\n"
            "Tgid:\t%d\n"
            "Ngid:\t0\n"
            "Pid:\t%d\n"
            "PPid:\t%d\n"
            "TracerPid:\t0\n"
            "Uid:\t%lu\t%lu\t%lu\t%lu\n"
            "Gid:\t%lu\t%lu\t%lu\t%lu\n"
            "FDSize:\t%d\n"
            "Groups:\t%lu\n"
            "VmPeak:\t%lu kB\n"
            "VmSize:\t%lu kB\n"
            "VmHWM:\t%lu kB\n"
            "VmRSS:\t%lu kB\n"
            "VmData:\t%lu kB\n"
            "VmStk:\t%lu kB\n"
            "Threads:\t1\n"
            "SigQ:\t%u/%lu\n"
            "SigPnd:\t%016lx\n"
            "SigBlk:\t%016lx\n"
            "Seccomp:\t%d\n"
            "KernelStage:\t%u\n"
            "KernelTask:\t%d\n",
            task->name[0] ? task->name : "unknown",
            umask_text,
            state == TASK_RUNNING || state == TASK_READY ? 'R' :
            state == TASK_BLOCKED ? 'S' : state == TASK_STOPPED ? 'T' :
            state == TASK_DEAD ? 'Z' : '?',
            state == TASK_RUNNING || state == TASK_READY ? "running" :
            state == TASK_BLOCKED ? "sleeping" :
            state == TASK_STOPPED ? "stopped" :
            state == TASK_DEAD ? "zombie" : "unknown",
            task->pid,
            task->pid,
            task->ppid,
            ruid, task->euid, task->suid, task->fsuid,
            rgid, task->egid, task->sgid, task->fsgid,
            task->fds_capacity,
            rgid,
            vm_kb,
            vm_kb,
            task->maxrss_kb,
            rss_kb,
            data_kb,
            task->stack_size / 1024,
            signal_queue_count(task),
            signal_limit,
            pending,
            blocked,
            creds_get_syscall_filter_mode(task),
            task->kernel_stage,
            task->is_kernel_task ? 1 : 0);
    }
    
    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_self_maps_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char line[160];
    char *path;
    const char *display;
    int n;
    int i;
    uint64_t end;
    task_t *task;
    proc_stream_t stream;
    
    stream.offset = offset;
    stream.size = size;
    stream.buffer = buffer;
    stream.position = 0;
    stream.copied = 0;
    task = procfs_get_task(node);
    
    if (task) {
        for (i = 0; i < task->vm->file_map_count; i++) {
            end = task->vm->file_maps[i].vaddr + task->vm->file_maps[i].memsz;
            display = "";
            path = NULL;
            if (task->vm->file_maps[i].node) {
                path = vfs_get_path_alloc(task->vm->file_maps[i].node);
                if (path) display = path;
            } else if (task->vm->file_maps[i].map_flags & TASK_VMA_ANONYMOUS) {
                display = "[anon]";
            }
            n = snprintf(line, sizeof(line),
                "%016lx-%016lx %c%c%c%c %08lx 00:00 %lu",
                task->vm->file_maps[i].vaddr, end,
                task->vm->file_maps[i].flags & 1 ? 'r' : '-',
                task->vm->file_maps[i].flags & 2 ? 'w' : '-',
                task->vm->file_maps[i].flags & 4 ? 'x' : '-',
                task->vm->file_maps[i].map_flags & TASK_VMA_SHARED ? 's' : 'p',
                task->vm->file_maps[i].offset,
                task->vm->file_maps[i].node ? task->vm->file_maps[i].node->inode : 0);
            if (n > 0) {
                if ((size_t)n >= sizeof(line)) n = sizeof(line) - 1;
                proc_stream_append(&stream, line, (uint64_t)n);
                if (display[0]) {
                    proc_stream_append(&stream, " ", 1);
                    proc_stream_append(&stream, display, strlen(display));
                }
                proc_stream_append(&stream, "\n", 1);
            }
            if (path) kfree(path);
        }
    }
    if (task && task->vm->user_brk > task->vm->user_brk_start) {
        n = snprintf(line, sizeof(line),
            "%016lx-%016lx rw-p 00000000 00:00 0 [heap]\n",
            task->vm->user_brk_start, task->vm->user_brk);
        if (n > 0) {
            if ((size_t)n >= sizeof(line)) n = sizeof(line) - 1;
            proc_stream_append(&stream, line, (uint64_t)n);
        }
    }
    if (task && task->stack_size > 0) {
        n = snprintf(line, sizeof(line),
            "%016lx-%016lx rw-p 00000000 00:00 0 [stack]\n",
            USER_STACK_TOP - task->stack_size,
            (uint64_t)USER_STACK_TOP);
        if (n > 0) {
            if ((size_t)n >= sizeof(line)) n = sizeof(line) - 1;
            proc_stream_append(&stream, line, (uint64_t)n);
        }
    }
    return stream.copied;
}

static uint64_t proc_self_cmdline_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char cmdline[128];
    uint64_t len;
    uint64_t remaining;
    task_t *task;
    
    task = procfs_get_task(node);
    if (task && task->name[0]) {
        len = 0;
        while (task->name[len] && len < 15) len++;
        memcpy(cmdline, task->name, len);
        cmdline[len] = '\0';
        len++;
    } else {
        cmdline[0] = 'i'; cmdline[1] = 'n'; cmdline[2] = 'i'; cmdline[3] = 't'; cmdline[4] = '\0';
        len = 5;
    }
    
    if (offset >= len) return 0;
    remaining = len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, cmdline + offset, size);
    return size;
}

static uint64_t proc_self_environ_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    const char *env;
    uint64_t len;
    uint64_t remaining;
    
    (void)node;
    
    env = "PATH=/bin:/usr/bin\0HOME=/\0TERM=linux\0";
    len = 38;
    
    if (offset >= len) return 0;
    remaining = len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, env + offset, size);
    return size;
}

static uint64_t proc_kmsg_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    int len;
    uint64_t remaining;

    (void)node;

    len = klog_snapshot(NULL, 0);
    if (len <= 0) return 0;
    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    return (uint64_t)klog_snapshot_range((char *)buffer, (int)offset,
                                         (int)size);
}

static uint64_t proc_sysrq_trigger_read(vfs_node_t *node, uint64_t offset,
                                        uint64_t size, uint8_t *buffer) {
    static const char help[] = "SysRq trigger: write one of h s u b m t w\n";
    uint64_t len;
    uint64_t remaining;

    (void)node;
    len = sizeof(help) - 1;
    if (offset >= len) return 0;
    remaining = len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, help + offset, size);
    return size;
}

static uint64_t proc_sysrq_trigger_write(vfs_node_t *node, uint64_t offset,
                                         uint64_t size, uint8_t *buffer) {
    uint64_t i;

    (void)node;
    (void)offset;
    if (!current_task || !creds_has_capability(current_task, 21)) return (uint64_t)-EPERM;
    for (i = 0; i < size; i++) {
        if (buffer[i] == '\n' || buffer[i] == '\r' ||
            buffer[i] == ' ' || buffer[i] == '\0') continue;
        sysrq_handle_key((char)buffer[i], 0);
    }
    return size;
}

#include <lebirun/inotify.h>

static uint64_t proc_inotify_u64_read(vfs_node_t *node, uint64_t offset,
                                      uint64_t size, uint8_t *buffer,
                                      uint64_t value) {
    char buf[32];
    int len;
    uint64_t remaining;

    (void)node;
    len = snprintf(buf, sizeof(buf), "%lu\n", value);
    if (len <= 0) return 0;
    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_inotify_u64_write(vfs_node_t *node, uint64_t offset,
                                       uint64_t size, uint8_t *buffer,
                                       int which) {
    uint64_t v = 0;
    uint64_t i;
    uint64_t ndigits = 0;

    (void)node;
    (void)offset;
    if (!current_task || (current_task->uid != 0 && current_task->euid != 0))
        return size;
    for (i = 0; i < size; i++) {
        if (buffer[i] >= '0' && buffer[i] <= '9') {
            if (v > UINT64_MAX / 10) return size;
            v = v * 10 + (uint64_t)(buffer[i] - '0');
            if (v > 1048576) return size;
            ndigits++;
        } else if (buffer[i] == '\n' || buffer[i] == '\r' ||
                   buffer[i] == ' ' || buffer[i] == '\0') {
            continue;
        } else {
            return size;
        }
    }
    if (ndigits == 0 || v == 0) return size;
    if (which == 0) inotify_set_max_instances(v);
    else if (which == 1) inotify_set_max_watches(v);
    else inotify_set_max_queued(v);
    return size;
}

static uint64_t proc_inotify_instances_read(vfs_node_t *node, uint64_t offset,
                                            uint64_t size, uint8_t *buffer) {
    return proc_inotify_u64_read(node, offset, size, buffer,
                                 inotify_get_max_instances());
}

static uint64_t proc_inotify_instances_write(vfs_node_t *node, uint64_t offset,
                                             uint64_t size, uint8_t *buffer) {
    return proc_inotify_u64_write(node, offset, size, buffer, 0);
}

static uint64_t proc_inotify_watches_read(vfs_node_t *node, uint64_t offset,
                                          uint64_t size, uint8_t *buffer) {
    return proc_inotify_u64_read(node, offset, size, buffer,
                                 inotify_get_max_watches());
}

static uint64_t proc_inotify_watches_write(vfs_node_t *node, uint64_t offset,
                                           uint64_t size, uint8_t *buffer) {
    return proc_inotify_u64_write(node, offset, size, buffer, 1);
}

static uint64_t proc_inotify_queued_read(vfs_node_t *node, uint64_t offset,
                                         uint64_t size, uint8_t *buffer) {
    return proc_inotify_u64_read(node, offset, size, buffer,
                                 inotify_get_max_queued());
}

static uint64_t proc_inotify_queued_write(vfs_node_t *node, uint64_t offset,
                                          uint64_t size, uint8_t *buffer) {
    return proc_inotify_u64_write(node, offset, size, buffer, 2);
}

static vfs_node_t *procfs_get_sys(void);
static vfs_node_t *procfs_get_sys_fs(void);
static vfs_node_t *procfs_get_sys_fs_inotify(void);

static dirent_t *proc_sys_readdir(vfs_node_t *node, uint64_t index) {
    (void)node;
    if (index == 0) {
        strcpy(proc_self_dirent.name, "fs");
        proc_self_dirent.inode = 2000;
        proc_self_dirent.type = VFS_DIRECTORY;
        return &proc_self_dirent;
    }
    return NULL;
}

static vfs_node_t *proc_sys_finddir(vfs_node_t *node, const char *name) {
    (void)node;
    if (strcmp(name, "fs") == 0) return procfs_get_sys_fs();
    return NULL;
}

static dirent_t *proc_sys_fs_readdir(vfs_node_t *node, uint64_t index) {
    (void)node;
    if (index == 0) {
        strcpy(proc_self_dirent.name, "inotify");
        proc_self_dirent.inode = 2001;
        proc_self_dirent.type = VFS_DIRECTORY;
        return &proc_self_dirent;
    }
    return NULL;
}

static vfs_node_t *proc_sys_fs_finddir(vfs_node_t *node, const char *name) {
    (void)node;
    if (strcmp(name, "inotify") == 0) return procfs_get_sys_fs_inotify();
    return NULL;
}

static dirent_t *proc_inotify_readdir(vfs_node_t *node, uint64_t index) {
    static const char *names[] = {
        "max_user_instances", "max_user_watches", "max_queued_events"
    };
    (void)node;
    if (index < 3) {
        strcpy(proc_self_dirent.name, names[index]);
        proc_self_dirent.inode = 2002 + index;
        proc_self_dirent.type = VFS_FILE;
        return &proc_self_dirent;
    }
    return NULL;
}

static vfs_node_t *proc_inotify_finddir(vfs_node_t *node, const char *name) {
    vfs_node_t *n;
    (void)node;
    n = NULL;
    if (strcmp(name, "max_user_instances") == 0)
        n = procfs_lazy_node(&proc_inotify_max_instances,
                             "max_user_instances", VFS_FILE,
                             procfs_get_sys_fs_inotify(),
                             proc_inotify_instances_read, NULL, NULL);
    else if (strcmp(name, "max_user_watches") == 0)
        n = procfs_lazy_node(&proc_inotify_max_watches, "max_user_watches",
                             VFS_FILE, procfs_get_sys_fs_inotify(),
                             proc_inotify_watches_read, NULL, NULL);
    else if (strcmp(name, "max_queued_events") == 0)
        n = procfs_lazy_node(&proc_inotify_max_queued, "max_queued_events",
                             VFS_FILE, procfs_get_sys_fs_inotify(),
                             proc_inotify_queued_read, NULL, NULL);
    if (n) {
        n->write = NULL;
        if (strcmp(name, "max_user_instances") == 0)
            n->write = proc_inotify_instances_write;
        else if (strcmp(name, "max_user_watches") == 0)
            n->write = proc_inotify_watches_write;
        else
            n->write = proc_inotify_queued_write;
        n->mask = 0644;
    }
    return n;
}

static vfs_node_t *procfs_get_sys(void) {
    return procfs_lazy_node(&proc_sys, "sys", VFS_DIRECTORY, &procfs_root,
                            NULL, proc_sys_readdir, proc_sys_finddir);
}

static vfs_node_t *procfs_get_sys_fs(void) {
    return procfs_lazy_node(&proc_sys_fs, "fs", VFS_DIRECTORY,
                            procfs_get_sys(), NULL, proc_sys_fs_readdir,
                            proc_sys_fs_finddir);
}

static vfs_node_t *procfs_get_sys_fs_inotify(void) {
    return procfs_lazy_node(&proc_sys_fs_inotify, "inotify", VFS_DIRECTORY,
                            procfs_get_sys_fs(), NULL, proc_inotify_readdir,
                            proc_inotify_finddir);
}

static uint64_t proc_schedstat_read(vfs_node_t *node, uint64_t offset,
                                    uint64_t size, uint8_t *buffer) {
    char buf[256];
    task_t *t;
    int running;
    int blocked;
    int stopped;
    int dead;
    uint64_t switches;
    int len;
    uint64_t remaining;

    (void)node;
    running = 0;
    blocked = 0;
    stopped = 0;
    dead = 0;
    switches = 0;
    lock_scheduler();
    t = all_tasks_head;
    while (t) {
        if (t->state == TASK_RUNNING || t->state == TASK_READY) running++;
        else if (t->state == TASK_BLOCKED) blocked++;
        else if (t->state == TASK_STOPPED) stopped++;
        else if (t->state == TASK_DEAD) dead++;
        switches += t->voluntary_context_switches;
        switches += t->involuntary_context_switches;
        t = t->all_next;
    }
    unlock_scheduler();
    len = snprintf(buf, sizeof(buf),
                   "running %d\nblocked %d\nstopped %d\ndead %d\n"
                   "ctxt %lu\njiffies %lu\n",
                   running, blocked, stopped, dead, switches, tick_count);
    if (len <= 0) return 0;
    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint8_t proc_boot_id_value[16];
static int proc_boot_id_ready;

static uint64_t proc_boot_id_read(vfs_node_t *node, uint64_t offset,
                                  uint64_t size, uint8_t *buffer) {
    char buf[40];
    int pos;
    int i;
    int len;
    uint64_t remaining;

    (void)node;
    if (!proc_boot_id_ready) {
        rng_fill(proc_boot_id_value, sizeof(proc_boot_id_value));
        proc_boot_id_ready = 1;
    }
    pos = 0;
    for (i = 0; i < 16; i++) {
        pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos, "%02x",
                        proc_boot_id_value[i]);
        if (i == 3 || i == 5 || i == 7 || i == 9) buf[pos++] = '-';
    }
    buf[pos++] = '\n';
    len = pos;
    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_version_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char ver[128];
    int len;
    uint64_t remaining;
    
    (void)node;
    
    len = snprintf(ver, sizeof(ver), "%s version %s (%s %s) #1 SMP PREEMPT\n",
        SYSNAME, RELEASE, KERNEL_BUILD_DATE, KERNEL_BUILD_TIME);
    
    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, ver + offset, size);
    return size;
}

static uint64_t proc_cpu_stopped_ticks(cpu_info_t *cpu);
extern volatile uint64_t cpu_idle_ticks;

static uint64_t proc_uptime_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char buf[64];
    uint64_t uptime, idle, frequency;
    int len, i;
    uint64_t remaining;

    (void)node;

    frequency = pit_freq ? pit_freq : 1000;
    uptime = timekeeping_monotonic_ns() / 10000000;
    idle = cpu_idle_ticks;
    for (i = 0; cpus && i < cpu_count; i++)
        idle += proc_cpu_stopped_ticks(&cpus[i]);
    len = snprintf(buf, sizeof(buf), "%lu.%02lu %lu.%02lu\n",
                   uptime / 100, uptime % 100,
                   idle / frequency, idle % frequency * 100 / frequency);

    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_meminfo_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char buf[768];
    uint64_t total_kb;
    uint64_t free_pages_kb;
    uint64_t used_kb;
    uint64_t reclaimable_kb;
    uint64_t heap_total_kb;
    uint64_t heap_used_kb;
    uint64_t slab_kb;
    uint64_t avail_kb;
    int len;
    uint64_t remaining;

    (void)node;

    reclaimable_kb = (ext4_reclaimable_pages() + squashfs_reclaimable_pages()) *
                     (PAGE_SIZE / 1024);
    total_kb = pfa_get_total_ram_kb();
    free_pages_kb = pfa_count_free() * 4;
    used_kb = total_kb > free_pages_kb ? total_kb - free_pages_kb : 0;
    if (reclaimable_kb > used_kb) reclaimable_kb = used_kb;
    heap_total_kb = kernel_heap.total_size / 1024;
    heap_used_kb = kernel_heap.used_size / 1024;
    slab_kb = slab_get_total_pages() * 4;
    avail_kb = total_kb - used_kb + reclaimable_kb;

    len = snprintf(buf, sizeof(buf),
        "MemTotal:      %8lu kB\n"
        "MemFree:       %8lu kB\n"
        "MemAvailable:  %8lu kB\n"
        "MemUsed:       %8lu kB\n"
        "MemAllUsed:    %8lu kB\n"
        "MemReclaimable: %8lu kB\n"
        "Buffers:       %8lu kB\n"
        "Cached:        %8lu kB\n"
        "SwapCached:    %8lu kB\n"
        "SwapTotal:     %8lu kB\n"
        "SwapFree:      %8lu kB\n"
        "Shmem:         %8lu kB\n"
        "SReclaimable:  %8lu kB\n"
        "HeapTotal:     %8lu kB\n"
        "HeapUsed:      %8lu kB\n"
        "Slab:          %8lu kB\n",
        total_kb,
        free_pages_kb,
        avail_kb,
        used_kb,
        used_kb,
        reclaimable_kb,
        0UL,
        reclaimable_kb,
        0UL,
        0UL,
        0UL,
        ramfs_tmpfs_bytes() / 1024,
        0UL,
        heap_total_kb,
        heap_used_kb,
        slab_kb);
    
    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_cpuinfo_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char *info;
    size_t capacity;
    uint64_t len, remaining;
    uint32_t signature, family, model;
    int written, i;

    (void)node;

    capacity = (size_t)(cpu_count > 0 ? cpu_count : 1) * 160;
    info = (char *)kmalloc(capacity);
    if (!info) return 0;
    len = 0;
    for (i = 0; cpus && i < cpu_count; i++) {
        if (!cpus[i].active) continue;
        signature = cpus[i].cpu_signature;
        family = (signature >> 8) & 0xf;
        model = (signature >> 4) & 0xf;
        if (family == 6 || family == 15) model |= ((signature >> 16) & 0xf) << 4;
        if (family == 15) family += (signature >> 20) & 0xff;
        written = snprintf(info + len, capacity - len,
            "processor\t: %d\n"
            "vendor_id\t: %s\n"
            "cpu family\t: %u\n"
            "model\t\t: %u\n"
            "stepping\t: %u\n"
            "apicid\t\t: %lu\n\n",
            i, cpus[i].vendor, family, model, signature & 0xf, cpus[i].lapic_id);
        if (written < 0) break;
        len += (uint64_t)written;
        if (len >= capacity) {
            len = capacity;
            break;
        }
    }
    
    if (offset >= len) {
        kfree(info);
        return 0;
    }
    remaining = len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, info + offset, size);
    kfree(info);
    return size;
}

static uint64_t proc_loadavg_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char buf[96];
    int len, running, total;
    uint64_t remaining, averages[3];

    (void)node;
    task_get_load_stats(averages, &running, &total);
    len = snprintf(buf, sizeof(buf), "%lu.%02lu %lu.%02lu %lu.%02lu %d/%d %d\n",
                   averages[0] / 100, averages[0] % 100,
                   averages[1] / 100, averages[1] % 100,
                   averages[2] / 100, averages[2] % 100,
                   running, total, task_last_id());

    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_self_stat_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char buf[512];
    int len;
    uint64_t remaining;
    task_t *task;
    uint64_t utime_val;
    uint64_t stime_val;
    uint64_t starttime_val;
    uint64_t vsize_val;
    uint64_t rss_val;
    task_state_t state;
    uint64_t frequency;
    unsigned int threads;
    pid_t group;
    task_t *member;
    int nice;

    len = 0;
    task = task_find_retain(procfs_node_pid(node));
    
    if (task) {
        state = task->state;
        frequency = pit_freq ? pit_freq : 1000;
        utime_val = task->utime * 100 / frequency;
        stime_val = task->stime * 100 / frequency;
        starttime_val = task->start_tick * 100 / frequency;
        nice = task_get_nice(task);
        group = task->thread ? task->ppid : task->pid;
        threads = 0;
        lock_scheduler();
        for (member = all_tasks_head; member; member = member->all_next) {
            if ((member->thread ? member->ppid : member->pid) == group &&
                (member == task || member->state != TASK_DEAD))
                threads++;
        }
        unlock_scheduler();
        vsize_val = task->vm->user_pages_count * 4096;
        rss_val = task->vm->user_pages_count;
        if (task->is_kernel_task && rss_val == 0) {
            vsize_val = task->kernel_stack_size;
            rss_val = task->kernel_stack_size / 4096;
        }
        len = snprintf(buf, sizeof(buf),
            "%d (%s) %c %d %d %d 0 -1 0 0 0 0 0 %lu %lu 0 0 %d %d %u 0 %lu %lu %lu -1 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
            task->pid,
            task->name[0] ? task->name : "unknown",
            state == TASK_RUNNING || state == TASK_READY ? 'R' :
            state == TASK_BLOCKED ? 'S' :
            state == TASK_STOPPED ? 'T' :
            state == TASK_DEAD ? 'Z' : '?',
            task->ppid,
            task->pgid,
            task->sid,
            utime_val,
            stime_val,
            20 + nice,
            nice,
            threads,
            starttime_val,
            vsize_val,
            rss_val);
        task_release_ref(task);
    }
    
    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_self_statm_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char buf[128];
    int len;
    uint64_t pages, shared, remaining, addr, end;
    task_t *task;
    task_file_map_t *map;
    int i;

    len = 0;
    task = task_find_retain(procfs_node_pid(node));
    if (task) {
        task_vm_lock(task);
        pages = task->vm->user_pages_count;
        shared = 0;
        for (i = 0; i < task->vm->file_map_count; i++) {
            map = &task->vm->file_maps[i];
            if (!(map->map_flags & (TASK_VMA_FILE | TASK_VMA_SHARED)) ||
                (map->map_flags & TASK_VMA_DEVICE)) continue;
            end = map->vaddr + map->memsz;
            for (addr = map->vaddr & ~(PAGE_SIZE - 1); addr < end; addr += PAGE_SIZE)
                if (vmm_get_phys_in_pml4(task->pml4_phys, addr)) shared++;
        }
        task_vm_unlock(task);
        if (shared > pages) shared = pages;
        len = snprintf(buf, sizeof(buf), "%lu %lu %lu 1 0 %lu 0\n",
                       pages, pages, shared, pages);
        task_release_ref(task);
    }

    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_self_comm_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char buf[32];
    int len;
    uint64_t remaining;
    task_t *task;
    
    len = 0;
    task = procfs_get_task(node);
    
    if (task) {
        len = snprintf(buf, sizeof(buf), "%s\n",
            task->name[0] ? task->name : "unknown");
    }
    
    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_self_limits_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    static const char *names[] = {
        "Max cpu time", "Max file size", "Max data size",
        "Max stack size", "Max core file size", "Max resident set",
        "Max processes", "Max open files", "Max locked memory",
        "Max address space", "Max file locks", "Max pending signals",
        "Max msgqueue size", "Max nice priority",
        "Max realtime priority", "Max realtime timeout"
    };
    static const char *units[] = {
        "seconds", "bytes", "bytes", "bytes", "bytes", "bytes",
        "processes", "files", "bytes", "bytes", "locks", "signals",
        "bytes", "", "", "us"
    };
    char buf[2048];
    char soft_text[32];
    char hard_text[32];
    uint64_t len;
    uint64_t remaining;
    unsigned long soft;
    unsigned long hard;
    task_t *task;
    int written;
    int resource;

    task = procfs_get_task(node);
    if (!task) return 0;
    written = snprintf(buf, sizeof(buf),
        "Limit                     Soft Limit           Hard Limit           Units     \n");
    if (written < 0) return 0;
    len = (uint64_t)written;
    for (resource = 0; resource < 16 && len < sizeof(buf); resource++) {
        soft = task_rlimit_get(task, resource, 0);
        hard = task_rlimit_get(task, resource, 1);
        if (soft == (unsigned long)-1)
            strcpy(soft_text, "unlimited");
        else
            snprintf(soft_text, sizeof(soft_text), "%lu", soft);
        if (hard == (unsigned long)-1)
            strcpy(hard_text, "unlimited");
        else
            snprintf(hard_text, sizeof(hard_text), "%lu", hard);
        written = snprintf(buf + len, sizeof(buf) - len,
            "%-25s %-20s %-20s %s\n", names[resource], soft_text,
            hard_text, units[resource]);
        if (written < 0) break;
        if ((uint64_t)written >= sizeof(buf) - len) {
            len = sizeof(buf) - 1;
            break;
        }
        len += (uint64_t)written;
    }
    
    if (offset >= len) return 0;
    remaining = len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_self_io_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char buf[256];
    uint64_t len;
    uint64_t remaining;
    task_t *task;
    int written;
    
    task = procfs_get_task(node);
    if (!task) return 0;
    written = snprintf(buf, sizeof(buf),
        "rchar: %lu\n"
        "wchar: %lu\n"
        "syscr: %lu\n"
        "syscw: %lu\n"
        "read_bytes: %lu\n"
        "write_bytes: %lu\n"
        "cancelled_write_bytes: 0\n",
        task->read_characters, task->written_characters,
        task->read_calls, task->write_calls,
        task->file_read_bytes, task->file_write_bytes);
    if (written < 0) return 0;
    len = (uint64_t)written;
    
    if (offset >= len) return 0;
    remaining = len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_cpu_stopped_ticks(cpu_info_t *cpu) {
    uint64_t start;

    if (!__atomic_load_n(&cpu->tick_stopped, __ATOMIC_ACQUIRE)) return 0;
    start = cpu->tick_stop_tick;
    return tick_count > start ? tick_count - start : 0;
}

static uint64_t proc_stat_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char *buf;
    size_t capacity;
    int len;
    int written;
    int i;
    uint64_t process_count;
    int blocked;
    uint64_t remaining;
    uint64_t uptime_ns;
    uint64_t btime;
    extern volatile uint64_t cpu_user_ticks;
    extern volatile uint64_t cpu_system_ticks;
    uint64_t user_t;
    uint64_t sys_t;
    uint64_t idle_t;
    uint64_t running;
    task_t *t;
    extern volatile uint64_t task_context_switches;
    extern uint64_t hardware_interrupts;
    
    (void)node;
    
    user_t = cpu_user_ticks;
    sys_t = cpu_system_ticks;
    idle_t = cpu_idle_ticks;
    for (i = 0; cpus && i < cpu_count; i++)
        idle_t += proc_cpu_stopped_ticks(&cpus[i]);
    
    running = 0;
    blocked = 0;
    lock_scheduler();
    for (t = all_tasks_head; t; t = t->all_next) {
        if (t->state == TASK_RUNNING || t->state == TASK_READY)
            running++;
        if (t->state == TASK_BLOCKED) blocked++;
    }
    unlock_scheduler();
    if (running == 0) running = 1;
    
    uptime_ns = timekeeping_monotonic_ns();
    btime = timekeeping_realtime_ns();
    btime = btime > uptime_ns ? (btime - uptime_ns) / 1000000000ULL : 0;
    
    process_count = __atomic_load_n(&task_processes_created, __ATOMIC_RELAXED);
    capacity = (size_t)(cpu_count + 10) * 96;
    buf = (char *)kmalloc(capacity);
    if (!buf) return 0;
    len = snprintf(buf, capacity,
        "cpu  %lu 0 %lu %lu 0 0 0 0 0 0\n",
        user_t, sys_t, idle_t);
    for (i = 0; i < cpu_count && len < (int)capacity; i++) {
        written = snprintf(buf + len, capacity - (size_t)len,
            "cpu%d %lu 0 %lu %lu 0 0 0 0 0 0\n", i,
            cpus ? cpus[i].user_ticks : 0,
            cpus ? cpus[i].system_ticks : 0,
            cpus ? cpus[i].idle_ticks + proc_cpu_stopped_ticks(&cpus[i]) : 0);
        if (written < 0) break;
        len += written;
    }
    if (len < (int)capacity) {
        written = snprintf(buf + len, capacity - (size_t)len,
        "intr %lu 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n"
        "ctxt %lu\n"
        "btime %lu\n"
        "processes %lu\n"
        "procs_running %lu\n"
        "procs_blocked %d\n"
        "softirq 0 0 0 0 0 0 0 0 0 0 0\n",
        __atomic_load_n(&hardware_interrupts, __ATOMIC_RELAXED),
        task_context_switches,
        btime,
        process_count,
        running,
        blocked);
        if (written > 0) len += written;
    }
    if (len > (int)capacity) len = (int)capacity;
    
    if (offset >= (uint64_t)len) {
        kfree(buf);
        return 0;
    }
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    kfree(buf);
    return size;
}

static void proc_mount_escape(proc_stream_t *stream, const char *text) {
    const char *start;
    const char *escape;

    start = text;
    for (; *text; text++) {
        switch (*text) {
            case ' ': escape = "\\040"; break;
            case '\t': escape = "\\011"; break;
            case '\n': escape = "\\012"; break;
            case '\\': escape = "\\134"; break;
            default: continue;
        }
        proc_stream_append(stream, start, text - start);
        proc_stream_append(stream, escape, 4);
        start = text + 1;
    }
    proc_stream_append(stream, start, text - start);
}

static uint64_t proc_mounts_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    int mount_count;
    int i;
    vfs_mount_t *mount;
    const char *device;
    const char *path;
    const char *fsname;
    uint64_t flags;
    proc_stream_t stream;
    
    (void)node;

    stream.offset = offset;
    stream.size = size;
    stream.buffer = buffer;
    stream.position = 0;
    stream.copied = 0;
    mount_count = vfs_get_mount_count();
    for (i = 0; i < mount_count; ++i) {
        mount = vfs_get_mount(i);
        if (!mount) continue;

        device = mount->device[0] ? mount->device :
            (mount->fs_type && mount->fs_type->name ? mount->fs_type->name : "unknown");
        path = mount->path[0] ? mount->path : "/";
        fsname = mount->fs_type && mount->fs_type->name ? mount->fs_type->name : "unknown";
        flags = mount->flags;
        proc_mount_escape(&stream, device);
        proc_stream_append(&stream, " ", 1);
        proc_mount_escape(&stream, path);
        proc_stream_append(&stream, " ", 1);
        proc_mount_escape(&stream, fsname);
        proc_stream_append(&stream, " ", 1);
        proc_stream_append(&stream, flags & VFS_MS_RDONLY ? "ro" : "rw", 2);
        if (flags & VFS_MS_NOSUID) proc_stream_append(&stream, ",nosuid", 7);
        if (flags & VFS_MS_NODEV) proc_stream_append(&stream, ",nodev", 6);
        if (flags & VFS_MS_NOEXEC) proc_stream_append(&stream, ",noexec", 7);
        proc_stream_append(&stream, " 0 0\n", 5);
    }
    return stream.copied;
}

static uint64_t proc_filesystems_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    const char *buf;
    uint64_t len;
    uint64_t remaining;
    
    (void)node;
    
    buf = 
        "nodev\tprocfs\n"
        "nodev\tdevfs\n"
        "nodev\tramfs\n"
        "\text2\n"
        "\text4\n";
    
    len = 0;
    while (buf[len]) len++;
    
    if (offset >= len) return 0;
    remaining = len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_cmdline_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    const char *raw;
    const char *source;
    uint64_t len;
    uint64_t total;
    uint64_t copied;
    uint64_t chunk;
    
    (void)node;
    
    raw = cmdline_get();
    source = raw[0] ? raw : "console=tty0 root=/dev/ram0 rw";
    len = strlen(source);
    total = len + 1;
    if (offset >= total || size == 0) return 0;
    if (size > total - offset) size = total - offset;
    copied = 0;
    if (offset < len) {
        chunk = len - offset;
        if (chunk > size) chunk = size;
        memcpy(buffer, source + offset, chunk);
        copied = chunk;
    }
    if (copied < size) buffer[copied++] = '\n';
    return copied;
}

static uint64_t proc_devices_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    const char *buf;
    uint64_t len;
    uint64_t remaining;
    
    (void)node;
    
    buf = 
        "Character devices:\n"
        "  1 mem\n"
        "  4 tty\n"
        "  5 /dev/tty\n"
        "  5 /dev/console\n"
        "  5 /dev/ptmx\n"
        " 10 misc\n"
        "136 pts\n"
        "\n"
        "Block devices:\n"
        "  8 sd\n";
    
    len = 0;
    while (buf[len]) len++;
    
    if (offset >= len) return 0;
    remaining = len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_interrupts_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    char buf[512];
    int len;
    uint64_t remaining;
    
    (void)node;
    
    len = snprintf(buf, sizeof(buf),
        "           CPU0\n"
        "  0:    %8lu   PIT timer\n"
        "  1:    %8lu   i8042 keyboard\n"
        " 14:    %8lu   IDE\n"
        " 15:    %8lu   IDE\n"
        "NMI:           0   Non-maskable interrupts\n"
        "LOC:           0   Local timer interrupts\n"
        "ERR:           0\n",
        tick_count, tick_count / 100, 0UL, 0UL);
    
    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static uint64_t proc_vmstat_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    extern uint64_t pfa_count_free(void);
    uint64_t free_pages;
    char buf[1024];
    int len;
    uint64_t remaining;
    
    (void)node;
    
    free_pages = pfa_count_free();
    
    len = snprintf(buf, sizeof(buf),
        "nr_free_pages %lu\n"
        "nr_alloc_batch 0\n"
        "nr_inactive_anon 0\n"
        "nr_active_anon 0\n"
        "nr_inactive_file 0\n"
        "nr_active_file 0\n"
        "nr_unevictable 0\n"
        "nr_mlock 0\n"
        "nr_anon_pages 0\n"
        "nr_mapped 0\n"
        "nr_file_pages 0\n"
        "nr_dirty 0\n"
        "nr_writeback 0\n"
        "nr_slab_reclaimable 0\n"
        "nr_slab_unreclaimable 0\n"
        "nr_page_table_pages 0\n"
        "nr_kernel_stack 0\n"
        "pgpgin 0\n"
        "pgpgout 0\n"
        "pswpin 0\n"
        "pswpout 0\n"
        "pgalloc_normal 0\n"
        "pgfree 0\n"
        "pgactivate 0\n"
        "pgdeactivate 0\n"
        "pgfault 0\n"
        "pgmajfault 0\n",
        free_pages);
    
    if (offset >= (uint64_t)len) return 0;
    remaining = (uint64_t)len - offset;
    if (size > remaining) size = remaining;
    memcpy(buffer, buf + offset, size);
    return size;
}

static const char proc_memdetail_names[] =
    "MemAllUsedKB\0"
    "PFANetAllocatedKB\0"
    "KernelImageKB\0"
    "KernelReclaimedPages\0"
    "KernelReclaimedKB\0"
    "BitmapKB\0"
    "DemandBitmapBytes\0"
    "DemandBitmapExtPages\0"
    "DemandBitmapExtKB\0"
    "EarlyHeapTotalKB\0"
    "EarlyHeapUsedKB\0"
    "HeapCommitPages\0"
    "HeapCommitKB\0"
    "HeapReservePages\0"
    "HeapAllocatedBytes\0"
    "HeapVirtualSpanBytes\0"
    "TaskCount\0"
    "TaskStructBytes\0"
    "TaskFPUBytes\0"
    "TaskFDBytes\0"
    "TaskPageArrayBytes\0"
    "TaskFileMapBytes\0"
    "KernelStackSlots\0"
    "KernelStackPages\0"
    "KernelStackKB\0"
    "SlabPages\0"
    "SlabKB\0"
    "AHCIPages\0"
    "AHCIKB\0"
    "PT_VMMPTPages\0"
    "PT_VMMPTKB\0"
    "PT_HeapPTPages\0"
    "PT_HeapPTKB\0"
    "UserELFPages\0"
    "UserELFKB\0"
    "UserHeapPages\0"
    "UserHeapKB\0"
    "UserMmapPages\0"
    "UserMmapKB\0"
    "UserStackPages\0"
    "UserStackKB\0"
    "UserPDPages\0"
    "UserPDKB\0"
    "UserPTPages\0"
    "UserPTKB\0"
    "ActiveUserPages\0"
    "ActiveUserKB\0"
    "CurrentUserPages\0"
    "CurrentUserKB\0"
    "CurrentUserPTPages\0"
    "CurrentUserPTKB\0"
    "CurrentELFPages\0"
    "CurrentHeapPages\0"
    "CurrentHeapKB\0"
    "CurrentMmapPages\0"
    "CurrentMmapKB\0"
    "CurrentStackPages\0"
    "CurrentStackKB\0"
    "DeadUserPages\0"
    "DeadUserKB\0"
    "DeadELFPages\0"
    "DeadELFKB\0"
    "DeadHeapPages\0"
    "DeadHeapKB\0"
    "DeadMmapPages\0"
    "DeadMmapKB\0"
    "DeadStackPages\0"
    "DeadStackKB\0"
    "DeadPDPages\0"
    "DeadPDKB\0"
    "DeadUserPTPages\0"
    "DeadUserPTKB\0"
    "DeadExecOldPages\0"
    "DeadExecOldKB\0"
    "ExecCleanupEntries\0"
    "ExecCleanupPages\0"
    "ExecCleanupKB\0"
    "ExecCachePages\0"
    "ExecCacheKB\0"
    "ExecReclaimPages\0"
    "ExecReclaimKB\0"
    "ExecNonReclaimPages\0"
    "ExecNonReclaimKB\0"
    "CurrentExecReclaimed\0"
    "PartialExecReclaimed\0"
    "OverlayCacheNodes\0"
    "OverlayCacheCap\0"
    "OverlayCacheBytes\0"
    "SquashCacheNodes\0"
    "SquashCacheCap\0"
    "SquashCacheBytes\0"
    "SquashCacheData\0"
    "SquashModulePages\0"
    "SquashModuleKB\0"
    "SquashDecompFail\0"
    "SquashDecompOver\0"
    "SquashDecompPadded\0"
    "ConsoleBuffers\0"
    "ConsoleBytes\0"
    "PFARefActiveNodes\0"
    "PFARefFreeNodes\0";

typedef struct {
    uint64_t zero;
    uint64_t mem_all_used_kb;
    uint64_t pfa_used_kb;
    uint64_t kern_kb;
    uint64_t kernel_reclaimed_pages;
    uint64_t bitmap_kb;
    uint64_t demand_bitmap_bytes;
    uint64_t demand_bitmap_extension_pages;
    uint64_t early_heap_total_kb;
    uint64_t early_heap_used_kb;
    uint64_t heap_committed;
    uint64_t heap_reserved;
    uint64_t heap_used;
    uint64_t heap_total;
    task_mem_stats_t task_stats;
    uint64_t kstack_slots;
    uint64_t kstack_pages;
    uint64_t slab_pages;
    uint64_t ahci_pages;
    uint64_t pt_pt_pages;
    uint64_t pt_heap_pt;
    uint64_t current_exec_reclaimed;
    uint64_t overlay_nodes;
    uint64_t overlay_capacity;
    uint64_t overlay_bytes;
    uint64_t sqfs_nodes;
    uint64_t sqfs_capacity;
    uint64_t sqfs_bytes;
    uint64_t sqfs_data_bytes;
    uint64_t sqfs_module_pages;
    uint64_t sqfs_decomp_failures;
    uint64_t sqfs_decomp_oversize;
    uint64_t sqfs_decomp_padded;
    uint64_t console_buffers;
    uint64_t console_bytes;
    uint64_t ref_active_nodes;
    uint64_t ref_free_nodes;
} proc_memdetail_snapshot_t;

typedef struct {
    uint16_t offset;
    uint16_t shift;
} proc_memdetail_field_t;

#define PROC_FIELD(member, shift) \
    { (uint16_t)__builtin_offsetof(proc_memdetail_snapshot_t, member), shift }
#define PROC_TASK_FIELD(member, shift) \
    { (uint16_t)(__builtin_offsetof(proc_memdetail_snapshot_t, task_stats) + \
      __builtin_offsetof(task_mem_stats_t, member)), shift }

static const proc_memdetail_field_t proc_memdetail_fields[] = {
    PROC_FIELD(mem_all_used_kb, 0),
    PROC_FIELD(pfa_used_kb, 0),
    PROC_FIELD(kern_kb, 0),
    PROC_FIELD(kernel_reclaimed_pages, 0),
    PROC_FIELD(kernel_reclaimed_pages, 2),
    PROC_FIELD(bitmap_kb, 0),
    PROC_FIELD(demand_bitmap_bytes, 0),
    PROC_FIELD(demand_bitmap_extension_pages, 0),
    PROC_FIELD(demand_bitmap_extension_pages, 2),
    PROC_FIELD(early_heap_total_kb, 0),
    PROC_FIELD(early_heap_used_kb, 0),
    PROC_FIELD(heap_committed, 0),
    PROC_FIELD(heap_committed, 2),
    PROC_FIELD(heap_reserved, 0),
    PROC_FIELD(heap_used, 0),
    PROC_FIELD(heap_total, 0),
    PROC_TASK_FIELD(task_count, 0),
    PROC_TASK_FIELD(task_struct_bytes, 0),
    PROC_TASK_FIELD(task_fpu_bytes, 0),
    PROC_TASK_FIELD(task_fd_bytes, 0),
    PROC_TASK_FIELD(task_page_array_bytes, 0),
    PROC_TASK_FIELD(task_file_map_bytes, 0),
    PROC_FIELD(kstack_slots, 0),
    PROC_FIELD(kstack_pages, 0),
    PROC_FIELD(kstack_pages, 2),
    PROC_FIELD(slab_pages, 0),
    PROC_FIELD(slab_pages, 2),
    PROC_FIELD(ahci_pages, 0),
    PROC_FIELD(ahci_pages, 2),
    PROC_FIELD(pt_pt_pages, 0),
    PROC_FIELD(pt_pt_pages, 2),
    PROC_FIELD(pt_heap_pt, 0),
    PROC_FIELD(pt_heap_pt, 2),
    PROC_TASK_FIELD(active_file_pages, 0),
    PROC_TASK_FIELD(active_file_pages, 2),
    PROC_TASK_FIELD(active_heap_pages, 0),
    PROC_TASK_FIELD(active_heap_pages, 2),
    PROC_TASK_FIELD(active_mmap_pages, 0),
    PROC_TASK_FIELD(active_mmap_pages, 2),
    PROC_TASK_FIELD(active_stack_pages, 0),
    PROC_TASK_FIELD(active_stack_pages, 2),
    PROC_TASK_FIELD(active_pd_pages, 0),
    PROC_TASK_FIELD(active_pd_pages, 2),
    PROC_TASK_FIELD(active_user_pt_pages, 0),
    PROC_TASK_FIELD(active_user_pt_pages, 2),
    PROC_TASK_FIELD(active_user_pages, 0),
    PROC_TASK_FIELD(active_user_pages, 2),
    PROC_TASK_FIELD(current_user_pages, 0),
    PROC_TASK_FIELD(current_user_pages, 2),
    PROC_TASK_FIELD(current_user_pt_pages, 0),
    PROC_TASK_FIELD(current_user_pt_pages, 2),
    PROC_TASK_FIELD(current_file_pages, 0),
    PROC_TASK_FIELD(current_heap_pages, 0),
    PROC_TASK_FIELD(current_heap_pages, 2),
    PROC_TASK_FIELD(current_mmap_pages, 0),
    PROC_TASK_FIELD(current_mmap_pages, 2),
    PROC_TASK_FIELD(current_stack_pages, 0),
    PROC_TASK_FIELD(current_stack_pages, 2),
    PROC_TASK_FIELD(dead_user_pages, 0),
    PROC_TASK_FIELD(dead_user_pages, 2),
    PROC_TASK_FIELD(dead_file_pages, 0),
    PROC_TASK_FIELD(dead_file_pages, 2),
    PROC_TASK_FIELD(dead_heap_pages, 0),
    PROC_TASK_FIELD(dead_heap_pages, 2),
    PROC_TASK_FIELD(dead_mmap_pages, 0),
    PROC_TASK_FIELD(dead_mmap_pages, 2),
    PROC_TASK_FIELD(dead_stack_pages, 0),
    PROC_TASK_FIELD(dead_stack_pages, 2),
    PROC_TASK_FIELD(dead_pd_pages, 0),
    PROC_TASK_FIELD(dead_pd_pages, 2),
    PROC_TASK_FIELD(dead_user_pt_pages, 0),
    PROC_TASK_FIELD(dead_user_pt_pages, 2),
    PROC_TASK_FIELD(dead_exec_old_pages, 0),
    PROC_TASK_FIELD(dead_exec_old_pages, 2),
    PROC_TASK_FIELD(exec_cleanup_entries, 0),
    PROC_TASK_FIELD(exec_cleanup_user_pages, 0),
    PROC_TASK_FIELD(exec_cleanup_user_pages, 2),
    PROC_FIELD(zero, 0),
    PROC_FIELD(zero, 0),
    PROC_FIELD(zero, 0),
    PROC_FIELD(zero, 0),
    PROC_FIELD(zero, 0),
    PROC_FIELD(zero, 0),
    PROC_FIELD(current_exec_reclaimed, 0),
    PROC_FIELD(zero, 0),
    PROC_FIELD(overlay_nodes, 0),
    PROC_FIELD(overlay_capacity, 0),
    PROC_FIELD(overlay_bytes, 0),
    PROC_FIELD(sqfs_nodes, 0),
    PROC_FIELD(sqfs_capacity, 0),
    PROC_FIELD(sqfs_bytes, 0),
    PROC_FIELD(sqfs_data_bytes, 0),
    PROC_FIELD(sqfs_module_pages, 0),
    PROC_FIELD(sqfs_module_pages, 2),
    PROC_FIELD(sqfs_decomp_failures, 0),
    PROC_FIELD(sqfs_decomp_oversize, 0),
    PROC_FIELD(sqfs_decomp_padded, 0),
    PROC_FIELD(console_buffers, 0),
    PROC_FIELD(console_bytes, 0),
    PROC_FIELD(ref_active_nodes, 0),
    PROC_FIELD(ref_free_nodes, 0)
};

#undef PROC_TASK_FIELD
#undef PROC_FIELD

_Static_assert(sizeof(proc_memdetail_snapshot_t) <= UINT16_MAX,
               "memdetail snapshot offset");
_Static_assert(sizeof(proc_memdetail_fields) /
                   sizeof(proc_memdetail_fields[0]) == 101,
               "memdetail field count");

static uint64_t proc_memdetail_write(vfs_node_t *node, uint64_t offset,
                                     uint64_t size, uint8_t *buffer) {
    uint64_t reclaimed;

    (void)node;
    if (!current_task || !creds_has_capability(current_task, 21)) return (uint64_t)-EPERM;
    if (offset || (size != 7 && (size != 8 || buffer[7] != '\n')) ||
        memcmp(buffer, "reclaim", 7) != 0) return (uint64_t)-EINVAL;
    task_reclaim_blocked_file_exec(64);
    reclaimed = task_reclaim_current_file_exec(64);
    console_reclaim_unused();
    klog_reclaim_unused();
    sysfs_reclaim_unused();
    ext4_reclaim_mounted_caches(64);
    squashfs_flush_cache();
    heap_reclaim_unused();
    kstack_reclaim_unused();
    __atomic_store_n(&proc_memdetail_exec_reclaimed, reclaimed, __ATOMIC_RELAXED);
    return size;
}

static uint64_t proc_memdetail_read(vfs_node_t *node, uint64_t offset,
                                    uint64_t size, uint8_t *buffer) {
    proc_memdetail_snapshot_t snapshot;
    proc_stream_t stream;
    const proc_memdetail_field_t *field;
    const char *field_name;
    const uint8_t *snapshot_bytes;
    uint64_t total_kb;
    uint64_t free_kb;
    uint64_t value;
    uint64_t index;

    (void)node;
    memset(&snapshot, 0, sizeof(snapshot));
    snapshot.current_exec_reclaimed =
        __atomic_load_n(&proc_memdetail_exec_reclaimed, __ATOMIC_RELAXED);
    task_get_memory_stats(&snapshot.task_stats);
    overlay_cache_stats(&snapshot.overlay_nodes,
                        &snapshot.overlay_capacity,
                        &snapshot.overlay_bytes);
    squashfs_cache_stats(&snapshot.sqfs_nodes,
                         &snapshot.sqfs_capacity,
                         &snapshot.sqfs_bytes,
                         &snapshot.sqfs_data_bytes);
    squashfs_decomp_stats(&snapshot.sqfs_decomp_failures,
                          &snapshot.sqfs_decomp_oversize,
                          &snapshot.sqfs_decomp_padded);
    console_memory_stats(&snapshot.console_buffers,
                         &snapshot.console_bytes);
    kstack_memory_stats(&snapshot.kstack_slots, &snapshot.kstack_pages);
    snapshot.ref_active_nodes = pfa_ref_active_nodes();
    snapshot.ref_free_nodes = pfa_ref_free_nodes();
    snapshot.pfa_used_kb = pfa_get_kernel_used_kb();
    snapshot.kern_kb = pfa_get_kernel_binary_kb();
    snapshot.bitmap_kb = pfa_get_bitmap_kb();
    total_kb = pfa_get_total_ram_kb();
    free_kb = pfa_count_free() * 4;
    snapshot.mem_all_used_kb = total_kb > free_kb ?
                               total_kb - free_kb : 0;
    snapshot.kernel_reclaimed_pages = pfa_get_kernel_reclaimed_pages();
    snapshot.early_heap_total_kb = heap_get_early_total() / 1024;
    snapshot.early_heap_used_kb = heap_get_early_used() / 1024;
    snapshot.heap_committed = demand_get_committed_pages();
    snapshot.heap_reserved = demand_get_reserved_pages();
    snapshot.demand_bitmap_bytes = demand_get_bitmap_bytes();
    snapshot.demand_bitmap_extension_pages =
        demand_get_bitmap_extension_pages();
    snapshot.heap_used = kernel_heap.used_size;
    snapshot.heap_total = kernel_heap.total_size;
    snapshot.slab_pages = slab_get_total_pages();
#if CONFIG_DRIVER_AHCI
    snapshot.ahci_pages = ahci_get_allocated_pages();
#endif
    snapshot.sqfs_module_pages = squashfs_get_module_pages();
    snapshot.pt_pt_pages = pt_vmm_pt_count;
    snapshot.pt_heap_pt = pt_get_heap_pt_count();

    stream.offset = offset;
    stream.size = size;
    stream.position = 0;
    stream.copied = 0;
    stream.buffer = buffer;
    field_name = proc_memdetail_names;
    snapshot_bytes = (const uint8_t *)&snapshot;
    for (index = 0;
         index < sizeof(proc_memdetail_fields) /
                     sizeof(proc_memdetail_fields[0]);
         index++) {
        field = &proc_memdetail_fields[index];
        value = *(const uint64_t *)(snapshot_bytes + field->offset);
        value <<= field->shift;
        proc_stream_named_value(&stream, field_name, value);
        while (*field_name) field_name++;
        field_name++;
    }
    return stream.copied;
}

typedef struct {
    const char *name;
    read_type_t read;
    vfs_node_t **slot;
} proc_file_t;

static const proc_file_t proc_root_files[] = {
    { "version", proc_version_read, &proc_version },
    { "uptime", proc_uptime_read, &proc_uptime },
    { "meminfo", proc_meminfo_read, &proc_meminfo },
    { "cpuinfo", proc_cpuinfo_read, &proc_cpuinfo },
    { "loadavg", proc_loadavg_read, &proc_loadavg },
    { "stat", proc_stat_read, &proc_stat },
    { "mounts", proc_mounts_read, &proc_mounts },
    { "filesystems", proc_filesystems_read, &proc_filesystems },
    { "cmdline", proc_cmdline_read, &proc_cmdline },
    { "devices", proc_devices_read, &proc_devices },
    { "interrupts", proc_interrupts_read, &proc_interrupts },
    { "vmstat", proc_vmstat_read, &proc_vmstat },
    { "memdetail", proc_memdetail_read, &proc_memdetail },
    { "kmsg", proc_kmsg_read, &proc_kmsg },
    { "sysrq-trigger", proc_sysrq_trigger_read, &proc_sysrq_trigger },
    { "schedstat", proc_schedstat_read, &proc_schedstat },
    { "boot_id", proc_boot_id_read, &proc_boot_id },
};

static uint64_t proc_smaps_rollup_read(vfs_node_t *node, uint64_t offset,
                                     uint64_t size, uint8_t *buffer) {
    char text[384];
    task_t *task;
    task_vm_t *vm;
    task_file_map_t *area;
    uint64_t pd;
    uint64_t start;
    uint64_t end;
    uint64_t address;
    uint64_t next;
    uint64_t flags;
    uint64_t phys;
    uint64_t mappings;
    uint64_t pss;
    uint64_t clean_private;
    uint64_t dirty_private;
    uint64_t clean_shared;
    uint64_t dirty_shared;
    int dirty;
    int length;
    int i;

    task = task_find_retain(procfs_node_pid(node));
    if (!task) return (uint64_t)-ESRCH;
    lock_scheduler();
    if (!task->is_user || task->state == TASK_DEAD || !task->pml4_phys) {
        length = -ESRCH;
    } else if (!current_task ||
               (current_task != task && !creds_has_capability(current_task, 19) &&
                (current_task->fsuid != task->uid || current_task->fsuid != task->euid ||
                 current_task->fsuid != task->suid || current_task->fsgid != task->gid ||
                 current_task->fsgid != task->egid || current_task->fsgid != task->sgid ||
                 !creds_get_dumpable(task)))) {
        length = -EACCES;
    } else {
        length = task_vm_trylock(task) ? 0 : -EAGAIN;
    }
    vm = task->vm;
    pd = task->pml4_phys;
    unlock_scheduler();
    if (length < 0) {
        task_release_ref(task);
        return (uint64_t)length;
    }

    start = UINT64_MAX;
    end = 0;
    pss = 0;
    clean_private = 0;
    dirty_private = 0;
    clean_shared = 0;
    dirty_shared = 0;
    for (i = 0; i < vm->file_map_count; i++) {
        area = &vm->file_maps[i];
        if (area->vaddr < start) start = area->vaddr;
        if (area->vaddr + area->memsz > end) end = area->vaddr + area->memsz;
    }
    if (vm->user_brk > vm->user_brk_start) {
        if (vm->user_brk_start < start) start = vm->user_brk_start;
        if (vm->user_brk > end) end = vm->user_brk;
    }
    for (address = 0; address < (1ULL << 47); address = next) {
        phys = vmm_get_page_and_next(pd, address, &flags, &next);
        if (!phys) continue;
        if (address < start) start = address;
        if (address + PAGE_SIZE > end) end = address + PAGE_SIZE;
        dirty = (flags & VMM_PTE_DIRTY) != 0;
        if (flags & VMM_PTE_NOFREE) {
            if (!(flags & VMM_PTE_SHARED)) continue;
            mappings = shm_mapping_count(vm, address);
            if (!mappings) continue;
        } else {
            mappings = pfa_page_mapping_count(phys, &dirty);
        }
        pss += (PAGE_SIZE << 12) / mappings;
        if (mappings > 1) {
            if (dirty) dirty_shared += PAGE_SIZE;
            else clean_shared += PAGE_SIZE;
        } else {
            if (dirty) dirty_private += PAGE_SIZE;
            else clean_private += PAGE_SIZE;
        }
    }
    mutex_unlock(&vm->lock);
    task_release_ref(task);
    if (start == UINT64_MAX) start = 0;
    length = snprintf(text, sizeof(text),
                      "%08lx-%08lx ---p 00000000 00:00 0 [rollup]\n"
                      "Rss:            %8lu kB\n"
                      "Pss:            %8lu kB\n"
                      "Shared_Clean:   %8lu kB\n"
                      "Shared_Dirty:   %8lu kB\n"
                      "Private_Clean:  %8lu kB\n"
                      "Private_Dirty:  %8lu kB\n",
                      start & ~(PAGE_SIZE - 1), (end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1),
                      (clean_private + dirty_private + clean_shared + dirty_shared) / 1024,
                      pss >> 22, clean_shared / 1024, dirty_shared / 1024,
                      clean_private / 1024, dirty_private / 1024);
    if (length <= 0 || offset >= (uint64_t)length) return 0;
    if (size > (uint64_t)length - offset) size = (uint64_t)length - offset;
    memcpy(buffer, text + offset, size);
    return size;
}

static const proc_file_t proc_process_files[] = {
    { "maps", proc_self_maps_read, &proc_self_maps },
    { "status", proc_self_status_read, &proc_self_status },
    { "cmdline", proc_self_cmdline_read, &proc_self_cmdline },
    { "environ", proc_self_environ_read, &proc_self_environ },
    { "stat", proc_self_stat_read, &proc_self_stat },
    { "statm", proc_self_statm_read, &proc_self_statm },
    { "comm", proc_self_comm_read, &proc_self_comm },
    { "limits", proc_self_limits_read, &proc_self_limits },
    { "io", proc_self_io_read, &proc_self_io },
    { "smaps_rollup", proc_smaps_rollup_read, &proc_self_smaps_rollup },
};

static vfs_node_t *procfs_get_file(const proc_file_t *file,
                                   vfs_node_t *parent) {
    vfs_node_t *node;

    node = procfs_lazy_node(file->slot, file->name, VFS_FILE, parent,
                            file->read, NULL, NULL);
    if (node && file->read == proc_kmsg_read) node->mask = 0400;
    if (node && file->read == proc_sysrq_trigger_read) {
        node->write = proc_sysrq_trigger_write;
        node->mask = 0644;
    }
    if (node && file->read == proc_memdetail_read) {
        node->write = proc_memdetail_write;
        node->mask = 0644;
    }
    return node;
}

static dirent_t *procfs_readdir(vfs_node_t *node, uint64_t index) {
    task_t *t;
    uint64_t count;
    uint64_t pid_index;

    (void)node;

    if (index == 0) {
        strcpy(proc_dirent.name, "self");
        proc_dirent.inode = 1;
        proc_dirent.type = VFS_DIRECTORY;
        return &proc_dirent;
    }
    if (index == 1) {
        strcpy(proc_dirent.name, "sys");
        proc_dirent.inode = 2;
        proc_dirent.type = VFS_DIRECTORY;
        return &proc_dirent;
    }
    if (index < 2 + sizeof(proc_root_files) / sizeof(proc_root_files[0])) {
        strcpy(proc_dirent.name, proc_root_files[index - 2].name);
        proc_dirent.inode = index + 1;
        proc_dirent.type = VFS_FILE;
        return &proc_dirent;
    }
    
    pid_index = index - (uint64_t)(2 + sizeof(proc_root_files) / sizeof(proc_root_files[0]));
    count = 0;
    lock_scheduler();
    t = all_tasks_head;
    while (t) {
        if ((t->id != 0 || t->is_user) &&
            !(t->state == TASK_DEAD && t->waited)) {
            if (count == pid_index) {
                snprintf(proc_dirent.name, sizeof(proc_dirent.name), "%d", t->pid);
                proc_dirent.inode = (uint64_t)t->pid;
                proc_dirent.type = VFS_DIRECTORY;
                unlock_scheduler();
                return &proc_dirent;
            }
            count++;
        }
        t = t->all_next;
    }
    unlock_scheduler();
    
    return NULL;
}

static int procfs_pid_visible(pid_t pid) {
    task_t *task;
    int visible;

    visible = 0;
    lock_scheduler();
    task = all_tasks_head;
    while (task) {
        if (task->pid == pid) {
            visible = !(task->state == TASK_DEAD && task->waited);
            break;
        }
        task = task->all_next;
    }
    unlock_scheduler();
    return visible;
}

static dirent_t *proc_pid_readdir(vfs_node_t *node, uint64_t index) {
    static dirent_t pid_dirent;
    
    (void)node;
    
    if (index < sizeof(proc_process_files) / sizeof(proc_process_files[0])) {
        strcpy(pid_dirent.name, proc_process_files[index].name);
        pid_dirent.inode = node->inode * 100 + index;
        pid_dirent.type = VFS_FILE;
        return &pid_dirent;
    }
    
    if (index == sizeof(proc_process_files) / sizeof(proc_process_files[0])) {
        strcpy(pid_dirent.name, "task");
        pid_dirent.inode = node->inode * 100 + 50;
        pid_dirent.type = VFS_DIRECTORY;
        return &pid_dirent;
    }
    
    return NULL;
}

static vfs_node_t *proc_pid_finddir(vfs_node_t *node, const char *name) {
    uint64_t pid_val;
    vfs_node_t *tdir;
    
    if (strcmp(name, "task") != 0)
        return proc_task_thread_finddir(node, name);
    pid_val = node->inode;

    tdir = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
    if (!tdir) return NULL;
    memset(tdir, 0, sizeof(vfs_node_t));
    tdir->flags = VFS_DIRECTORY | VFS_DYNAMIC;
    vfs_node_set_name(tdir, "task");
    tdir->inode = pid_val;
    tdir->readdir = proc_task_readdir;
    tdir->finddir = proc_task_finddir;
    tdir->parent = &procfs_root;
    tdir->mask = 0555;
    return tdir;
}

static dirent_t *proc_task_readdir(vfs_node_t *node, uint64_t index) {
    static dirent_t task_dirent;
    if (index == 0) {
        snprintf(task_dirent.name, sizeof(task_dirent.name), "%d", (int)node->inode);
        task_dirent.inode = node->inode;
        task_dirent.type = VFS_DIRECTORY;
        return &task_dirent;
    }
    return NULL;
}

static vfs_node_t *proc_task_finddir(vfs_node_t *node, const char *name) {
    int pid;
    const char *p;
    vfs_node_t *tdir;

    pid = 0;
    p = name;
    while (*p >= '0' && *p <= '9') {
        pid = pid * 10 + (*p - '0');
        p++;
    }
    if (*p != '\0' || pid <= 0)
        return NULL;
    if ((uint64_t)pid != node->inode)
        return NULL;

    tdir = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
    if (!tdir) return NULL;
    memset(tdir, 0, sizeof(vfs_node_t));
    tdir->flags = VFS_DIRECTORY | VFS_DYNAMIC;
    snprintf(tdir->name, sizeof(tdir->name), "%d", pid);
    tdir->inode = (uint64_t)pid;
    tdir->readdir = proc_task_thread_readdir;
    tdir->finddir = proc_task_thread_finddir;
    tdir->parent = &procfs_root;
    tdir->mask = 0555;
    return tdir;
}

static dirent_t *proc_task_thread_readdir(vfs_node_t *node, uint64_t index) {
    static dirent_t task_thread_dirent;

    (void)node;

    if (index < sizeof(proc_process_files) / sizeof(proc_process_files[0])) {
        strcpy(task_thread_dirent.name, proc_process_files[index].name);
        task_thread_dirent.inode = node->inode * 100 + index;
        task_thread_dirent.type = VFS_FILE;
        return &task_thread_dirent;
    }

    return NULL;
}

static vfs_node_t *proc_task_thread_finddir(vfs_node_t *node, const char *name) {
    uint64_t pid_val;
    int file_idx;
    vfs_node_t *fnode;

    pid_val = node->inode;

    for (file_idx = 0; file_idx < (int)(sizeof(proc_process_files) / sizeof(proc_process_files[0])); file_idx++) {
        if (strcmp(name, proc_process_files[file_idx].name) == 0) {
            fnode = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
            if (!fnode) return NULL;
            memset(fnode, 0, sizeof(vfs_node_t));
            fnode->flags = VFS_FILE | VFS_DYNAMIC;
            vfs_node_set_name(fnode, name);
            fnode->inode = pid_val * 100 + (uint64_t)file_idx;
            fnode->read = proc_process_files[file_idx].read;
            fnode->parent = &procfs_root;
            fnode->mask = 0444;
            return fnode;
        }
    }

    return NULL;
}

static vfs_node_t *procfs_setup_pid_dir(pid_t pid) {
    vfs_node_t *dir;
    uint64_t raw_inode;

    raw_inode = (uint64_t)(int64_t)pid;
    dir = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
    if (!dir) return NULL;
    memset(dir, 0, sizeof(vfs_node_t));
    dir->flags = VFS_DIRECTORY | VFS_DYNAMIC;
    snprintf(dir->name, sizeof(dir->name), "%d", pid);
    dir->inode = raw_inode;
    dir->readdir = proc_pid_readdir;
    dir->finddir = proc_pid_finddir;
    dir->parent = &procfs_root;
    dir->mask = 0555;
    return dir;
}

static vfs_node_t *procfs_finddir(vfs_node_t *node, const char *name) {
    size_t index;
    int pid;
    int neg;
    const char *p;

    (void)node;
    
    if (strcmp(name, "self") == 0) return procfs_get_self();
    if (strcmp(name, "sys") == 0) return procfs_get_sys();
    for (index = 0; index < sizeof(proc_root_files) / sizeof(proc_root_files[0]); index++) {
        if (strcmp(name, proc_root_files[index].name) == 0)
            return procfs_get_file(&proc_root_files[index], &procfs_root);
    }
    pid = 0;
    neg = 0;
    p = name;

    if (*p == '-') {
        neg = 1;
        p++;
    }
    while (*p >= '0' && *p <= '9') {
        pid = pid * 10 + (*p - '0');
        p++;
    }
    if (neg) pid = -pid;
    if (*p == '\0' && pid != 0) {
        if (procfs_pid_visible((pid_t)pid)) {
            return procfs_setup_pid_dir((pid_t)pid);
        }
    }
    
    return NULL;
}

static dirent_t *proc_self_readdir(vfs_node_t *node, uint64_t index) {
    static const char *entries[] = { "exe", "cwd", "fd" };

    (void)node;
    
    if (index < 3 + sizeof(proc_process_files) / sizeof(proc_process_files[0])) {
        strcpy(proc_self_dirent.name, index < 3 ? entries[index] :
               proc_process_files[index - 3].name);
        proc_self_dirent.inode = index + 100;
        proc_self_dirent.type = (index < 3) ? VFS_SYMLINK : VFS_FILE;
        return &proc_self_dirent;
    }
    
    return NULL;
}

static vfs_node_t *proc_self_finddir(vfs_node_t *node, const char *name) {
    size_t index;

    (void)node;
    
    if (strcmp(name, "exe") == 0) return procfs_get_self_exe();
    if (strcmp(name, "cwd") == 0) return procfs_get_self_cwd();
    if (strcmp(name, "fd") == 0) return procfs_get_self_fd();
    for (index = 0; index < sizeof(proc_process_files) / sizeof(proc_process_files[0]); index++) {
        if (strcmp(name, proc_process_files[index].name) == 0)
            return procfs_get_file(&proc_process_files[index], procfs_get_self());
    }

    return NULL;
}

static vfs_node_t *procfs_get_self(void) {
    return procfs_lazy_node(&proc_self, "self", VFS_DIRECTORY, &procfs_root, NULL, proc_self_readdir, proc_self_finddir);
}

static vfs_node_t *procfs_get_self_exe(void) {
    return procfs_lazy_node(&proc_self_exe, "exe", VFS_SYMLINK, procfs_get_self(), NULL, NULL, NULL);
}

static vfs_node_t *procfs_get_self_cwd(void) {
    return procfs_lazy_node(&proc_self_cwd, "cwd", VFS_SYMLINK, procfs_get_self(), NULL, NULL, NULL);
}

static vfs_node_t *procfs_get_self_fd(void) {
    return procfs_lazy_node(&proc_self_fd, "fd", VFS_DIRECTORY, procfs_get_self(), NULL, NULL, NULL);
}

static vfs_node_t *procfs_mount(const char *device, const char *mountpoint) {
    (void)device; (void)mountpoint;
    return &procfs_root;
}

static int procfs_unmount(vfs_node_t *node) {
    (void)node;
    return 0;
}

static vfs_fs_type_t procfs_type;

void KERNEL_INIT procfs_init(void) {
    procfs_type.name = "procfs";
    procfs_type.mount = procfs_mount;
    procfs_type.unmount = procfs_unmount;
    procfs_type.next = NULL;

    memset(&procfs_root, 0, sizeof(vfs_node_t));
    procfs_root.flags = VFS_DIRECTORY;
    vfs_node_set_name(&procfs_root, "proc");
    procfs_root.mask = 0555;
    procfs_root.readdir = procfs_readdir;
    procfs_root.finddir = procfs_finddir;
    procfs_root.ref_count = 1;

    vfs_register_fs(&procfs_type);
}
