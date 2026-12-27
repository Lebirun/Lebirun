#include "syscall_defs.h"
#include <lebirun/debug.h>
#include <lebirun/common.h>
#include <lebirun/creds.h>
#include <lebirun/pit.h>
#include <stdarg.h>

#define P_ALL  0
#define P_PID  1
#define P_PGID 2
#define P_PIDFD 3

static int pidfd_wait_pid(int fd, int *nonblocking);

static void syscall_error(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("%s", buf);
    if (current_task && current_task->console_id >= 0 && console_is_initialized()) {
        console_write_to(current_task->console_id, buf, (size_t)n);
    }
}

static int sys_getpid(int unused, const char *unused2, int unused3) {
    (void)unused;
    (void)unused2;
    (void)unused3;
    return (int)getpid();
}

static int sys_yield(int unused, const char *unused2, int unused3) {
    (void)unused; (void)unused2; (void)unused3;
    task_yield_cpu();
    return 0;
}

static int sys_sleep(int ms, const char *unused, int unused2) {
    extern int task_has_pending_signals(void);
    (void)unused; (void)unused2;
    if (ms <= 0) return -EINVAL;
    sleep_ms((uint64_t)ms);
    if (task_has_pending_signals()) return -EINTR;
    return 0;
}

static int wait_status_from_exit_code(uint64_t exit_code) {
    int core;

    if (exit_code & TASK_WAIT_CONTINUED) return 0xFFFF;
    if (exit_code & TASK_WAIT_STOPPED)
        return ((int)(exit_code & 0xFF) << 8) | 0x7F;
    core = (exit_code & TASK_WAIT_CORE) ? 0x80 : 0;
    if (exit_code & TASK_EXIT_SIGNAL)
        return (int)(exit_code & 0x7F) | core;
    return (int)((exit_code & 0xFF) << 8);
}

static int copy_wait_usage(uint64_t usage_ptr, const task_wait_result_t *event) {
    struct rusage usage;
    uint64_t frequency;

    if (!usage_ptr) return 0;
    memset(&usage, 0, sizeof(usage));
    frequency = pit_freq ? pit_freq : 1000;
    usage.ru_utime.tv_sec = event->utime / frequency;
    usage.ru_utime.tv_usec = event->utime % frequency * 1000000 / frequency;
    usage.ru_stime.tv_sec = event->stime / frequency;
    usage.ru_stime.tv_usec = event->stime % frequency * 1000000 / frequency;
    usage.ru_maxrss = event->maxrss;
    usage.ru_minflt = event->minflt;
    usage.ru_majflt = event->majflt;
    usage.ru_nvcsw = event->nvcsw;
    usage.ru_nivcsw = event->nivcsw;
    return copy_to_user_nofault((void *)(uintptr_t)usage_ptr, &usage, sizeof(usage)) < 0 ?
           -EFAULT : 0;
}

struct wait_output {
    void *info;
    uint64_t usage;
};

static int prepare_wait_output(const struct wait_output *output, size_t size) {
    if (output->info) {
        if (!user_access_ok(output->info, size, UACCESS_WRITE)) return -EFAULT;
        user_access_end();
    }
    if (output->usage) {
        if (!user_access_ok((void *)(uintptr_t)output->usage, sizeof(struct rusage),
                            UACCESS_WRITE)) return -EFAULT;
        user_access_end();
    }
    return 0;
}

static int report_wait4(pid_t pid, const task_wait_result_t *event, void *context) {
    struct wait_output *output;
    int status;

    (void)pid;
    output = context;
    status = wait_status_from_exit_code(event->status);
    if (output->info && copy_to_user_nofault(output->info, &status, sizeof(status)) < 0)
        return -EFAULT;
    return copy_wait_usage(output->usage, event);
}

