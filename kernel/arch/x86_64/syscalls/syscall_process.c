#include "syscall_defs.h"
#include <lebirun/debug.h>
#include <lebirun/common.h>
#include <lebirun/creds.h>
#include <stdarg.h>

#define WNOHANG   1
#define WUNTRACED 2
#define WCONTINUED 8

#define P_ALL  0
#define P_PID  1
#define P_PGID 2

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
    schedule();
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
    exit_code &= ~TASK_WAIT_CORE;
    if (exit_code >= 128 && exit_code < 192) {
        return (int)(exit_code - 128) | core;
    }
    return (int)((exit_code & 0xFF) << 8);
}

static int wait_child(int pid, uint64_t *exit_out, int options) {
    extern int task_has_pending_signals(void);
    pid_t pgid_filter;
    task_t* t;
    task_t *dead;
    pid_t dead_pid;
    uint64_t exit_code;
    int r;
    int wait_state;

    if (!current_task) return -ESRCH;
    current_task->wait_options = (uint8_t)(options & (WUNTRACED | WCONTINUED));

    pgid_filter = 0;
    if (pid == 0) {
        pgid_filter = current_task->pgid ? current_task->pgid : current_task->pid;
        pid = -(int)pgid_filter;
    }

    if (pid > 0) {
        if (options & WNOHANG) {
            t = task_find((pid_t)pid);
            if (!t || t->ppid != current_task->pid || t->thread)
                return -ECHILD;
            if (t->state != TASK_DEAD && !task_stop_pending(t)) return 0;
        }

        exit_code = 0;
        r = task_wait_child_pid((pid_t)pid, current_task->pid, &exit_code);
        if (r == -EINTR) return -EINTR;
        if (r != 0) return -ECHILD;

        reap_dead_tasks();
        *exit_out = exit_code;
        return (int)pid;
    }

    if (pid < -1) {
        pgid_filter = (pid_t)(-pid);
    }

    if (pid != -1 && pid >= 0) {
        return -EINVAL;
    }

    if (!task_has_child_of(current_task->pid, pgid_filter)) {
        return -ECHILD;
    }

    for (;;) {
        dead = task_find_dead_child_of(current_task->pid, pgid_filter);
        if (dead) {
            dead_pid = dead->pid;
            exit_code = 0;
            r = task_join(dead, &exit_code);
            if (r != 0) return -ECHILD;

            if (!(exit_code & (TASK_WAIT_STOPPED | TASK_WAIT_CONTINUED)))
                dead->waited = 1;
            reap_dead_tasks();
            *exit_out = exit_code;
            return (int)dead_pid;
        }

        if (options & WNOHANG) {
            return 0;
        }

        wait_state = task_prepare_wait_any_child(current_task->pid, pgid_filter);
        if (wait_state < 0) {
            return -ECHILD;
        }
        if (wait_state > 0) {
            continue;
        }
        schedule();
        task_finish_wait_any_child();
        if (task_has_pending_signals()) {
            dead = task_find_dead_child_of(current_task->pid, pgid_filter);
            if (dead) {
                continue;
            }
            return -EINTR;
        }
    }
}

static int sys_waitpid(int pid, const char *status_ptr, int options) {
    uint64_t exit_code;
    int status;
    int r;

    exit_code = 0;
    r = wait_child(pid, &exit_code, options);
    if (r > 0 && status_ptr) {
        status = wait_status_from_exit_code(exit_code);
        if (copy_to_user((void *)(uintptr_t)status_ptr, &status,
                         sizeof(int)) < 0) return -EFAULT;
    }
    return r;
}