static int sys_wait4(int pid, const char *status_ptr, int options,
                     uint64_t usage_ptr) {
    struct wait_output output;
    pid_t pgid;

    if (!current_task) return -ESRCH;
    if (options & ~(TASK_WNOHANG | TASK_WSTOPPED | TASK_WCONTINUED |
                    TASK_WALL | TASK_WCLONE | TASK_WNOTHREAD))
        return -EINVAL;
    pgid = 0;
    if (pid == 0) pgid = current_task->pgid ? current_task->pgid : current_task->pid;
    if (pid < -1) {
        if (pid == INT32_MIN) return -ESRCH;
        pgid = -pid;
    }
    output.info = (void *)status_ptr;
    output.usage = usage_ptr;
    if (prepare_wait_output(&output, sizeof(int)) < 0) return -EFAULT;
    return task_wait_child(pid, pgid, options | TASK_WEXITED | TASK_WTRACE,
                           report_wait4, &output);
}

static int sys_waitpid(int pid, const char *status_ptr, int options) {
    return sys_wait4(pid, status_ptr, options, 0);
}

struct siginfo_k {
    int si_signo;
    int si_errno;
    int si_code;
    int _pad0;
    int si_pid;
    int si_uid;
    int si_status;
    int _pad[25];
};

static int report_waitid(pid_t pid, const task_wait_result_t *event, void *context) {
    struct wait_output *output;
    struct siginfo_k info;
    uint64_t exit_code;

    output = context;
    if (copy_wait_usage(output->usage, event) < 0) return -EFAULT;
    if (!output->info) return 0;
    memset(&info, 0, sizeof(info));
    info.si_signo = 17;
    info.si_pid = pid;
    info.si_uid = (int)event->uid;
    exit_code = event->status;
    if (exit_code & TASK_WAIT_CONTINUED) {
        info.si_code = 6;
        info.si_status = 18;
    } else if (exit_code & TASK_WAIT_STOPPED) {
        info.si_code = (exit_code & TASK_WAIT_TRAPPED) ? 4 : 5;
        info.si_status = (int)(exit_code & 0xFF);
    } else if (exit_code & TASK_EXIT_SIGNAL) {
        info.si_code = (exit_code & TASK_WAIT_CORE) ? 3 : 2;
        info.si_status = (int)(exit_code & 0x7F);
    } else {
        info.si_code = 1;
        info.si_status = (int)(exit_code & 0xFF);
    }
    return copy_to_user_nofault(output->info, &info, sizeof(info)) < 0 ?
           -EFAULT : 0;
}

static int sys_waitid(int idtype, const char *id_ptr, uint64_t infop,
                      int options, uint64_t usage_ptr) {
    int id;
    int pid;
    pid_t pgid;
    int r;
    int nonblocking;
    struct wait_output output;
    struct siginfo_k local_info;

    id = (int)(uintptr_t)id_ptr;
    if (!current_task) return -ESRCH;
    if (!(options & (TASK_WEXITED | TASK_WSTOPPED | TASK_WCONTINUED)) ||
        (options & ~(TASK_WEXITED | TASK_WSTOPPED | TASK_WCONTINUED |
                     TASK_WNOHANG | TASK_WNOWAIT | TASK_WALL | TASK_WCLONE |
                     TASK_WNOTHREAD))) return -EINVAL;
    pgid = 0;
    nonblocking = 0;
    if (idtype == P_PID) {
        if (id <= 0) return -EINVAL;
        pid = id;
    } else if (idtype == P_ALL) {
        pid = -1;
    } else if (idtype == P_PGID) {
        if (id < 0) return -EINVAL;
        pid = -1;
        pgid = id ? id : (current_task->pgid ? current_task->pgid : current_task->pid);
    } else if (idtype == P_PIDFD) {
        pid = pidfd_wait_pid(id, &nonblocking);
        if (pid < 0) return pid;
        if (options & TASK_WNOHANG) nonblocking = 0;
    } else {
        return -EINVAL;
    }
    output.info = (void *)(uintptr_t)infop;
    output.usage = usage_ptr;
    if (prepare_wait_output(&output, sizeof(local_info)) < 0) return -EFAULT;
    r = task_wait_child(pid, pgid, options | (nonblocking ? TASK_WNOHANG : 0),
                        report_waitid, &output);
    if (r < 0) return r;
    if (r) return 0;
    if (nonblocking) return -EAGAIN;
    memset(&local_info, 0, sizeof(local_info));
    return output.info && copy_to_user(output.info, &local_info, sizeof(local_info)) < 0 ?
           -EFAULT : 0;
}

static int sys_kill(int pid, const char *sig_arg, int unused) {
    (void)unused;
    return sys_kill_impl(pid, sig_arg, 0);
}

static int sys_fork(int unused, const char *unused2, int unused3) {
    registers_t *regs;
    int result;

    (void)unused; (void)unused2; (void)unused3;
    regs = current_task->syscall_frame;
    if (!regs) {
        printf("sys_fork: no registers pointer\n");
        return -EAGAIN;
    }
    result = (int)task_fork(regs, 0, 0, current_task->tls_base, NULL, NULL, 17);
    return result;
}

static int sys_exec(uint64_t bin_ptr, const char *size_ptr, int unused) {
    registers_t *regs;
    uint64_t bin_addr;
    uint64_t bin_size;
    int result;

    (void)unused;
    bin_addr = (uint64_t)bin_ptr;
    bin_size = (uint64_t)(uintptr_t)size_ptr;

    if (bin_addr >= KERNEL_VMA || bin_addr < 0x1000) {
        syscall_error("sys_exec: invalid binary pointer 0x%016lX\n", bin_addr);
        return -EFAULT;
    }
    if (bin_size == 0) {
        syscall_error("sys_exec: invalid size %u\n", bin_size);
        return -EINVAL;
    }
    if (bin_addr + bin_size < bin_addr || bin_addr + bin_size >= KERNEL_VMA) {
        syscall_error("sys_exec: binary range overflows into kernel space\n");
        return -EFAULT;
    }

    regs = current_task->syscall_frame;
    if (!regs) {
        syscall_error("sys_exec: no registers pointer\n");
        return -EAGAIN;
    }

    result = task_exec((const uint8_t *)bin_addr, bin_size, regs);
    
    if (result == 0) {
        syscall_set_exec_completed();
        if (current_task) {
            current_task->exec_completed = 1;
        }
    }
    
    return result;
}

static int sys_vfork(int unused1, const char *unused2, int unused3) {
    registers_t *regs;

    (void)unused1; (void)unused2; (void)unused3;
    regs = current_task ? current_task->syscall_frame : NULL;
    if (!regs) return -EAGAIN;
    return (int)task_fork(regs, 2 | TASK_FORK_VFORK, 0,
                           current_task->tls_base, NULL, NULL, 17);
}

static int sys_clone(int flags, const char *child_stack, int *parent_tid,
                     uint64_t tls_base, int *child_tid, int unused) {
    registers_t *regs;
    int share_address_space;

    (void)unused;
    regs = current_task ? current_task->syscall_frame : NULL;
    if (!regs) return -EAGAIN;
    if ((flags & 0x00000800) && !(flags & 0x00000100)) return -EINVAL;
    if ((flags & 0x00010000) && !(flags & 0x00000800)) return -EINVAL;
    if (!(flags & 0x00080000)) tls_base = current_task->tls_base;
    if (!(flags & 0x00100000)) parent_tid = NULL;
    if (!(flags & (0x00200000 | 0x01000000))) child_tid = NULL;
    if ((flags & 255) > 64 || ((flags & 0x00010000) && (flags & 255)))
        return -EINVAL;
    share_address_space = !(flags & 0x00000100) ? 0 :
                          (flags & 0x00000800) ? 1 : 2;
    if (share_address_space && !child_stack && !(flags & 0x00004000)) return -EFAULT;
    if (child_stack && ((uint64_t)(uintptr_t)child_stack < 0x1000 ||
         (uint64_t)(uintptr_t)child_stack >= KERNEL_VMA)) return -EFAULT;
    return (int)task_fork(regs, share_address_space |
                          ((flags & 0x00000400) ? TASK_FORK_SHARE_FILES : 0) |
                          ((flags & 0x00010000) ? TASK_FORK_THREAD : 0) |
                          ((flags & 0x00004000) ? TASK_FORK_VFORK : 0) |
                          ((flags & 0x01000000) ? TASK_FORK_CHILD_SETTID : 0) |
                          ((flags & 0x00200000) ? TASK_FORK_CHILD_CLEARTID : 0),
                          (uint64_t)(uintptr_t)child_stack, tls_base,
                          parent_tid, child_tid, flags & 255);
}