static int sys_wait4(int pid, const char *status_ptr, int options) {
    return sys_waitpid(pid, status_ptr, options);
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

static int sys_waitid(int idtype, const char *id_ptr, uint64_t infop,
                      int options) {
    int id;
    int pid;
    int r;
    uint64_t exit_code;
    struct siginfo_k local_info;

    id = (int)(uintptr_t)id_ptr;
    if (!(options & (2 | 4 | 8))) return -EINVAL;
    if (idtype == P_PID) {
        if (id <= 0) return -EINVAL;
        pid = id;
    } else if (idtype == P_ALL) {
        pid = -1;
    } else if (idtype == P_PGID) {
        if (id < 0) return -EINVAL;
        pid = id ? -id : 0;
    } else {
        return -EINVAL;
    }
    exit_code = 0;
    r = wait_child(pid, &exit_code, options & (WNOHANG | WUNTRACED | WCONTINUED));
    if (r < 0) return r;
    memset(&local_info, 0, sizeof(local_info));
    if (r > 0) {
        local_info.si_signo = 17;
        local_info.si_pid = r;
        if (exit_code & TASK_WAIT_CONTINUED) {
            local_info.si_code = 6;
            local_info.si_status = 18;
        } else if (exit_code & TASK_WAIT_STOPPED) {
            local_info.si_code = 5;
            local_info.si_status = (int)(exit_code & 0xFF);
        } else if ((exit_code & ~TASK_WAIT_CORE) >= 128 &&
                   (exit_code & ~TASK_WAIT_CORE) < 192) {
            local_info.si_code = (exit_code & TASK_WAIT_CORE) ? 3 : 2;
            local_info.si_status =
                (int)((exit_code & ~TASK_WAIT_CORE) - 128);
        } else {
            local_info.si_code = 1;
            local_info.si_status = (int)(exit_code & 0xFF);
        }
    }
    if (infop && copy_to_user((void *)(uintptr_t)infop, &local_info,
                              sizeof(local_info)) < 0) return -EFAULT;
    return 0;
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
    result = (int)task_fork(regs, 0, 0, 0, NULL, NULL);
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
    (void)unused1; (void)unused2; (void)unused3;
    return sys_fork(0, NULL, 0);
}

static int sys_clone(int flags, const char *child_stack, int ptid,
                     uint64_t tls_base, int *child_tid, int unused) {
    registers_t *regs;
    int share_address_space;

    (void)unused;
    regs = current_task ? current_task->syscall_frame : NULL;
    if (!regs) return -EAGAIN;
    share_address_space = !(flags & 0x00000100) ? 0 :
                          (flags & 0x00000800) ? 1 : 2;
    if (share_address_space &&
        (!child_stack || (uint64_t)(uintptr_t)child_stack < 0x1000 ||
         (uint64_t)(uintptr_t)child_stack >= KERNEL_VMA)) return -EFAULT;
    return (int)task_fork(regs, share_address_space |
                          ((flags & 0x00000400) ? 4 : 0) |
                          (share_address_space && (flags & 0x00010000) ? 8 : 0),
                          (uint64_t)(uintptr_t)child_stack, tls_base,
                          (int *)(uintptr_t)ptid, child_tid);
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
    0x00100000u | 0x00200000u | 0x01000000u)

static int sys_clone3(uint64_t uargs_addr, uint64_t usize, uint64_t unused2,
                      uint64_t unused3, uint64_t unused4, uint64_t unused5) {
    struct clone_args args;
    registers_t *regs;
    uint64_t stack_top;
    int share_address_space;

    (void)unused2; (void)unused3; (void)unused4; (void)unused5;
    if (usize != sizeof(args)) return -EINVAL;
    if (uargs_addr < 0x1000 || uargs_addr >= KERNEL_VMA) return -EFAULT;
    if (copy_from_user(&args, (const void *)(uintptr_t)uargs_addr,
                       sizeof(args)) < 0) return -EFAULT;
    if (args.flags & ~((uint64_t)CLONE3_ALLOW_FLAGS)) return -EINVAL;
    if (args.exit_signal > 64) return -EINVAL;
    if (args.pidfd || args.set_tid || args.set_tid_size || args.cgroup)
        return -EINVAL;
    regs = current_task ? current_task->syscall_frame : NULL;
    if (!regs) return -EAGAIN;
    share_address_space = !(args.flags & 0x00000100u) ? 0 :
                          (args.flags & 0x00000800u) ? 1 : 2;
    stack_top = 0;
    if (share_address_space) {
        if (!args.stack || !args.stack_size) return -EINVAL;
        if (args.stack < 0x1000 || args.stack >= KERNEL_VMA) return -EFAULT;
        if (args.stack_size >= KERNEL_VMA ||
            args.stack + args.stack_size < args.stack ||
            args.stack + args.stack_size >= KERNEL_VMA) return -EFAULT;
        stack_top = args.stack + args.stack_size;
    }
    if ((args.flags & 0x00100000u) &&
        (args.parent_tid < 0x1000 || args.parent_tid >= KERNEL_VMA))
        return -EFAULT;
    if ((args.flags & 0x01000000u) &&
        (args.child_tid < 0x1000 || args.child_tid >= KERNEL_VMA))
        return -EFAULT;
    return (int)task_fork(regs, share_address_space |
                          ((args.flags & 0x00000400u) ? 4 : 0) |
                          (share_address_space &&
                           (args.flags & 0x00010000u) ? 8 : 0), stack_top,
                          (args.flags & 0x00080000u) ? args.tls : 0,
                          (args.flags & 0x00100000u) ?
                              (int *)(uintptr_t)args.parent_tid : NULL,
                          (args.flags & 0x01000000u) ?
                              (int *)(uintptr_t)args.child_tid : NULL);
}

#define PIDFD_CLOEXEC 0x80000
#define PIDFD_NONBLOCK 0x800

typedef struct {
    int in_use;
    int exited;
    pid_t pid;
    pid_t owner_pid;
    int flags;
    int target_next;
    task_t *target;
} pidfd_entry_t;

static pidfd_entry_t *pidfds;
static int pidfd_capacity;
static mutex_t pidfd_lock;

static int pidfd_grow(void) {
    pidfd_entry_t *grown;
    int cap;

    grown = krealloc_grow_array(pidfds, pidfd_capacity, &cap, 1,
                                sizeof(*grown));
    if (!grown) return -1;
    pidfds = grown;
    pidfd_capacity = cap;
    return 0;
}

static int sys_pidfd_open(int pid, unsigned int flags) {
    task_t *target;
    int i;
    int idx;

    if (flags & ~(unsigned int)(PIDFD_CLOEXEC | PIDFD_NONBLOCK))
        return -EINVAL;
    if (!current_task) return -ESRCH;
    if (pid <= 0) return -EINVAL;
    mutex_lock(&pidfd_lock);
    target = task_find_retain((pid_t)pid);
    if (!target || target->state == TASK_DEAD) {
        task_release_ref(target);
        mutex_unlock(&pidfd_lock);
        return -ESRCH;
    }
    idx = -1;
    for (i = 0; i < pidfd_capacity; i++) {
        if (!pidfds[i].in_use) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        if (pidfd_capacity >= PIDFD_END_FD - PIDFD_BASE_FD ||
            pidfd_grow() < 0) {
            task_release_ref(target);
            mutex_unlock(&pidfd_lock);
            return -EMFILE;
        }
        idx = pidfd_capacity / 2;
    }
    lock_scheduler();
    if (target->state == TASK_DEAD) {
        unlock_scheduler();
        task_release_ref(target);
        mutex_unlock(&pidfd_lock);
        return -ESRCH;
    }
    memset(&pidfds[idx], 0, sizeof(pidfd_entry_t));
    pidfds[idx].in_use = 1;
    pidfds[idx].pid = (pid_t)pid;
    pidfds[idx].owner_pid = current_task->pid;
    pidfds[idx].flags = (int)flags;
    pidfds[idx].target = target;
    pidfds[idx].target_next = target->pidfd_head;
    __atomic_store_n(&target->pidfd_head, idx + 1, __ATOMIC_RELEASE);
    unlock_scheduler();
    mutex_unlock(&pidfd_lock);
    return PIDFD_BASE_FD + idx;
}

pid_t pidfd_lookup(int pidfd) {
    int idx;
    pid_t pid;

    if (pidfd < PIDFD_BASE_FD || pidfd >= PIDFD_END_FD) return -1;
    idx = pidfd - PIDFD_BASE_FD;
    mutex_lock(&pidfd_lock);
    if (idx < 0 || idx >= pidfd_capacity || !pidfds ||
        !pidfds[idx].in_use || !current_task ||
        pidfds[idx].owner_pid != current_task->pid) {
        mutex_unlock(&pidfd_lock);
        return -1;
    }
    pid = pidfds[idx].exited ? -ESRCH : pidfds[idx].pid;
    mutex_unlock(&pidfd_lock);
    return pid;
}

int pidfd_is_fd(int fd) {
    int idx;
    int found;

    if (fd < PIDFD_BASE_FD || fd >= PIDFD_END_FD) return 0;
    found = 0;
    mutex_lock(&pidfd_lock);
    idx = fd - PIDFD_BASE_FD;
    if (idx >= 0 && idx < pidfd_capacity && pidfds &&
        pidfds[idx].in_use && current_task &&
        pidfds[idx].owner_pid == current_task->pid) found = 1;
    mutex_unlock(&pidfd_lock);
    return found;
}

int pidfd_poll_events(int fd) {
    pidfd_entry_t *entry;
    int index;
    int events;

    if (fd < PIDFD_BASE_FD || fd >= PIDFD_END_FD) return -EBADF;
    index = fd - PIDFD_BASE_FD;
    events = -EBADF;
    mutex_lock(&pidfd_lock);
    if (index < pidfd_capacity && pidfds[index].in_use && current_task &&
        pidfds[index].owner_pid == current_task->pid) {
        entry = &pidfds[index];
        events = entry->exited || (entry->target && entry->target->state == TASK_DEAD) ?
                 0x001 : 0;
    }
    mutex_unlock(&pidfd_lock);
    return events;
}

void pidfd_notify_exit(task_t *task) {
    int index;

    if (!__atomic_load_n(&task->pidfd_head, __ATOMIC_ACQUIRE)) return;
    mutex_lock(&pidfd_lock);
    while (task->pidfd_head) {
        index = task->pidfd_head - 1;
        __atomic_store_n(&task->pidfd_head, pidfds[index].target_next,
                         __ATOMIC_RELEASE);
        pidfds[index].target_next = 0;
        pidfds[index].target = NULL;
        pidfds[index].exited = 1;
        task_release_ref(task);
        descriptor_ready_notify_key((uint64_t)(PIDFD_BASE_FD + index));
    }
    mutex_unlock(&pidfd_lock);
}

static void pidfd_clear(int index) {
    task_t *target;
    int *link;

    target = pidfds[index].target;
    if (target) {
        link = &target->pidfd_head;
        while (*link != index + 1) link = &pidfds[*link - 1].target_next;
        __atomic_store_n(link, pidfds[index].target_next, __ATOMIC_RELEASE);
        task_release_ref(target);
    }
    memset(&pidfds[index], 0, sizeof(pidfd_entry_t));
}

int pidfd_close_fd(int fd) {
    int idx;
    int i;
    int any;

    mutex_lock(&pidfd_lock);
    idx = fd - PIDFD_BASE_FD;
    if (idx < 0 || idx >= pidfd_capacity || !pidfds ||
        !pidfds[idx].in_use || !current_task ||
        pidfds[idx].owner_pid != current_task->pid) {
        mutex_unlock(&pidfd_lock);
        return -EBADF;
    }
    pidfd_clear(idx);
    any = 0;
    for (i = 0; i < pidfd_capacity; i++) {
        if (pidfds[i].in_use) {
            any = 1;
            break;
        }
    }
    if (!any) {
        kfree(pidfds);
        pidfds = NULL;
        pidfd_capacity = 0;
    }
    mutex_unlock(&pidfd_lock);
    epoll_forget_special_fd(current_task->pid, fd);
    descriptor_ready_notify();
    return 0;
}

void pidfd_close_range(unsigned int first, unsigned int last, int cloexec) {
    unsigned int fd;
    int i;

    if (!current_task) return;
    if (cloexec) {
        mutex_lock(&pidfd_lock);
        for (i = 0; i < pidfd_capacity; i++) {
            fd = (unsigned int)(PIDFD_BASE_FD + i);
            if (fd >= first && fd <= last && pidfds[i].in_use &&
                pidfds[i].owner_pid == current_task->pid)
                pidfds[i].flags |= PIDFD_CLOEXEC;
        }
        mutex_unlock(&pidfd_lock);
        return;
    }
    for (i = pidfd_capacity - 1; i >= 0; i--) {
        fd = (unsigned int)(PIDFD_BASE_FD + i);
        if (fd >= first && fd <= last && pidfd_is_fd((int)fd))
            pidfd_close_fd((int)fd);
    }
}

void pidfd_close_cloexec(pid_t pid) {
    int i;
    int close;

    if (!current_task || current_task->pid != pid) return;
    mutex_lock(&pidfd_lock);
    i = pidfd_capacity;
    mutex_unlock(&pidfd_lock);
    while (i > 0) {
        i--;
        mutex_lock(&pidfd_lock);
        close = i < pidfd_capacity && pidfds[i].in_use &&
                pidfds[i].owner_pid == pid &&
                (pidfds[i].flags & PIDFD_CLOEXEC);
        mutex_unlock(&pidfd_lock);
        if (close) pidfd_close_fd(PIDFD_BASE_FD + i);
    }
}

void pidfd_close_task(pid_t pid) {
    int i;
    int any;

    mutex_lock(&pidfd_lock);
    any = 0;
    for (i = 0; i < pidfd_capacity; i++) {
        if (pidfds[i].in_use && pidfds[i].owner_pid == pid)
            pidfd_clear(i);
        if (pidfds[i].in_use) any = 1;
    }
    if (!any) {
        kfree(pidfds);
        pidfds = NULL;
        pidfd_capacity = 0;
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