struct clone_args {
    uint64_t flags;
    uint64_t pidfd;
    uint64_t child_tid;
    uint64_t parent_tid;
    uint64_t exit_signal;
    uint64_t stack;
    uint64_t stack_size;
    uint64_t tls;
    uint64_t set_tid;
    uint64_t set_tid_size;
    uint64_t cgroup;
};

#define CLONE3_ALLOW_FLAGS (0x00000100u | 0x00000200u | 0x00000400u | \
    0x00000800u | 0x00010000u | 0x00040000u | 0x00080000u | \
    0x00004000u | 0x00100000u | 0x00200000u | 0x01000000u)

static int sys_clone3(uint64_t uargs_addr, uint64_t usize, uint64_t unused2,
                      uint64_t unused3, uint64_t unused4, uint64_t unused5) {
    struct clone_args args;
    registers_t *regs;
    uint64_t stack_top;
    int share_address_space;

    (void)unused2; (void)unused3; (void)unused4; (void)unused5;
    if (usize < offsetof(struct clone_args, set_tid)) return -EINVAL;
    if (usize > sizeof(args)) return -E2BIG;
    memset(&args, 0, sizeof(args));
    if (copy_from_user(&args, (const void *)(uintptr_t)uargs_addr,
                       (size_t)usize) < 0) return -EFAULT;
    if (args.flags & ~((uint64_t)CLONE3_ALLOW_FLAGS)) return -EINVAL;
    if (args.exit_signal > 64 || ((args.flags & 0x00010000u) && args.exit_signal))
        return -EINVAL;
    if ((args.flags & 0x00000800u) && !(args.flags & 0x00000100u)) return -EINVAL;
    if ((args.flags & 0x00010000u) && !(args.flags & 0x00000800u)) return -EINVAL;
    if (args.pidfd || args.set_tid || args.set_tid_size || args.cgroup)
        return -EINVAL;
    regs = current_task ? current_task->syscall_frame : NULL;
    if (!regs) return -EAGAIN;
    share_address_space = !(args.flags & 0x00000100u) ? 0 :
                          (args.flags & 0x00000800u) ? 1 : 2;
    stack_top = 0;
    if ((!args.stack != !args.stack_size) ||
        (share_address_space && !args.stack && !(args.flags & 0x00004000u)))
        return -EINVAL;
    if (args.stack) {
        if (args.stack < 0x1000 || args.stack >= KERNEL_VMA) return -EFAULT;
        if (args.stack_size >= KERNEL_VMA ||
            args.stack + args.stack_size < args.stack ||
            args.stack + args.stack_size >= KERNEL_VMA) return -EFAULT;
        stack_top = args.stack + args.stack_size;
    }
    if ((args.flags & 0x00100000u) &&
        (args.parent_tid < 0x1000 || args.parent_tid >= KERNEL_VMA))
        return -EFAULT;
    if ((args.flags & (0x00200000u | 0x01000000u)) &&
        (args.child_tid < 0x1000 || args.child_tid >= KERNEL_VMA))
        return -EFAULT;
    return (int)task_fork(regs, share_address_space |
                          ((args.flags & 0x00000400u) ? TASK_FORK_SHARE_FILES : 0) |
                          ((args.flags & 0x00010000u) ? TASK_FORK_THREAD : 0) |
                          ((args.flags & 0x00004000u) ? TASK_FORK_VFORK : 0) |
                          ((args.flags & 0x01000000u) ? TASK_FORK_CHILD_SETTID : 0) |
                          ((args.flags & 0x00200000u) ? TASK_FORK_CHILD_CLEARTID : 0),
                          stack_top,
                          (args.flags & 0x00080000u) ? args.tls : current_task->tls_base,
                          (args.flags & 0x00100000u) ?
                              (int *)(uintptr_t)args.parent_tid : NULL,
                          (args.flags & (0x00200000u | 0x01000000u)) ?
                              (int *)(uintptr_t)args.child_tid : NULL, (int)args.exit_signal);
}

#define PIDFD_NONBLOCK 0x800

typedef struct pidfd_entry {
    struct pidfd_entry *next;
    task_t *target;
    pid_t pid;
    int refs;
    int flags;
} pidfd_entry_t;

static mutex_t pidfd_lock;

int pidfd_transfer_exec(task_t *task, task_t *leader) {
    pidfd_entry_t *entry;
    int result;

    mutex_lock(&pidfd_lock);
    lock_scheduler();
    result = task_exec_promote_locked(task, leader);
    if (!result) {
        task->pidfd_head = leader->pidfd_head;
        leader->pidfd_head = NULL;
        for (entry = task->pidfd_head; entry; entry = entry->next) {
            entry->target = task;
            task->refs++;
            leader->refs--;
        }
    }
    unlock_scheduler();
    mutex_unlock(&pidfd_lock);
    return result;
}

static int sys_pidfd_open(int pid, unsigned int flags) {
    task_t *target;
    pidfd_entry_t *entry;
    task_fd_t *descriptor;
    int locked;
    int fd;

    if (flags & ~PIDFD_NONBLOCK) return -EINVAL;
    if (!current_task) return -ESRCH;
    if (pid <= 0) return -EINVAL;
    entry = kmalloc(sizeof(*entry));
    if (!entry) return -ENOMEM;
    target = task_find_retain((pid_t)pid);
    if (!target) {
        kfree(entry);
        return -ESRCH;
    }
    locked = task_fd_lock(current_task);
    fd = task_fd_reserve(current_task);
    if (fd < 0) {
        task_fd_unlock(locked);
        task_release_ref(target);
        kfree(entry);
        return -EMFILE;
    }
    mutex_lock(&pidfd_lock);
    lock_scheduler();
    if (target->pid != pid) {
        target->refs--;
        target = task_find((pid_t)pid);
        if (target) target->refs++;
    }
    if (!target || target->thread || (task_process_exited(target) && target->waited)) {
        unlock_scheduler();
        mutex_unlock(&pidfd_lock);
        task_fd_free(current_task, fd);
        task_fd_unlock(locked);
        if (target) task_release_ref(target);
        kfree(entry);
        return -ESRCH;
    }
    entry->target = task_process_exited(target) ? NULL : target;
    entry->next = NULL;
    entry->pid = (pid_t)pid;
    entry->refs = 1;
    entry->flags = flags;
    if (entry->target) {
        entry->next = target->pidfd_head;
        __atomic_store_n(&target->pidfd_head, entry, __ATOMIC_RELEASE);
    }
    unlock_scheduler();
    if (!entry->target) task_release_ref(target);
    mutex_unlock(&pidfd_lock);
    descriptor = &current_task->fds[fd];
    descriptor->private_data = entry;
    descriptor->type = FD_TYPE_PIDFD;
    descriptor->flags = VFS_O_CLOEXEC;
    __atomic_store_n(&descriptor->in_use, 1, __ATOMIC_RELEASE);
    task_fd_unlock(locked);
    return fd;
}

static int pidfd_wait_pid(int fd, int *nonblocking) {
    task_fd_t *descriptor;
    pidfd_entry_t *entry;
    int locked;
    int pid;

    locked = task_fd_lock(current_task);
    descriptor = task_fd_get(current_task, fd);
    pid = -EBADF;
    if (descriptor && descriptor->type == FD_TYPE_PIDFD) {
        entry = descriptor->private_data;
        pid = entry->pid;
        *nonblocking = (__atomic_load_n(&entry->flags, __ATOMIC_RELAXED) &
                        PIDFD_NONBLOCK) != 0;
    }
    task_fd_unlock(locked);
    return pid;
}

pid_t pidfd_lookup(int fd) {
    task_fd_t *descriptor;
    pidfd_entry_t *entry;
    int locked;
    pid_t pid;

    pid = -EBADF;
    locked = task_fd_lock(current_task);
    descriptor = task_fd_get(current_task, fd);
    if (descriptor && descriptor->type == FD_TYPE_PIDFD) {
        entry = descriptor->private_data;
        mutex_lock(&pidfd_lock);
        pid = entry->target ? entry->pid : -ESRCH;
        mutex_unlock(&pidfd_lock);
    }
    task_fd_unlock(locked);
    return pid;
}

void pidfd_retain(const task_fd_t *descriptor) {
    pidfd_entry_t *entry;

    entry = descriptor->private_data;
    __atomic_add_fetch(&entry->refs, 1, __ATOMIC_RELAXED);
}

void pidfd_release(const task_fd_t *descriptor) {
    pidfd_entry_t *entry;
    pidfd_entry_t **link;
    task_t *target;

    entry = descriptor->private_data;
    if (__atomic_sub_fetch(&entry->refs, 1, __ATOMIC_ACQ_REL)) return;
    mutex_lock(&pidfd_lock);
    target = entry->target;
    if (target) {
        link = &target->pidfd_head;
        while (*link != entry) link = &(*link)->next;
        __atomic_store_n(link, entry->next, __ATOMIC_RELEASE);
        task_release_ref(target);
    }
    mutex_unlock(&pidfd_lock);
    descriptor_ready_notify_key((uint64_t)(uintptr_t)entry);
    kfree(entry);
}

int pidfd_status(const task_fd_t *descriptor, int *flags) {
    pidfd_entry_t *entry;

    entry = descriptor->private_data;
    if (flags) __atomic_store_n(&entry->flags, *flags & PIDFD_NONBLOCK,
                                __ATOMIC_RELAXED);
    return __atomic_load_n(&entry->flags, __ATOMIC_RELAXED);
}

int pidfd_poll_events(const task_fd_t *descriptor) {
    pidfd_entry_t *entry;
    int events;

    entry = descriptor->private_data;
    mutex_lock(&pidfd_lock);
    events = !entry->target || task_process_exited(entry->target) ? 0x001 : 0;
    mutex_unlock(&pidfd_lock);
    return events;
}

void pidfd_notify_exit(task_t *task) {
    pidfd_entry_t *entry;

    if (!__atomic_load_n(&task->pidfd_head, __ATOMIC_ACQUIRE)) return;
    mutex_lock(&pidfd_lock);
    while ((entry = task->pidfd_head)) {
        __atomic_store_n(&task->pidfd_head, entry->next, __ATOMIC_RELEASE);
        entry->next = NULL;
        entry->target = NULL;
        task_release_ref(task);
        descriptor_ready_notify_key((uint64_t)(uintptr_t)entry);
    }
    mutex_unlock(&pidfd_lock);
}

static int sys_pidfd_send_signal(int pidfd, int sig, const void *info,
                                 unsigned int flags) {
    pid_t pid;

    if (flags != 0) return -EINVAL;
    if (info) return -EINVAL;
    if (sig < 0 || sig >= 65) return -EINVAL;
    pid = pidfd_lookup(pidfd);
    if (pid == -ESRCH) return -ESRCH;
    if (pid < 0) return -EBADF;
    return sys_kill_impl((int)pid, (const char *)(uintptr_t)(uint64_t)sig, 0);
}

struct proc_vm_iovec {
    void *base;
    size_t len;
};

static uint64_t proc_vm_pd(task_t *task) {
    uint64_t pd;

    if (!task) return 0;
    pd = task->cr3 ? task->cr3 : task->pml4_phys;
    return pd;
}

static int proc_vm_copy(pid_t pid, uint64_t target_pd, uint64_t addr,
                        void *buf, size_t len, int to_remote) {
    task_t *target;
    int result;

    lock_scheduler();
    target = task_find(pid);
    if (target == current_task) {
        unlock_scheduler();
        if (to_remote)
            return copy_to_user((void *)(uintptr_t)addr, buf, len);
        return copy_from_user(buf, (const void *)(uintptr_t)addr, len);
    }
    result = -1;
    if (target && target->state != TASK_DEAD && !target->resources_released &&
        proc_vm_pd(target) == target_pd)
        result = vmm_access_user_in_pml4(target_pd, addr, buf, len, to_remote);
    unlock_scheduler();
    return result;
}

static int sys_process_vm(int pid, const struct proc_vm_iovec *local,
                          unsigned long liovcnt,
                          const struct proc_vm_iovec *remote,
                          unsigned long riovcnt, unsigned long flags,
                          int to_remote) {
    task_t *target;
    uint64_t target_pd;
    struct proc_vm_iovec liov;
    struct proc_vm_iovec riov;
    uint8_t chunk[1024];
    uint64_t local_addr;
    uint64_t remote_addr;
    size_t local_left;
    size_t remote_left;
    size_t step;
    unsigned long li;
    unsigned long ri;
    uint64_t total;

    if (flags != 0) return -EINVAL;
    if (!current_task) return -ESRCH;
    if (liovcnt > 1024 || riovcnt > 1024) return -EINVAL;
    if ((liovcnt == 0 || !local) && (riovcnt == 0 || !remote)) return 0;
    if (liovcnt != 0 && !local) return -EFAULT;
    if (riovcnt != 0 && !remote) return -EFAULT;
    lock_scheduler();
    target = task_find((pid_t)pid);
    if (!target || target->state == TASK_DEAD || !target->pml4_phys) {
        unlock_scheduler();
        return -ESRCH;
    }
    if (target != current_task && !creds_has_capability(current_task, 19) &&
        (current_task->uid != target->uid ||
         current_task->uid != target->euid ||
         current_task->uid != target->suid ||
         current_task->gid != target->gid ||
         current_task->gid != target->egid ||
         current_task->gid != target->sgid ||
         !creds_get_dumpable(target))) {
        unlock_scheduler();
        return -EPERM;
    }
    target_pd = proc_vm_pd(target);
    unlock_scheduler();
    total = 0;
    li = 0;
    ri = 0;
    local_left = 0;
    remote_left = 0;
    local_addr = 0;
    remote_addr = 0;
    for (;;) {
        while (local_left == 0 && li < liovcnt) {
            if (copy_from_user(&liov, &local[li], sizeof(liov)) < 0)
                return total > 0 ? (int)total : -EFAULT;
            li++;
            if (liov.len == 0) continue;
            local_addr = (uint64_t)(uintptr_t)liov.base;
            if (!syscall_user_range_mapped(local_addr,
                                           (uint64_t)liov.len, 1))
                return total > 0 ? (int)total : -EFAULT;
            local_left = liov.len;
        }
        while (remote_left == 0 && ri < riovcnt) {
            if (copy_from_user(&riov, &remote[ri], sizeof(riov)) < 0)
                return total > 0 ? (int)total : -EFAULT;
            ri++;
            if (riov.len == 0) continue;
            remote_addr = (uint64_t)(uintptr_t)riov.base;
            if (remote_addr < 0x1000 || remote_addr >= KERNEL_VMA ||
                riov.len > KERNEL_VMA - remote_addr)
                return total > 0 ? (int)total : -EFAULT;
            remote_left = riov.len;
        }
        if (local_left == 0 || remote_left == 0) break;
        step = local_left < remote_left ? local_left : remote_left;
        if (step > sizeof(chunk)) step = sizeof(chunk);
        if (!to_remote) {
            if (proc_vm_copy((pid_t)pid, target_pd, remote_addr, chunk, step,
                             0) < 0 ||
                copy_to_user((void *)(uintptr_t)local_addr, chunk, step) < 0)
                return total > 0 ? (int)total : -EFAULT;
        } else {
            if (copy_from_user(chunk, (const void *)(uintptr_t)local_addr,
                               step) < 0 ||
                proc_vm_copy((pid_t)pid, target_pd, remote_addr, chunk, step,
                             1) < 0)
                return total > 0 ? (int)total : -EFAULT;
        }
        local_addr += step;
        remote_addr += step;
        local_left -= step;
        remote_left -= step;
        total += step;
        if (total >= INT32_MAX) break;
    }
    return (int)total;
}

static int sys_process_vm_readv(int pid, const struct proc_vm_iovec *local,
                                unsigned long liovcnt,
                                const struct proc_vm_iovec *remote,
                                unsigned long riovcnt, unsigned long flags) {
    return sys_process_vm(pid, local, liovcnt, remote, riovcnt, flags, 0);
}

static int sys_process_vm_writev(int pid, const struct proc_vm_iovec *local,
                                 unsigned long liovcnt,
                                 const struct proc_vm_iovec *remote,
                                 unsigned long riovcnt,
                                 unsigned long flags) {
    return sys_process_vm(pid, local, liovcnt, remote, riovcnt, flags, 1);
}

void syscalls_process_init(void) {
    mutex_init(&pidfd_lock);
#if CONFIG_KERNEL_PTRACE
    syscall_table_set(SYSCALL_PTRACE, (void *)(task_ptrace));
#endif
    syscall_table_set(SYSCALL_GETPID, (void *)(sys_getpid));
    syscall_table_set(SYSCALL_YIELD, (void *)(sys_yield));
    syscall_table_set(SYSCALL_SLEEP, (void *)(sys_sleep));
    syscall_table_set(SYSCALL_WAITPID, (void *)(sys_waitpid));
    syscall_table_set(SYSCALL_WAIT4, (void *)(sys_wait4));
    syscall_table_set(SYSCALL_WAITID, (void *)(sys_waitid));
    syscall_table_set(SYSCALL_KILL, (void *)(sys_kill));
    syscall_table_set(SYSCALL_FORK, (void *)(sys_fork));
    syscall_table_set(SYSCALL_EXEC, (void *)(sys_exec));
    syscall_table_set(SYSCALL_VFORK, (void *)(sys_vfork));
    syscall_table_set(SYSCALL_CLONE, (void *)(sys_clone));
    syscall_table_set(SYSCALL_CLONE3, (void *)(sys_clone3));
    syscall_table_set(SYSCALL_PIDFD_OPEN, (void *)(sys_pidfd_open));
    syscall_table_set(SYSCALL_PIDFD_SEND_SIGNAL,
                      (void *)(sys_pidfd_send_signal));
    syscall_table_set(SYSCALL_PROCESS_VM_READV,
                      (void *)(sys_process_vm_readv));
    syscall_table_set(SYSCALL_PROCESS_VM_WRITEV,
                      (void *)(sys_process_vm_writev));
}
