#include "syscall_defs.h"
#include <lebirun/lke.h>
#include <lebirun/about.h>
#include <lebirun/rng.h>
#include <lebirun/seccomp.h>
#include <lebirun/pty.h>
#include <lebirun/creds.h>
#include <lebirun/timekeeping.h>
#include <lebirun/smp.h>
#include <lebirun/vring.h>
#include <lebirun/mem_map.h>
#include <lebirun/pit.h>
#include <lebirun/vfs.h>
#include <string.h>

extern task_t *current_task;

struct sysinfo {
    long uptime;
    unsigned long loads[3];
    unsigned long totalram;
    unsigned long freeram;
    unsigned long sharedram;
    unsigned long bufferram;
    unsigned long totalswap;
    unsigned long freeswap;
    unsigned short procs;
    unsigned short pad;
    unsigned long totalhigh;
    unsigned long freehigh;
    unsigned int mem_unit;
    char _f[20 - 2 * sizeof(unsigned long) - sizeof(unsigned int)];
};

struct rlimit {
    unsigned long rlim_cur;
    unsigned long rlim_max;
};

#define RLIMIT_CPU        0
#define RLIMIT_FSIZE      1
#define RLIMIT_DATA       2
#define RLIMIT_STACK      3
#define RLIMIT_CORE       4
#define RLIMIT_RSS        5
#define RLIMIT_NPROC      6
#define RLIMIT_NOFILE     7
#define RLIMIT_MEMLOCK    8
#define RLIMIT_AS         9
#define RLIMIT_LOCKS      10
#define RLIMIT_SIGPENDING 11
#define RLIMIT_MSGQUEUE   12
#define RLIMIT_NICE       13
#define RLIMIT_RTPRIO     14
#define RLIMIT_RTTIME     15
#define RLIM_NLIMITS      16

#define RLIM_INFINITY     (~0UL)

#define RUSAGE_SELF       0
#define RUSAGE_CHILDREN   (-1)
#define RUSAGE_THREAD     1

static struct rlimit default_rlimits[RLIM_NLIMITS] = {
    [RLIMIT_CPU]        = { RLIM_INFINITY, RLIM_INFINITY },
    [RLIMIT_FSIZE]      = { RLIM_INFINITY, RLIM_INFINITY },
    [RLIMIT_DATA]       = { RLIM_INFINITY, RLIM_INFINITY },
    [RLIMIT_STACK]      = { 8 * 1024 * 1024, RLIM_INFINITY },
    [RLIMIT_CORE]       = { 0, RLIM_INFINITY },
    [RLIMIT_RSS]        = { RLIM_INFINITY, RLIM_INFINITY },
    [RLIMIT_NPROC]      = { RLIM_INFINITY, RLIM_INFINITY },
    [RLIMIT_NOFILE]     = { RLIM_INFINITY, RLIM_INFINITY },
    [RLIMIT_MEMLOCK]    = { 65536, RLIM_INFINITY },
    [RLIMIT_AS]         = { RLIM_INFINITY, RLIM_INFINITY },
    [RLIMIT_LOCKS]      = { RLIM_INFINITY, RLIM_INFINITY },
    [RLIMIT_SIGPENDING] = { 1024, RLIM_INFINITY },
    [RLIMIT_MSGQUEUE]   = { 819200, RLIM_INFINITY },
    [RLIMIT_NICE]       = { 0, 0 },
    [RLIMIT_RTPRIO]     = { 0, 0 },
    [RLIMIT_RTTIME]     = { RLIM_INFINITY, RLIM_INFINITY },
};

static spinlock_t rlimit_lock;

static uint64_t rlimit_lock_irqsave(void) {
    uint64_t flags;

    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    spin_lock(&rlimit_lock);
    return flags;
}

static void rlimit_unlock_irqrestore(uint64_t flags) {
    spin_unlock(&rlimit_lock);
    if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
}

static int task_rlimit_exchange(task_t *task, int resource,
                                const struct rlimit *requested,
                                struct rlimit *previous) {
    struct rlimit *limits;
    struct rlimit *allocated;
    struct rlimit value;
    int result;
    uint64_t flags;

    allocated = NULL;
    if (requested && !task) return -ESRCH;
    if (requested && !__atomic_load_n(&task->limits_data, __ATOMIC_ACQUIRE)) {
        allocated = kmalloc(sizeof(default_rlimits));
        if (!allocated) return -ENOMEM;
        memcpy(allocated, default_rlimits, sizeof(default_rlimits));
    }
    flags = rlimit_lock_irqsave();
    limits = task ? task->limits_data : NULL;
    value = limits ? limits[resource] : default_rlimits[resource];
    result = 0;
    if (requested) {
        if (requested->rlim_max > value.rlim_max && current_task->euid != 0) {
            result = -EPERM;
        } else if (limits || allocated) {
            if (!limits) {
                limits = allocated;
                __atomic_store_n(&task->limits_data, limits, __ATOMIC_RELEASE);
                allocated = NULL;
            }
            limits[resource] = *requested;
        } else {
            result = -ESRCH;
        }
    }
    rlimit_unlock_irqrestore(flags);
    kfree(allocated);
    if (previous) *previous = value;
    return result;
}

unsigned long task_rlimit_get(task_t *task, int resource, int maximum) {
    struct rlimit value;

    if (resource < 0 || resource >= RLIM_NLIMITS) return RLIM_INFINITY;
    task_rlimit_exchange(task, resource, NULL, &value);
    return maximum ? value.rlim_max : value.rlim_cur;
}

int task_rlimit_copy(task_t *dest, task_t *src) {
    struct rlimit *copy;
    uint64_t flags;

    if (!dest || !src || !__atomic_load_n(&src->limits_data, __ATOMIC_ACQUIRE))
        return 0;
    copy = kmalloc(sizeof(default_rlimits));
    if (!copy) return -1;
    flags = rlimit_lock_irqsave();
    memcpy(copy, src->limits_data ? src->limits_data : default_rlimits,
           sizeof(default_rlimits));
    dest->limits_data = copy;
    rlimit_unlock_irqrestore(flags);
    return 0;
}

void task_rlimit_free(task_t *task) {
    void *limits;
    uint64_t flags;

    if (!task) return;
    flags = rlimit_lock_irqsave();
    limits = task->limits_data;
    __atomic_store_n(&task->limits_data, NULL, __ATOMIC_RELEASE);
    rlimit_unlock_irqrestore(flags);
    kfree(limits);
}

uint64_t task_user_memory_bytes(task_t *task) {
    if (!task) return 0;
    if (task->vm->user_pages_count > UINT64_MAX / PAGE_SIZE) return UINT64_MAX;
    return task->vm->user_pages_count * PAGE_SIZE;
}

int task_memory_allows(task_t *task, uint64_t additional_bytes) {
    uint64_t used;
    unsigned long limit;
    unsigned long resident_limit;

    if (!task) return 0;
    limit = task_rlimit_get(task, RLIMIT_AS, 0);
    resident_limit = task_rlimit_get(task, RLIMIT_RSS, 0);
    used = task_user_memory_bytes(task);
    if (additional_bytes > UINT64_MAX - used) return 0;
    if (limit != RLIM_INFINITY &&
        used + additional_bytes > (uint64_t)limit) return 0;
    if (resident_limit != RLIM_INFINITY &&
        used + additional_bytes > (uint64_t)resident_limit) return 0;
    return 1;
}

int task_memory_total_allows(task_t *task, uint64_t total_bytes) {
    unsigned long limit;
    unsigned long resident_limit;

    if (!task) return 0;
    limit = task_rlimit_get(task, RLIMIT_AS, 0);
    resident_limit = task_rlimit_get(task, RLIMIT_RSS, 0);
    if (limit != RLIM_INFINITY && total_bytes > (uint64_t)limit) return 0;
    if (resident_limit != RLIM_INFINITY &&
        total_bytes > (uint64_t)resident_limit) return 0;
    return 1;
}

int task_stack_allows(task_t *task, uint64_t additional_bytes) {
    unsigned long limit;

    if (!task) return 0;
    limit = task_rlimit_get(task, RLIMIT_STACK, 0);
    if (limit == RLIM_INFINITY) return 1;
    if (additional_bytes > UINT64_MAX - task->stack_size) return 0;
    return task->stack_size + additional_bytes <= (uint64_t)limit;
}

int task_data_allows(task_t *task, uint64_t new_brk) {
    uint64_t bytes;
    unsigned long limit;

    if (!task || new_brk < task->vm->user_brk_start) return 0;
    limit = task_rlimit_get(task, RLIMIT_DATA, 0);
    if (limit == RLIM_INFINITY) return 1;
    bytes = new_brk - task->vm->user_brk_start;
    return bytes <= (uint64_t)limit;
}

extern volatile uint64_t tick_count;
extern uint64_t pit_freq;
extern uint64_t pfa_count_free(void);
extern int task_ptr_valid(task_t *task);

static void copy_string(char *dest, const char *src, int max) {
    int i;
    for (i = 0; i < max - 1 && src[i]; i++) {
        dest[i] = src[i];
    }
    dest[i] = '\0';
}

static char kern_hostname[65] = NODENAME;
static char kern_domainname[65] = "localdomain";
static spinlock_t hostname_lock;

static int sys_uname(struct utsname *buf) {
    struct utsname value;
    char version_str[65];
    int len;
    int i;
    
    if (!buf) return -EFAULT;
    memset(&value, 0, sizeof(value));
    copy_string(value.sysname, OS_NAME, 65);
    spin_lock(&hostname_lock);
    copy_string(value.nodename, kern_hostname, 65);
    spin_unlock(&hostname_lock);
    copy_string(value.release, OS_VERSION, 65);
    
    len = 0;
    for (i = 0; KERNEL_BUILD_DATE[i] && len < 50; i++) {
        version_str[len++] = KERNEL_BUILD_DATE[i];
    }
    if (len < 64) version_str[len++] = ' ';
    for (i = 0; KERNEL_BUILD_TIME[i] && len < 63; i++) {
        version_str[len++] = KERNEL_BUILD_TIME[i];
    }
    if (len < 64) version_str[len++] = ' ';
    for (i = 0; KERNEL_BUILD_TIMEZONE[i] && len < 63; i++) {
        version_str[len++] = KERNEL_BUILD_TIMEZONE[i];
    }
    version_str[len] = '\0';
    copy_string(value.version, version_str, 65);
    copy_string(value.machine, MACHINE, 65);
    if (copy_to_user(buf, &value, sizeof(value)) < 0) return -EFAULT;
    return 0;
}

static int sys_sysinfo(struct sysinfo *info) {
    struct sysinfo value;
    uint64_t total_kb;
    uint64_t free_pages;
    int proc_count;
    
    if (!info) return -EFAULT;
    memset(&value, 0, sizeof(value));
    
    total_kb = pfa_get_total_ram_kb();
    free_pages = pfa_count_free();

    {
        extern void task_get_cached_stats(int *, int *, int *, pid_t *);
        task_get_cached_stats(&proc_count, NULL, NULL, NULL);
    }
    if (proc_count < 1) proc_count = 1;
    
    value.uptime = timekeeping_monotonic_ns() / 1000000000ULL;
    value.totalram = (unsigned long)total_kb * 1024;
    value.freeram = (unsigned long)(free_pages * 4) * 1024;
    value.procs = proc_count > UINT16_MAX ? UINT16_MAX : (unsigned short)proc_count;
    value.mem_unit = 1;
    if (copy_to_user(info, &value, sizeof(value)) < 0) return -EFAULT;
    return 0;
}

static int sys_getrlimit(int resource, struct rlimit *rlim) {
    struct rlimit value;

    if (!rlim) return -EFAULT;
    if (resource < 0 || resource >= RLIM_NLIMITS) return -EINVAL;
    task_rlimit_exchange(current_task, resource, NULL, &value);
    return copy_to_user(rlim, &value, sizeof(value)) < 0 ? -EFAULT : 0;
}

static int sys_setrlimit(int resource, const struct rlimit *rlim) {
    struct rlimit value;

    if (resource < 0 || resource >= RLIM_NLIMITS) return -EINVAL;
    if (copy_from_user(&value, rlim, sizeof(value)) < 0) return -EFAULT;
    if (value.rlim_cur > value.rlim_max) return -EINVAL;
    return task_rlimit_exchange(current_task, resource, &value, NULL);
}

static int sys_getrusage(int who, struct rusage *usage) {
    struct rusage value;
    uint64_t frequency;
    task_usage_t accounting;

    if (!usage) return -EFAULT;
    if (who != RUSAGE_SELF && who != RUSAGE_THREAD &&
        who != RUSAGE_CHILDREN) {
        return -EINVAL;
    }
    memset(&value, 0, sizeof(value));
    if (task_get_usage(0, who == RUSAGE_THREAD, who == RUSAGE_CHILDREN,
                       &accounting) == 0) {
        frequency = pit_freq ? pit_freq : 1000;
        value.ru_maxrss = (long)accounting.maxrss;
        value.ru_minflt = (long)accounting.minflt;
        value.ru_majflt = (long)accounting.majflt;
        value.ru_nvcsw = (long)accounting.nvcsw;
        value.ru_nivcsw = (long)accounting.nivcsw;
        value.ru_utime.tv_sec = (long)(accounting.utime / frequency);
        value.ru_utime.tv_usec = (long)((accounting.utime % frequency) * 1000000ULL / frequency);
        value.ru_stime.tv_sec = (long)(accounting.stime / frequency);
        value.ru_stime.tv_usec = (long)((accounting.stime % frequency) * 1000000ULL / frequency);
    }
    if (copy_to_user(usage, &value, sizeof(value)) < 0) return -EFAULT;
    return 0;
}

static int sys_prlimit64(int pid, int resource, const struct rlimit *new_limit,
                         struct rlimit *old_limit) {
    struct rlimit old_value;
    struct rlimit new_value;
    task_t *target;
    int result;

    if (resource < 0 || resource >= RLIM_NLIMITS) return -EINVAL;
    if (!current_task || pid < 0) return -ESRCH;
    if (new_limit) {
        if (copy_from_user(&new_value, new_limit, sizeof(new_value)) < 0)
            return -EFAULT;
        if (new_value.rlim_cur > new_value.rlim_max) return -EINVAL;
    }
    if (old_limit) {
        if (!user_access_ok(old_limit, sizeof(old_value), UACCESS_WRITE))
            return -EFAULT;
        user_access_end();
    }
    target = pid ? task_find_retain((pid_t)pid) : current_task;
    if (!target) return -ESRCH;
    if (target->state == TASK_DEAD) {
        result = -ESRCH;
    } else if (target != current_task && current_task->euid != 0 &&
               (current_task->uid != target->uid || current_task->uid != target->euid ||
                current_task->uid != target->suid || current_task->gid != target->gid ||
                current_task->gid != target->egid || current_task->gid != target->sgid)) {
        result = -EPERM;
    } else {
        result = task_rlimit_exchange(target, resource, new_limit ? &new_value : NULL,
                                      &old_value);
    }
    if (pid) task_release_ref(target);
    if (result < 0) return result;
    return old_limit && copy_to_user(old_limit, &old_value, sizeof(old_value)) < 0 ?
           -EFAULT : 0;
}

static int sys_getrandom(void *buf, size_t buflen, unsigned int flags) {
    uint8_t tmp[256];
    size_t done;
    size_t chunk;

    if (flags & ~(0x0001u | 0x0002u)) return -EINVAL;
    if (!buf) return -EFAULT;
    if (buflen == 0) return 0;
    done = 0;
    while (done < buflen) {
        chunk = buflen - done;
        if (chunk > sizeof(tmp)) chunk = sizeof(tmp);
        rng_fill(tmp, chunk);
        if (copy_to_user((uint8_t *)buf + done, tmp, chunk) < 0) {
            memset(tmp, 0, sizeof(tmp));
            return -EFAULT;
        }
        done += chunk;
    }
    memset(tmp, 0, sizeof(tmp));
    return buflen;
}

#define PR_SET_NAME    15
#define PR_GET_NAME    16
#define PR_SET_DUMPABLE 4
#define PR_GET_DUMPABLE 3
#define PR_SET_SECCOMP  22
#define PR_GET_SECCOMP  21
#define PR_SET_NO_NEW_PRIVS 38
#define PR_GET_NO_NEW_PRIVS 39
#define PR_SET_SYSCALL_MASK 0x4C420001
#define PR_SET_SYSCALL_MASK2 0x4C420002
#define CLONE_NEWNS 0x00020000

static int sys_prctl(int option, unsigned long arg2, unsigned long arg3, unsigned long arg4, unsigned long arg5) {
    char name[16];
    size_t length;
    uint64_t syscall_mask[(NR_SYSCALLS + 63) / 64];
    uint64_t *extended_mask;
    size_t syscall_words;
    int result;

    (void)arg4; (void)arg5;
    switch (option) {
        case PR_SET_NAME:
            if (current_task && arg2) {
                if (strnlen_user((const char *)arg2, 16, &length) < 0)
                    return -EFAULT;
                if (copy_from_user(name, (const void *)arg2, length + 1) < 0)
                    return -EFAULT;
                memcpy(current_task->name, name, length + 1);
            }
            return 0;
            
        case PR_GET_NAME:
            if (current_task && arg2) {
                memset(name, 0, sizeof(name));
                length = strlen(current_task->name);
                if (length > 15) length = 15;
                memcpy(name, current_task->name, length);
                if (copy_to_user((void *)arg2, name, sizeof(name)) < 0)
                    return -EFAULT;
            }
            return 0;
            
        case PR_SET_DUMPABLE:
            return creds_set_dumpable(current_task, (int)arg2);
            
        case PR_GET_DUMPABLE:
            return creds_get_dumpable(current_task);
            
        case PR_SET_NO_NEW_PRIVS:
            if (arg2 != 1) return -EINVAL;
            return creds_set_no_new_privs(current_task);

        case PR_GET_NO_NEW_PRIVS:
            return creds_get_no_new_privs(current_task);

        case PR_SET_SECCOMP:
            if (arg2 != 1 && arg2 != 2) return -EINVAL;
            if (!creds_get_no_new_privs(current_task) &&
                !creds_has_capability(current_task, 21)) return -EPERM;
            if (arg2 == 2)
                return seccomp_install(current_task,
                                           (const void *)arg3);
            return creds_set_strict_syscalls(current_task);

        case PR_GET_SECCOMP:
            return creds_get_syscall_filter_mode(current_task);

        case PR_SET_SYSCALL_MASK:
            syscall_words = (NR_SYSCALLS + 63) / 64;
            if (!arg2 || arg3 != syscall_words) return -EINVAL;
            if (!creds_get_no_new_privs(current_task) &&
                !creds_has_capability(current_task, 21)) return -EPERM;
            if (copy_from_user(syscall_mask, (const void *)arg2,
                               sizeof(syscall_mask)) != 0) return -EFAULT;
            return creds_set_syscall_mask(current_task, syscall_mask,
                                           syscall_words);

        case PR_SET_SYSCALL_MASK2:
            syscall_words = (size_t)arg3;
            if (!arg2 || syscall_words == 0 ||
                syscall_words > SIZE_MAX / sizeof(uint64_t) || arg4 > 1)
                return -EINVAL;
            if (!creds_get_no_new_privs(current_task) &&
                !creds_has_capability(current_task, 21)) return -EPERM;
            extended_mask = (uint64_t *)kmalloc(
                syscall_words * sizeof(uint64_t));
            if (!extended_mask) return -ENOMEM;
            if (copy_from_user(extended_mask, (const void *)arg2,
                               syscall_words * sizeof(uint64_t)) != 0) {
                kfree(extended_mask);
                return -EFAULT;
            }
            result = creds_set_syscall_mask_ex(current_task, extended_mask,
                                                syscall_words, (int)arg4);
            kfree(extended_mask);
            return result;
            
        default:
            return -EINVAL;
    }
}

#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

static int sys_arch_prctl(int code, unsigned long addr) {
    switch (code) {
        case ARCH_SET_FS:
            __asm__ volatile (
                "wrmsr"
                :
                : "c"(0xC0000100u),
                  "a"((uint32_t)(addr & 0xFFFFFFFF)),
                  "d"((uint32_t)(addr >> 32))
                : "memory"
            );
            if (current_task) {
                current_task->tls_base = addr;
            }
            return 0;
            
        case ARCH_GET_FS:
            if (addr && current_task) {
                if (copy_to_user((void *)addr, &current_task->tls_base,
                                 sizeof(current_task->tls_base)) < 0)
                    return -EFAULT;
            }
            return 0;
            
        case ARCH_SET_GS:
            return -EINVAL;

        case ARCH_GET_GS:
            if (addr && current_task) {
                if (copy_to_user((void *)addr, &current_task->tls_limit,
                                 sizeof(current_task->tls_limit)) < 0)
                    return -EFAULT;
            }
            return 0;
            
        default:
            return -EINVAL;
    }
}

static int sys_set_tid_address(int *tidptr) {
    if (current_task) {
        current_task->clear_child_tid = tidptr;
        return current_task->pid;
    }
    return 1;
}

#define ITIMER_REAL    0
#define ITIMER_VIRTUAL 1
#define ITIMER_PROF    2

struct itimerval_k {
    struct kernel_timeval it_interval;
    struct kernel_timeval it_value;
};

typedef struct {
    uint64_t cpu_expiry[2];
    uint64_t interval[3];
} task_timer_data_t;

static volatile uint64_t timer_earliest_tick;

static int timer_which_signal(int which) {
    if (which == 1) return 26;
    if (which == 2) return 27;
    return 14;
}

static uint64_t timer_us_to_ticks(int64_t sec, int64_t usec) {
    uint64_t total_us;
    uint64_t ticks;

    if (sec < 0 || usec < 0 || usec >= 1000000L) return UINT64_MAX;
    if ((uint64_t)sec > (UINT64_MAX - (uint64_t)usec) / 1000000ULL)
        return UINT64_MAX;
    total_us = (uint64_t)sec * 1000000ULL + (uint64_t)usec;
    if (total_us == 0) return 0;
    if (pit_freq == 0) return UINT64_MAX;
    if (total_us > (UINT64_MAX - 999999ULL) / pit_freq)
        return UINT64_MAX - 1;
    ticks = (total_us * pit_freq + 999999ULL) / 1000000ULL;
    return ticks;
}

static void timer_ticks_to_value(uint64_t ticks, long *sec_out,
                                 long *usec_out) {
    uint64_t freq;

    freq = pit_freq ? pit_freq : 1;
    *sec_out = (long)(ticks / freq);
    *usec_out = (long)((ticks % freq) * 1000000ULL / freq);
}

static void timer_earliest_update(uint64_t expiry) {
    uint64_t old;

    if (!expiry) return;
    for (;;) {
        old = timer_earliest_tick;
        if (old && old <= expiry) return;
        if (__sync_bool_compare_and_swap(&timer_earliest_tick, old,
                                         expiry)) return;
    }
}

static void timer_earliest_recompute(uint64_t next) {
    uint64_t old;

    for (;;) {
        old = timer_earliest_tick;
        if (old && next && old > tick_count && old < next) return;
        if (old == next) return;
        if (__sync_bool_compare_and_swap(&timer_earliest_tick, old,
                                         next)) return;
    }
}

static task_t *timer_owner(void);
static task_t *timer_signal_target(task_t *owner, int signo);

static task_timer_data_t *get_task_timer_data(task_t *owner, int create) {
    task_timer_data_t *timers;

    if (!owner) return NULL;
    timers = (task_timer_data_t *)owner->timer_data;
    if (!timers && create) {
        timers = (task_timer_data_t *)kmalloc(sizeof(task_timer_data_t));
        if (!timers) return NULL;
        memset(timers, 0, sizeof(task_timer_data_t));
        owner->timer_data = timers;
    }
    return timers;
}

static uint64_t itimer_now(task_t *task, int which, uint64_t now) {
    task_usage_t usage;

    if (which == ITIMER_REAL) return now;
    if (task_get_usage(task->pid, 0, 0, &usage) < 0) return 0;
    return usage.utime + (which == ITIMER_PROF ? usage.stime : 0);
}

static uint64_t itimer_deadline(uint64_t now, uint64_t ticks) {
    if (!ticks) return 0;
    return ticks > UINT64_MAX - now ? UINT64_MAX : now + ticks;
}

static void itimer_get(task_t *task, task_timer_data_t *timers, int which,
                       uint64_t now, struct itimerval_k *value) {
    uint64_t expiry;
    uint64_t left;

    expiry = which == ITIMER_REAL ? task->alarm_tick :
             timers ? timers->cpu_expiry[which - 1] : 0;
    now = itimer_now(task, which, now);
    left = expiry > now ? expiry - now : 0;
    memset(value, 0, sizeof(*value));
    timer_ticks_to_value(left, &value->it_value.tv_sec, &value->it_value.tv_usec);
    if (timers && expiry)
        timer_ticks_to_value(timers->interval[which],
                             &value->it_interval.tv_sec, &value->it_interval.tv_usec);
}

static void itimer_release_idle(task_t *task, task_timer_data_t *timers) {
    if (timers && !timers->cpu_expiry[0] && !timers->cpu_expiry[1] &&
        (!task->alarm_tick || !timers->interval[ITIMER_REAL])) {
        kfree(timers);
        task->timer_data = NULL;
    }
}

static int sys_setitimer(int which, const struct itimerval_k *new_value,
                          struct itimerval_k *old_value) {
    task_timer_data_t *timers;
    task_t *owner;
    struct itimerval_k value;
    struct itimerval_k previous;
    uint64_t first;
    uint64_t repeat;
    uint64_t now;

    if (which < ITIMER_REAL || which > ITIMER_PROF) return -EINVAL;
    if (!current_task) return -ESRCH;
    first = 0;
    repeat = 0;
    if (new_value) {
        if (copy_from_user(&value, new_value, sizeof(value)) < 0) return -EFAULT;
        first = timer_us_to_ticks(value.it_value.tv_sec, value.it_value.tv_usec);
        repeat = timer_us_to_ticks(value.it_interval.tv_sec, value.it_interval.tv_usec);
        if (first == UINT64_MAX || repeat == UINT64_MAX) return -EINVAL;
        if (!first) repeat = 0;
    }
    if (old_value) {
        if (!user_access_ok(old_value, sizeof(previous), UACCESS_WRITE)) return -EFAULT;
        user_access_end();
    }

    lock_scheduler();
    now = tick_count;
    owner = timer_owner();
    timers = get_task_timer_data(owner, 0);
    if (old_value) {
        itimer_get(owner, timers, which, now, &previous);
        if (copy_to_user_nofault(old_value, &previous, sizeof(previous)) < 0) {
            unlock_scheduler();
            return -EFAULT;
        }
    }
    if (new_value) {
        if (!timers && (repeat || (first && which != ITIMER_REAL))) {
            timers = get_task_timer_data(owner, 1);
            if (!timers) {
                unlock_scheduler();
                return -ENOMEM;
            }
        }
        if (timers) timers->interval[which] = repeat;
        if (which == ITIMER_REAL)
            owner->alarm_tick = itimer_deadline(now, first);
        else if (timers)
            timers->cpu_expiry[which - 1] = itimer_deadline(itimer_now(owner, which, now), first);
        if (first) timer_earliest_update(itimer_deadline(now, first));
        itimer_release_idle(owner, timers);
    }
    unlock_scheduler();

    return 0;
}

static int sys_getitimer(int which, struct itimerval_k *curr_value) {
    task_t *owner;
    struct itimerval_k value;

    if (which < ITIMER_REAL || which > ITIMER_PROF) return -EINVAL;
    if (!current_task) return -ESRCH;
    lock_scheduler();
    owner = timer_owner();
    itimer_get(owner, get_task_timer_data(owner, 0), which, tick_count, &value);
    unlock_scheduler();
    return copy_to_user(curr_value, &value, sizeof(value)) < 0 ? -EFAULT : 0;
}

static uint64_t posix_timers_check(task_t *t, uint64_t now);

uint64_t task_timer_next_tick(void) {
    return timer_earliest_tick;
}

void task_timer_check(void) {
    task_t *t;
    task_t *target;
    task_timer_data_t *timers;
    uint64_t now;
    uint64_t next;
    uint64_t candidate;
    uint64_t current;
    uint64_t *expiry;
    uint64_t interval;
    int which;

    if (!timer_earliest_tick || tick_count < timer_earliest_tick) return;
    next = 0;
    lock_scheduler();
    now = tick_count;
    for (t = all_tasks_head; t && task_ptr_valid(t); t = t->all_next) {
        if (t->thread || task_process_exited(t)) continue;
        timers = t->timer_data;
        for (which = ITIMER_REAL; which <= ITIMER_PROF; which++) {
            if (which != ITIMER_REAL && !timers) break;
            expiry = which == ITIMER_REAL ? &t->alarm_tick :
                     &timers->cpu_expiry[which - 1];
            if (!*expiry) continue;
            current = itimer_now(t, which, now);
            if (*expiry <= current) {
                interval = timers ? timers->interval[which] : 0;
                if (interval) interval -= (current - *expiry) % interval;
                *expiry = itimer_deadline(current, interval);
                target = timer_signal_target(t, timer_which_signal(which));
                if (target) deliver_signal_to_task(target, timer_which_signal(which));
            }
            if (*expiry > current) {
                candidate = itimer_deadline(now, *expiry - current);
                if (!next || candidate < next) next = candidate;
            }
        }
        itimer_release_idle(t, timers);
        candidate = posix_timers_check(t, now);
        if (candidate && (!next || candidate < next)) next = candidate;
    }
    timer_earliest_recompute(next);
    unlock_scheduler();
}

static int64_t sys_alarm(unsigned int seconds, const char *unused1, int unused2) {
    task_t *owner;
    task_timer_data_t *timers;
    uint64_t now;
    uint64_t left;

    (void)unused1; (void)unused2;
    if (!current_task || !pit_freq) return 0;
    lock_scheduler();
    now = tick_count;
    owner = timer_owner();
    left = owner->alarm_tick > now ? owner->alarm_tick - now : 0;
    timers = owner->timer_data;
    if (timers) timers->interval[ITIMER_REAL] = 0;
    owner->alarm_tick = itimer_deadline(now, (uint64_t)seconds * pit_freq);
    timer_earliest_update(owner->alarm_tick);
    itimer_release_idle(owner, timers);
    unlock_scheduler();
    return (int64_t)(left / pit_freq + (left % pit_freq != 0));
}

static int sys_nanosleep(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                         uint64_t arg3) {
    const struct kernel_timespec *req;
    struct kernel_timespec *rem;
    struct kernel_timespec ts64;
    struct kernel_timespec remaining;
    long long *ts_ptr;
    uint64_t a0;
    uint64_t requested_ns;
    uint64_t start_ns;
    uint64_t elapsed_ns;
    uint64_t remaining_ns;
    int result;

    a0 = (uint64_t)arg0;

    if (a0 < 32) {
        ts_ptr = (long long *)(uint64_t)arg2;
        rem = (struct kernel_timespec *)(uint64_t)arg3;
        if (!ts_ptr) return -EFAULT;
        if ((uint64_t)ts_ptr < 0x1000 || (uint64_t)ts_ptr >= KERNEL_VMA)
            return -EFAULT;
        if (copy_from_user(&ts64, ts_ptr, sizeof(ts64)) != 0)
            return -EFAULT;
        req = &ts64;
    } else {
        req = (const struct kernel_timespec *)a0;
        rem = (struct kernel_timespec *)(uint64_t)arg1;
        if (!req) return -EFAULT;
        if ((uint64_t)req < 0x1000 || (uint64_t)req >= KERNEL_VMA)
            return -EFAULT;
        if (copy_from_user(&ts64, req, sizeof(ts64)) != 0)
            return -EFAULT;
        req = &ts64;
    }

    if (req->tv_sec < 0 || req->tv_nsec < 0 ||
        req->tv_nsec >= 1000000000L) return -EINVAL;
    if ((uint64_t)req->tv_sec >
        (UINT64_MAX - (uint64_t)req->tv_nsec) / 1000000000ULL)
        return -EINVAL;
    requested_ns = (uint64_t)req->tv_sec * 1000000000ULL +
                   (uint64_t)req->tv_nsec;
    start_ns = timekeeping_monotonic_ns();
    if (requested_ns > UINT64_MAX - start_ns) return -EINVAL;
    result = task_sleep_until(start_ns + requested_ns);
    if (result != 0 && result != -EINTR) return result;

    if (result == -EINTR) {
        if (rem) {
            elapsed_ns = timekeeping_monotonic_ns() - start_ns;
            remaining_ns = elapsed_ns < requested_ns ?
                           requested_ns - elapsed_ns : 0;
            remaining.tv_sec = (long)(remaining_ns / 1000000000ULL);
            remaining.tv_nsec = (long)(remaining_ns % 1000000000ULL);
            if (copy_to_user(rem, &remaining, sizeof(remaining)) != 0)
                return -EFAULT;
        }
        return -EINTR;
    }

    return 0;
}

static int sys_chmod(const char *pathname, int mode) {
    return syscall_fchmodat2(-100, pathname, mode, 0);
}

static int sys_chown(const char *pathname, int owner, int group) {
    return syscall_fchownat(-100, pathname, owner, group, 0);
}

static int sys_lchown(const char *pathname, int owner, int group) {
    return syscall_fchownat(-100, pathname, owner, group, 0x100);
}

typedef struct {
    char *name;
    char *value;
} env_entry_t;

static env_entry_t *env_entries = NULL;
static int env_count = 0;
static char **environ_ptrs = NULL;
static int env_initialized = 0;
static int environ_dirty = 1;

static void env_invalidate_environ(void) {
    kfree(environ_ptrs);
    environ_ptrs = NULL;
    environ_dirty = 1;
}

static char *env_duplicate(const char *source) {
    size_t length;
    char *copy;

    if (!source) return NULL;
    length = strlen(source);
    if (length == SIZE_MAX) return NULL;
    copy = (char *)kmalloc(length + 1);
    if (!copy) return NULL;
    memcpy(copy, source, length);
    copy[length] = '\0';
    return copy;
}

static int env_add(const char *name, const char *value) {
    char *new_name;
    char *new_value;
    env_entry_t *new_entries;

    new_name = env_duplicate(name);
    if (!new_name) return -1;
    new_value = env_duplicate(value);
    if (!new_value) {
        kfree(new_name);
        return -1;
    }
    new_entries = (env_entry_t *)krealloc(
        env_entries, (env_count + 1) * sizeof(env_entry_t));
    if (!new_entries) {
        kfree(new_name);
        kfree(new_value);
        return -1;
    }
    env_entries = new_entries;
    env_entries[env_count].name = new_name;
    env_entries[env_count].value = new_value;
    env_count++;
    env_invalidate_environ();
    return 0;
}

static void init_default_environ(void) {
    int i;

    if (env_initialized) return;
    if (env_add("PATH", "/bin:/usr/bin:/sbin:/usr/sbin") < 0) goto failed;
    if (env_add("HOME", "/root") < 0) goto failed;
    if (env_add("SHELL", "/bin/sh") < 0) goto failed;
    if (env_add("USER", "root") < 0) goto failed;
    if (env_add("TERM", "linux") < 0) goto failed;
    if (env_add("PWD", "/") < 0) goto failed;
    env_initialized = 1;
    return;

failed:
    for (i = 0; i < env_count; i++) {
        kfree(env_entries[i].name);
        kfree(env_entries[i].value);
    }
    kfree(env_entries);
    env_entries = NULL;
    env_count = 0;
    env_invalidate_environ();
}

static int find_env(const char *name) {
    int i;

    for (i = 0; i < env_count; i++) {
        if (strcmp(name, env_entries[i].name) == 0) return i;
    }
    return -1;
}

static int sys_getenv(const char *name, char *buf, int bufsize) {
    uint64_t buf_addr;
    char *kname;
    int idx;
    int len;
    int i;

    if (!name) return -EFAULT;
    kname = copy_string_from_user_alloc(name);
    if (!kname) return -EFAULT;
    init_default_environ();
    idx = find_env(kname);
    kfree(kname);
    if (idx < 0) return -ENOENT;

    len = 0;
    while (env_entries[idx].value[len]) len++;
    if (!buf && bufsize == 0) return len + 1;
    if (!buf || bufsize <= 0) return -EFAULT;
    buf_addr = (uint64_t)buf;
    if (buf_addr >= KERNEL_VMA || buf_addr < 0x1000) return -EFAULT;
    if (len + 1 > bufsize) return -ERANGE;

    for (i = 0; i <= len; i++) {
        if (copy_to_user(&buf[i], &env_entries[idx].value[i], 1) != 0) return -EFAULT;
    }
    return len;
}

static int sys_setenv(const char *name, const char *value, int overwrite) {
    int idx;
    char *kname;
    char *kvalue;
    char *new_value;
    int ret;

    if (!name || !value) return -EFAULT;
    kname = copy_string_from_user_alloc(name);
    if (!kname) return -EFAULT;
    if (!*kname || strchr(kname, '=')) {
        kfree(kname);
        return -EINVAL;
    }
    kvalue = copy_string_from_user_alloc(value);
    if (!kvalue) { kfree(kname); return -EFAULT; }
    init_default_environ();
    idx = find_env(kname);
    if (idx >= 0) {
        if (!overwrite) { kfree(kname); kfree(kvalue); return 0; }
        new_value = env_duplicate(kvalue);
        kfree(kname);
        kfree(kvalue);
        if (!new_value) return -ENOMEM;
        kfree(env_entries[idx].value);
        env_entries[idx].value = new_value;
        env_invalidate_environ();
        return 0;
    }

    ret = env_add(kname, kvalue);
    kfree(kname);
    kfree(kvalue);
    return ret < 0 ? -ENOMEM : 0;
}

static int sys_unsetenv(const char *name) {
    int idx;
    char *kname;
    env_entry_t *new_entries;

    if (!name) return -EFAULT;
    kname = copy_string_from_user_alloc(name);
    if (!kname) return -EFAULT;

    if (!*kname || strchr(kname, '=')) {
        kfree(kname);
        return -EINVAL;
    }
    init_default_environ();
    idx = find_env(kname);
    kfree(kname);
    if (idx < 0) return 0;

    kfree(env_entries[idx].name);
    kfree(env_entries[idx].value);
    if (idx + 1 < env_count) {
        memmove(&env_entries[idx], &env_entries[idx + 1],
                (env_count - idx - 1) * sizeof(env_entry_t));
    }
    env_count--;
    if (env_count == 0) {
        kfree(env_entries);
        env_entries = NULL;
    } else {
        new_entries = (env_entry_t *)krealloc(
            env_entries, env_count * sizeof(env_entry_t));
        if (new_entries) env_entries = new_entries;
    }
    env_invalidate_environ();
    return 0;
}

static int sys_clearenv(void) {
    int i;

    for (i = 0; i < env_count; i++) {
        kfree(env_entries[i].name);
        kfree(env_entries[i].value);
    }
    kfree(env_entries);
    env_entries = NULL;
    env_count = 0;
    env_initialized = 1;
    env_invalidate_environ();
    return 0;
}

char **get_environ(void) {
    int i;

    init_default_environ();
    if (!environ_dirty) return environ_ptrs;
    environ_ptrs = (char **)kmalloc((env_count + 1) * sizeof(char *));
    if (!environ_ptrs) return NULL;
    for (i = 0; i < env_count; i++) {
        environ_ptrs[i] = env_entries[i].value;
    }
    environ_ptrs[env_count] = NULL;
    environ_dirty = 0;
    return environ_ptrs;
}

static int sys_getpriority(int which, int who) {
    task_t *target;
    int result;
    int nice;

    if (!current_task || which < 0 || which > 2 || who < 0) return -EINVAL;
    if (!who) {
        if (which == 0) who = current_task->pid;
        if (which == 1) who = current_task->pgid;
        if (which == 2) who = (int)current_task->uid;
    }
    result = -ESRCH;
    lock_scheduler();
    for (target = all_tasks_head; target && task_ptr_valid(target);
         target = target->all_next) {
        if (!target->is_user || target->state == TASK_DEAD) continue;
        if ((which == 0 && target->pid != (pid_t)who) ||
            (which == 1 && target->pgid != (pid_t)who) ||
            (which == 2 && target->uid != (uint64_t)(uint32_t)who)) continue;
        nice = 20 - task_get_nice(target);
        if (nice > result) result = nice;
    }
    unlock_scheduler();
    return result;
}

static int sys_setpriority(int which, int who, int prio) {
    task_t *target;
    int result;

    if (!current_task || which < 0 || which > 2 || who < 0) return -EINVAL;
    if (!who) {
        if (which == 0) who = current_task->pid;
        if (which == 1) who = current_task->pgid;
        if (which == 2) who = (int)current_task->uid;
    }
    if (prio < -20) prio = -20;
    if (prio > 19) prio = 19;
    result = -ESRCH;
    lock_scheduler();
    for (target = all_tasks_head; target && task_ptr_valid(target);
         target = target->all_next) {
        if (!target->is_user || target->state == TASK_DEAD) continue;
        if ((which == 0 && target->pid != (pid_t)who) ||
            (which == 1 && target->pgid != (pid_t)who) ||
            (which == 2 && target->uid != (uint64_t)(uint32_t)who)) continue;
        if (current_task->euid != 0 &&
            current_task->euid != target->uid && current_task->euid != target->euid) {
            result = -EPERM;
        } else if (current_task->euid != 0 && prio < task_get_nice(target)) {
            if (result != -EPERM) result = -EACCES;
        } else {
            task_set_nice(target, prio);
            if (result == -ESRCH) result = 0;
        }
    }
    unlock_scheduler();
    return result;
}

typedef struct {
    int sched_priority;
} kernel_sched_param_t;

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} kernel_sched_timespec_t;

static task_t *sched_target(int pid) {
    if (pid == 0) return current_task;
    return task_find((pid_t)pid);
}

static int sched_may_change(task_t *target, int policy, int priority) {
    if (!current_task || !target) return 0;
    if (target != current_task && current_task->euid != 0 &&
        target->euid != current_task->euid) return 0;
    if ((policy != 0 || priority != 0) && current_task->euid != 0) return 0;
    return 1;
}

static int sys_sched_setparam(int pid, const char *param_ptr, int unused) {
    kernel_sched_param_t param;
    task_t *target;
    int policy;

    (void)unused;
    target = sched_target(pid);
    if (!target) return -ESRCH;
    if (copy_from_user(&param, param_ptr, sizeof(param)) < 0) return -EFAULT;
    policy = task_get_scheduler(target, NULL);
    if (!sched_may_change(target, policy, param.sched_priority)) return -EPERM;
    if (task_set_scheduler(target, policy, param.sched_priority) < 0)
        return -EINVAL;
    return 0;
}

static int sys_sched_getparam(int pid, const char *param_ptr, int unused) {
    kernel_sched_param_t param;
    task_t *target;

    (void)unused;
    target = sched_target(pid);
    if (!target) return -ESRCH;
    task_get_scheduler(target, &param.sched_priority);
    if (copy_to_user((void *)param_ptr, &param, sizeof(param)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_sched_setscheduler(int pid, const char *policy_ptr,
                                  const kernel_sched_param_t *param_address) {
    kernel_sched_param_t param;
    task_t *target;
    int policy;

    policy = (int)(uintptr_t)policy_ptr;
    target = sched_target(pid);
    if (!target) return -ESRCH;
    if (copy_from_user(&param, param_address, sizeof(param)) < 0) return -EFAULT;
    if (!sched_may_change(target, policy, param.sched_priority)) return -EPERM;
    if (task_set_scheduler(target, policy, param.sched_priority) < 0)
        return -EINVAL;
    return 0;
}

static int sys_sched_getscheduler(int pid, const char *unused1, int unused2) {
    task_t *target;

    (void)unused1;
    (void)unused2;
    target = sched_target(pid);
    if (!target) return -ESRCH;
    return task_get_scheduler(target, NULL);
}

static int sys_sched_priority_max(int policy, const char *unused1, int unused2) {
    (void)unused1;
    (void)unused2;
    if (policy == 0) return 0;
    if (policy == 1 || policy == 2) return 99;
    return -EINVAL;
}

static int sys_sched_priority_min(int policy, const char *unused1, int unused2) {
    (void)unused1;
    (void)unused2;
    if (policy == 0) return 0;
    if (policy == 1 || policy == 2) return 1;
    return -EINVAL;
}

static int sys_sched_rr_interval(int pid, const char *interval_ptr, int unused) {
    kernel_sched_timespec_t interval;
    task_t *target;
    uint64_t frequency;

    (void)unused;
    target = sched_target(pid);
    if (!target) return -ESRCH;
    frequency = pit_freq ? pit_freq : 1000;
    interval.tv_sec = 0;
    interval.tv_nsec = (int64_t)(3ULL * 1000000000ULL / frequency);
    if (copy_to_user((void *)interval_ptr, &interval, sizeof(interval)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_posix_openpt(int flags) {
    return pty_open_path("/dev/ptmx", flags);
}

static int sys_grantpt(int fd) {
    int endpoint;

    endpoint = pty_task_endpoint(fd);
    return endpoint >= 0 && pty_grant(endpoint) == 0 ? 0 : -EBADF;
}

static int sys_unlockpt(int fd) {
    int endpoint;

    endpoint = pty_task_endpoint(fd);
    return endpoint >= 0 && pty_unlock(endpoint) == 0 ? 0 : -EBADF;
}

static int sys_ptsname(int fd, char *buf, int buflen) {
    char name[32];
    size_t len;
    int endpoint;

    if (!buf || buflen <= 0) return -EINVAL;
    if ((uint64_t)buf < 0x1000 || (uint64_t)buf >= KERNEL_VMA) return -EFAULT;
    endpoint = pty_task_endpoint(fd);
    if (endpoint < 0 || pty_name(endpoint, name, sizeof(name)) < 0)
        return -ENOTTY;
    len = strlen(name);
    if (len + 1 > (size_t)buflen) return -ERANGE;
    if (copy_to_user(buf, name, len + 1) != 0) return -EFAULT;
    return 0;
}

static int sys_lke_load(const char *pathname) {
#if CONFIG_KERNEL_LKE
    char *path;
    int ret;

    if (!current_task || !creds_has_capability(current_task, 21)) return -EPERM;
    path = copy_string_from_user_alloc(pathname);
    if (!path) return -EFAULT;
    ret = lke_load(path);
    kfree(path);
    return ret;
#else
    (void)pathname;
    return -ENOSYS;
#endif
}

static int sys_lke_unload(const char *name) {
#if CONFIG_KERNEL_LKE
    char *kname;
    int ret;

    if (!current_task || !creds_has_capability(current_task, 21)) return -EPERM;
    kname = copy_string_from_user_alloc(name);
    if (!kname) return -EFAULT;
    ret = lke_unload(kname);
    kfree(kname);
    return ret;
#else
    (void)name;
    return -ENOSYS;
#endif
}

static int sys_lke_list(char *buf, int size) {
#if CONFIG_KERNEL_LKE
    if (size < 0) return -EINVAL;
    if (!buf) return size == 0 ? lke_list(NULL, 0) : -EFAULT;
    if (!user_access_ok(buf, (size_t)size, UACCESS_WRITE)) return -EFAULT;
    user_access_begin();
    size = lke_list(buf, size);
    user_access_end();
    return size;
#else
    (void)buf;
    (void)size;
    return -ENOSYS;
#endif
}

static int sys_getcpu(unsigned int *cpu_ptr, unsigned int *node_ptr,
                       void *cache) {
    unsigned int cpu;
    unsigned int node;

    (void)cache;
    cpu = (unsigned int)smp_processor_id();
    node = 0;
    if (cpu_ptr && copy_to_user(cpu_ptr, &cpu, sizeof(cpu)) < 0)
        return -EFAULT;
    if (node_ptr && copy_to_user(node_ptr, &node, sizeof(node)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_sched_setaffinity(int pid, int len, const char *mask_ptr) {
    uint64_t mask64;
    uint32_t mask;
    uint64_t *words;
    int nwords;
    int ret;
    task_t *target;

    if (len == 4 || len == 8) {
        target = sched_target(pid);
        if (!target) return -ESRCH;
        if (target != current_task && current_task->euid != 0 &&
            target->euid != current_task->euid) return -EPERM;
        if (len == 8) {
            if (copy_from_user(&mask64, mask_ptr, sizeof(mask64)) < 0)
                return -EFAULT;
            if (task_set_cpu_affinity64(target, mask64) < 0) return -EINVAL;
            return 0;
        }
        if (copy_from_user(&mask, mask_ptr, sizeof(mask)) < 0) return -EFAULT;
        if (task_set_cpu_affinity(target, mask) < 0) return -EINVAL;
        return 0;
    }
    if (len <= 8 || (len & 7) || !mask_ptr) return -EINVAL;
    if (cpu_count <= 0) return -EINVAL;
    target = sched_target(pid);
    if (!target) return -ESRCH;
    if (target != current_task && current_task->euid != 0 &&
        target->euid != current_task->euid) return -EPERM;
    words = (uint64_t *)kmalloc((uint64_t)len);
    if (!words) return -ENOMEM;
    if (copy_from_user(words, mask_ptr, (uint64_t)len) < 0) {
        kfree(words);
        return -EFAULT;
    }
    nwords = len / 8;
    ret = task_set_cpu_affinity_mask(target, words, nwords);
    kfree(words);
    if (ret < 0) return -EINVAL;
    return 0;
}

static int sys_sched_getaffinity(int pid, int len, const char *mask_ptr) {
    uint64_t mask64;
    uint32_t mask;
    uint64_t *words;
    int nwords;
    int ret;
    task_t *target;

    if (len < 4 || (uint64_t)len * 8 < (uint64_t)cpu_count) return -EINVAL;
    if (len <= 8) {
        if (len != 4 && len != 8) return -EINVAL;
        target = sched_target(pid);
        if (!target) return -ESRCH;
        if (len >= 8) {
            mask64 = task_get_cpu_affinity64(target);
            if (copy_to_user((void *)mask_ptr, &mask64, sizeof(mask64)) < 0)
                return -EFAULT;
            return 8;
        }
        mask = task_get_cpu_affinity(target);
        if (copy_to_user((void *)mask_ptr, &mask, sizeof(mask)) < 0)
            return -EFAULT;
        return 4;
    }
    if ((len & 7) || !mask_ptr) return -EINVAL;
    if (cpu_count <= 0) return -EINVAL;
    target = sched_target(pid);
    if (!target) return -ESRCH;
    words = (uint64_t *)kmalloc((uint64_t)len);
    if (!words) return -ENOMEM;
    nwords = len / 8;
    ret = task_get_cpu_affinity_mask(target, words, nwords);
    if (ret < 0) {
        kfree(words);
        return -EINVAL;
    }
    if (copy_to_user((void *)mask_ptr, words, (uint64_t)len) < 0) {
        kfree(words);
        return -EFAULT;
    }
    kfree(words);
    return len;
}

static int hostname_set(char *dst, const char *src, size_t len) {
    char name[64];

    if (len > sizeof(name)) return -EINVAL;
    if (!current_task || !creds_has_capability(current_task, 21))
        return -EPERM;
    if (len && copy_from_user(name, src, len) < 0) return -EFAULT;
    spin_lock(&hostname_lock);
    memcpy(dst, name, len);
    dst[len] = '\0';
    spin_unlock(&hostname_lock);
    return 0;
}

static int hostname_get(char *dst, const char *src, size_t len) {
    char name[65];
    size_t have;
    size_t copy;

    if (!dst || len == 0) return -EINVAL;
    spin_lock(&hostname_lock);
    have = strlen(src) + 1;
    copy = have < len ? have : len;
    memcpy(name, src, copy);
    spin_unlock(&hostname_lock);
    if (copy_to_user(dst, name, copy) < 0) return -EFAULT;
    return 0;
}

static int sys_sethostname(const char *name, size_t len) {
    return hostname_set(kern_hostname, name, len);
}

static int sys_gethostname(char *name, size_t len) {
    return hostname_get(name, kern_hostname, len);
}

static int sys_setdomainname(const char *name, size_t len) {
    return hostname_set(kern_domainname, name, len);
}

static int sys_getdomainname(char *name, size_t len) {
    return hostname_get(name, kern_domainname, len);
}

static int sys_syslog(int type, char *buf, int len) {
    char chunk[1024];
    int total;
    int done;
    int want;
    int piece;

    if (type >= 2 && (!current_task || !creds_has_capability(current_task, 34)))
        return -EPERM;
    if (type == 9 || type == 10) {
        total = klog_snapshot(NULL, 0);
        return total < 0 ? 0 : total;
    }
    if (type == 0 || type == 1) return 0;
    if (type == 5) return klog_clear();
    if (type == 6 || type == 7) return klog_syslog_console(type, 0);
    if (type == 8) {
        if (len < 1 || len > 8) return -EINVAL;
        return klog_syslog_console(type, len);
    }
    if (type != 2 && type != 3 && type != 4) return -EINVAL;
    total = klog_snapshot(NULL, 0);
    if (total <= 0) return 0;
    if (!buf || len <= 0) return -EINVAL;
    want = total < len ? total : len;
    done = 0;
    while (done < want) {
        piece = want - done;
        if (piece > (int)sizeof(chunk)) piece = sizeof(chunk);
        piece = klog_snapshot_range(chunk, done, piece);
        if (piece <= 0) break;
        if (copy_to_user(buf + done, chunk, (size_t)piece) < 0)
            return -EFAULT;
        done += piece;
    }
    if (type == 4) klog_clear();
    return done;
}

struct tms {
    long tms_utime;
    long tms_stime;
    long tms_cutime;
    long tms_cstime;
};

static int64_t sys_times(struct tms *buf) {
    struct tms value;
    task_usage_t usage;
    uint64_t frequency;

    memset(&value, 0, sizeof(value));
    frequency = pit_freq ? pit_freq : 1000;
    if (current_task && task_get_usage(0, 0, 0, &usage) == 0) {
        value.tms_utime = (long)(usage.utime * 100 / frequency);
        value.tms_stime = (long)(usage.stime * 100 / frequency);
    }
    if (current_task && task_get_usage(0, 0, 1, &usage) == 0) {
        value.tms_cutime = (long)(usage.utime * 100 / frequency);
        value.tms_cstime = (long)(usage.stime * 100 / frequency);
    }
    if (buf && copy_to_user(buf, &value, sizeof(value)) < 0)
        return -EFAULT;
    return (int64_t)(tick_count * 100 / frequency);
}

#define MEMBARRIER_CMD_QUERY 0
#define MEMBARRIER_CMD_GLOBAL 1

static int sys_membarrier(int cmd, unsigned int flags) {
    if (flags != 0) return -EINVAL;
    if (cmd == MEMBARRIER_CMD_QUERY)
        return MEMBARRIER_CMD_GLOBAL;
    if (cmd == MEMBARRIER_CMD_GLOBAL) {
        __sync_synchronize();
        return smp_tlb_flush_all_sync() ? -EAGAIN : 0;
    }
    return -EINVAL;
}

typedef struct posix_timer_node {
    struct posix_timer_node *next;
    uint64_t expiry;
    uint64_t interval;
    uint64_t value;
    int id;
    int clock;
    int active_clock;
    int overrun;
    int signo;
    pid_t tid;
} posix_timer_node_t;

typedef struct {
    uint64_t value;
    int signo;
    int notify;
    pid_t tid;
} timer_sigevent_t;

typedef struct {
    struct kernel_timespec interval;
    struct kernel_timespec value;
} timer_spec_t;

static unsigned int posix_timer_seq = 1;

static task_t *timer_owner(void) {
    return current_task && current_task->thread ? task_find(getpid()) : current_task;
}

static uint64_t posix_clock_now(task_t *task, int clock, int *valid) {
    task_usage_t usage;
    uint64_t ns;
    uint64_t ticks;
    uint64_t frequency;
    pid_t pid;
    int thread;
    int mode;

    *valid = 1;
    if (clock == 0 || clock == 1 || clock == 7) {
        if (timekeeping_get_ns(clock, &ns) < 0) {
            *valid = 0;
            return 0;
        }
        return ns;
    }
    pid = task->pid;
    thread = 0;
    mode = 2;
    if (clock < 0) {
        pid = ~(clock >> 3);
        thread = (clock & 4) != 0;
        mode = clock & 3;
        if (!pid) pid = thread ? task->pid : task->thread ? task->ppid : task->pid;
    }
    if ((clock >= 0 && clock != 2 && clock != 3) || mode == 3 ||
        task_get_usage(pid, thread, 0, &usage) < 0) {
        *valid = 0;
        return 0;
    }
    ticks = usage.utime + (mode == 1 ? 0 : usage.stime);
    frequency = pit_freq ? pit_freq : 1000;
    return ticks / frequency * 1000000000ULL +
           ticks % frequency * 1000000000ULL / frequency;
}

static posix_timer_node_t *posix_timer_find(task_t *task, int id) {
    task_ext_t *ext;
    posix_timer_node_t *timer;

    ext = task_ext_get(task, 0);
    for (timer = ext ? ext->posix_timers : NULL; timer; timer = timer->next) {
        if (timer->id == id) return timer;
    }
    return NULL;
}

void posix_timers_release_task(task_t *task) {
    task_ext_t *ext;
    posix_timer_node_t *timer;
    posix_timer_node_t *next;

    if (!task) return;
    lock_scheduler();
    ext = task_ext_get(task, 0);
    timer = ext ? ext->posix_timers : NULL;
    if (ext) ext->posix_timers = NULL;
    unlock_scheduler();
    while (timer) {
        next = timer->next;
        kfree(timer);
        timer = next;
    }
}

static int posix_timer_create(int clock, const timer_sigevent_t *notification,
                              int *user_id) {
    task_t *owner;
    task_t *target;
    task_ext_t *ext;
    posix_timer_node_t *timer;
    timer_sigevent_t event;
    int valid;
    int id;

    if (!current_task) return -ESRCH;
    memset(&event, 0, sizeof(event));
    event.signo = 14;
    if (notification && copy_from_user(&event, notification, sizeof(event)) < 0)
        return -EFAULT;
    if (event.notify != 0 && event.notify != 1 && event.notify != 4) return -EINVAL;
    if (event.notify != 1 && (event.signo <= 0 || event.signo >= 65 ||
        event.signo == 9 || event.signo == 19)) return -EINVAL;
    if (user_id) {
        if (!user_access_ok(user_id, sizeof(id), UACCESS_WRITE)) return -EFAULT;
        user_access_end();
    }
    if (clock == 3) clock = (int)((~(uint32_t)current_task->pid << 3) | 6u);
    timer = kmalloc(sizeof(*timer));
    if (!timer) return -ENOMEM;
    memset(timer, 0, sizeof(*timer));
    lock_scheduler();
    owner = timer_owner();
    posix_clock_now(owner, clock, &valid);
    target = event.notify == 4 ? task_find(event.tid) : owner;
    if (!valid || !target || target->state == TASK_DEAD ||
        (target->thread ? target->ppid : target->pid) != owner->pid) {
        unlock_scheduler();
        kfree(timer);
        return -EINVAL;
    }
    ext = task_ext_get(owner, 1);
    if (!ext || posix_timer_seq > INT32_MAX) {
        unlock_scheduler();
        kfree(timer);
        return -EAGAIN;
    }
    id = (int)posix_timer_seq++;
    if (user_id && copy_to_user_nofault(user_id, &id, sizeof(id)) < 0) {
        unlock_scheduler();
        kfree(timer);
        return -EFAULT;
    }
    timer->id = id;
    timer->clock = clock;
    timer->active_clock = clock;
    timer->tid = event.notify == 4 ? event.tid : 0;
    timer->signo = event.notify == 1 ? 0 : event.signo;
    timer->value = notification ? event.value : (uint64_t)id;
    timer->next = ext->posix_timers;
    ext->posix_timers = timer;
    unlock_scheduler();
    return id;
}

static int sys_timer_create_abi(int clock, const timer_sigevent_t *event, int *id) {
    int result;

    if (!id) return -EFAULT;
    result = posix_timer_create(clock, event, id);
    return result < 0 ? result : 0;
}

static int sys_timer_create(int unused, const char *unused2, int unused3) {
    (void)unused; (void)unused2; (void)unused3;
    return posix_timer_create(1, NULL, NULL);
}

static uint64_t timer_spec_ns(const struct kernel_timespec *time) {
    if (time->tv_sec < 0 || time->tv_nsec < 0 || time->tv_nsec >= 1000000000L ||
        (uint64_t)time->tv_sec > (UINT64_MAX - time->tv_nsec) / 1000000000ULL)
        return UINT64_MAX;
    return (uint64_t)time->tv_sec * 1000000000ULL + time->tv_nsec;
}

static uint64_t posix_timer_left(task_t *owner, posix_timer_node_t *timer) {
    uint64_t now;
    int valid;

    if (!timer->expiry) return 0;
    now = posix_clock_now(owner, timer->active_clock, &valid);
    return valid && now < timer->expiry ? timer->expiry - now : 0;
}

static void posix_timer_value(task_t *owner, posix_timer_node_t *timer,
                              timer_spec_t *value) {
    uint64_t remaining;

    remaining = posix_timer_left(owner, timer);
    value->value.tv_sec = remaining / 1000000000ULL;
    value->value.tv_nsec = remaining % 1000000000ULL;
    value->interval.tv_sec = timer->interval / 1000000000ULL;
    value->interval.tv_nsec = timer->interval % 1000000000ULL;
}

static int posix_timer_set(int id, int absolute, uint64_t expiry, uint64_t interval,
                           timer_spec_t *old) {
    task_t *owner;
    posix_timer_node_t *timer;
    timer_spec_t previous;
    uint64_t now;
    int clock;
    int valid;

    lock_scheduler();
    owner = timer_owner();
    timer = posix_timer_find(owner, id);
    if (!timer) {
        unlock_scheduler();
        return -EINVAL;
    }
    clock = !absolute && timer->clock == 0 ? 1 : timer->clock;
    now = posix_clock_now(owner, clock, &valid);
    if (!valid || (!absolute && expiry > UINT64_MAX - now)) {
        unlock_scheduler();
        return -EINVAL;
    }
    if (old) {
        posix_timer_value(owner, timer, &previous);
        if (copy_to_user_nofault(old, &previous, sizeof(previous)) < 0) {
            unlock_scheduler();
            return -EFAULT;
        }
    }
    timer->active_clock = clock;
    timer->expiry = !absolute && expiry ? now + expiry : expiry;
    timer->interval = interval;
    if (expiry) timer_earliest_update(tick_count ? tick_count : 1);
    unlock_scheduler();
    return 0;
}

static int sys_timer_settime_abi(int id, int flags, const timer_spec_t *value,
                                 timer_spec_t *old) {
    timer_spec_t requested;
    uint64_t expiry;
    uint64_t interval;

    if (flags & ~1) return -EINVAL;
    if (copy_from_user(&requested, value, sizeof(requested)) < 0) return -EFAULT;
    expiry = timer_spec_ns(&requested.value);
    interval = timer_spec_ns(&requested.interval);
    if (expiry == UINT64_MAX || interval == UINT64_MAX) return -EINVAL;
    if (old) {
        if (!user_access_ok(old, sizeof(*old), UACCESS_WRITE)) return -EFAULT;
        user_access_end();
    }
    return posix_timer_set(id, flags, expiry, interval, old);
}

static int sys_timer_settime(int id, const char *ms_ptr, int interval_ms) {
    uint64_t ms;

    ms = (uint64_t)(uintptr_t)ms_ptr;
    if (ms > UINT64_MAX / 1000000ULL || interval_ms < 0) return -EINVAL;
    return posix_timer_set(id, 0, ms * 1000000ULL,
                           (uint64_t)interval_ms * 1000000ULL, NULL);
}

static int posix_timer_get(int id, timer_spec_t *value) {
    task_t *owner;
    posix_timer_node_t *timer;

    lock_scheduler();
    owner = timer_owner();
    timer = posix_timer_find(owner, id);
    if (timer) posix_timer_value(owner, timer, value);
    unlock_scheduler();
    return timer ? 0 : -EINVAL;
}

static int sys_timer_gettime_abi(int id, timer_spec_t *value) {
    timer_spec_t current;
    int result;

    result = posix_timer_get(id, &current);
    if (result < 0) return result;
    return copy_to_user(value, &current, sizeof(current)) < 0 ? -EFAULT : 0;
}

static int sys_timer_gettime(int id, const char *ms_ptr, int unused) {
    timer_spec_t current;
    uint64_t left[2];
    int result;

    (void)unused;
    result = posix_timer_get(id, &current);
    if (result < 0) return result;
    left[0] = timer_spec_ns(&current.value) / 1000000ULL;
    left[1] = timer_spec_ns(&current.interval) / 1000000ULL;
    return copy_to_user((void *)ms_ptr, left, sizeof(left)) < 0 ? -EFAULT : 0;
}

static int sys_timer_getoverrun(int id, const char *unused2, int unused3) {
    posix_timer_node_t *timer;
    int result;

    (void)unused2; (void)unused3;
    lock_scheduler();
    timer = posix_timer_find(timer_owner(), id);
    result = timer ? timer->overrun : -EINVAL;
    unlock_scheduler();
    return result;
}

void task_timer_signal_delivered(int id, int overrun) {
    posix_timer_node_t *timer;

    lock_scheduler();
    timer = posix_timer_find(timer_owner(), id);
    if (timer) timer->overrun = overrun;
    unlock_scheduler();
}

static task_t *timer_signal_target(task_t *owner, int signo) {
    task_t *task;
    task_t *fallback;
    uint64_t bit;

    bit = 1ULL << (signo - 1);
    fallback = owner->state != TASK_DEAD ? owner : NULL;
    for (task = all_tasks_head; task && task_ptr_valid(task); task = task->all_next) {
        if (task->state == TASK_DEAD ||
            (task->thread ? task->ppid : task->pid) != owner->pid) continue;
        if (!(signal_blocked_mask(task) & bit)) return task;
        if (!fallback) fallback = task;
    }
    return fallback;
}

static uint64_t posix_timers_check(task_t *task, uint64_t now) {
    task_ext_t *ext;
    posix_timer_node_t *timer;
    task_t *target;
    uint64_t clock_now;
    uint64_t missed;
    uint64_t delay;
    uint64_t hint;
    uint64_t next;
    uint64_t freq;
    int valid;

    next = 0;
    freq = pit_freq ? pit_freq : 1000;
    ext = task_ext_get(task, 0);
    for (timer = ext ? ext->posix_timers : NULL; timer; timer = timer->next) {
        if (!timer->expiry) continue;
        clock_now = posix_clock_now(task, timer->active_clock, &valid);
        if (!valid) {
            timer->expiry = 0;
            continue;
        }
        if (clock_now >= timer->expiry) {
            missed = 0;
            if (timer->interval) {
                missed = (clock_now - timer->expiry) / timer->interval;
                delay = timer->interval - (clock_now - timer->expiry) % timer->interval;
                timer->expiry = itimer_deadline(clock_now, delay);
            } else {
                timer->expiry = 0;
            }
            if (timer->signo) {
                target = timer->tid ? task_find(timer->tid) :
                         timer_signal_target(task, timer->signo);
                if (target && target->state != TASK_DEAD)
                    signal_notify_timer(target, timer->signo, timer->id, timer->value,
                                        missed > INT32_MAX ? INT32_MAX : (int)missed);
            }
        }
        if (!timer->expiry) continue;
        delay = timer->expiry - clock_now;
        hint = delay / 1000000000ULL * freq +
            ((delay % 1000000000ULL) * freq + 999999999ULL) / 1000000000ULL;
        hint = itimer_deadline(now, hint ? hint : 1);
        if (!next || hint < next) next = hint;
    }
    return next;
}

void task_timers_realtime_changed(void) {
    if (timer_earliest_tick) timer_earliest_update(tick_count ? tick_count : 1);
}

static int sys_timer_delete(int id, const char *unused2, int unused3) {
    posix_timer_node_t **link;
    posix_timer_node_t *timer;
    task_ext_t *ext;

    (void)unused2; (void)unused3;
    lock_scheduler();
    ext = task_ext_get(timer_owner(), 0);
    if (ext) {
        link = (posix_timer_node_t **)&ext->posix_timers;
        while ((timer = *link)) {
            if (timer->id == id) {
                *link = timer->next;
                unlock_scheduler();
                kfree(timer);
                return 0;
            }
            link = &timer->next;
        }
    }
    unlock_scheduler();
    return -EINVAL;
}

typedef struct mq_msg {
    uint8_t *data;
    uint64_t len;
    unsigned prio;
    struct mq_msg *next;
} mq_msg_t;

typedef struct mq_entry {
    char *name;
    mq_msg_t *head;
    mq_msg_t *tail;
    struct mq_entry *next;
} mq_entry_t;

static mq_entry_t *mq_list = NULL;

static mq_entry_t *mq_find(const char *name) {
    mq_entry_t *e = mq_list;
    while (e) {
        if (name && e->name && strcmp(e->name, name) == 0) return e;
        e = e->next;
    }
    return NULL;
}

static int sys_mq_open(const char *name_ptr, const char *unused2, int unused3) {
    char tmp[65];
    mq_entry_t *e;
    size_t n;
    size_t length;
    (void)unused2; (void)unused3;
    if (!name_ptr) return -EFAULT;
    if (strnlen_user(name_ptr, sizeof(tmp), &length) != 0) return -EFAULT;
    if (length >= sizeof(tmp)) return -ENAMETOOLONG;
    if (copy_from_user(tmp, name_ptr, length + 1) != 0) return -EFAULT;
    e = mq_find(tmp);
    if (e) return 0;
    e = (mq_entry_t *)kmalloc(sizeof(mq_entry_t));
    if (!e) return -ENOMEM;
    n = strlen(tmp) + 1;
    e->name = (char *)kmalloc(n);
    if (!e->name) { kfree(e); return -ENOMEM; }
    memcpy(e->name, tmp, n);
    e->head = NULL;
    e->tail = NULL;
    e->next = mq_list;
    mq_list = e;
    return 0;
}

static int sys_mq_send(const char *name_ptr, const char *buf_ptr, int len) {
    mq_entry_t *e;
    mq_msg_t *m;
    char tmp[65];
    uint8_t *d;
    size_t length;
    if (!name_ptr || !buf_ptr || len <= 0) return -EINVAL;
    if (strnlen_user(name_ptr, sizeof(tmp), &length) != 0) return -EFAULT;
    if (length >= sizeof(tmp)) return -ENAMETOOLONG;
    if (copy_from_user(tmp, name_ptr, length + 1) != 0) return -EFAULT;
    e = mq_find(tmp);
    if (!e) return -ENOENT;
    d = (uint8_t *)kmalloc((size_t)len);
    if (!d) return -ENOMEM;
    if (copy_from_user(d, buf_ptr, (size_t)len) != 0) { kfree(d); return -EFAULT; }
    m = (mq_msg_t *)kmalloc(sizeof(mq_msg_t));
    if (!m) { kfree(d); return -ENOMEM; }
    m->data = d;
    m->len = (uint64_t)len;
    m->prio = 0;
    m->next = NULL;
    if (e->tail) e->tail->next = m;
    else e->head = m;
    e->tail = m;
    return len;
}

static int sys_mq_receive(const char *name_ptr, const char *buf_ptr, int buflen) {
    mq_entry_t *e;
    mq_msg_t *m;
    char tmp[65];
    uint64_t n;
    size_t length;
    if (!name_ptr || !buf_ptr || buflen <= 0) return -EINVAL;
    if (strnlen_user(name_ptr, sizeof(tmp), &length) != 0) return -EFAULT;
    if (length >= sizeof(tmp)) return -ENAMETOOLONG;
    if (copy_from_user(tmp, name_ptr, length + 1) != 0) return -EFAULT;
    e = mq_find(tmp);
    if (!e || !e->head) return -EAGAIN;
    m = e->head;
    e->head = m->next;
    if (!e->head) e->tail = NULL;
    n = m->len < (uint64_t)buflen ? m->len : (uint64_t)buflen;
    if (copy_to_user((void *)buf_ptr, m->data, (size_t)n) != 0) {
        kfree(m->data);
        kfree(m);
        return -EFAULT;
    }
    kfree(m->data);
    kfree(m);
    return (int)n;
}

typedef struct sem_seg {
    int key;
    int *vals;
    int n;
    struct sem_seg *next;
} sem_seg_t;

static sem_seg_t *sem_list = NULL;

static int sys_semget(int key, const char *nsem_ptr, int flag) {
    int nsem = (int)(uintptr_t)nsem_ptr;
    sem_seg_t *s;
    (void)flag;
    if (nsem <= 0) return -EINVAL;
    for (s = sem_list; s; s = s->next) {
        if (s->key == key) return key;
    }
    s = (sem_seg_t *)kmalloc(sizeof(sem_seg_t));
    if (!s) return -ENOMEM;
    s->vals = (int *)kmalloc(sizeof(int) * (size_t)nsem);
    if (!s->vals) { kfree(s); return -ENOMEM; }
    memset(s->vals, 0, sizeof(int) * (size_t)nsem);
    s->key = key;
    s->n = nsem;
    s->next = sem_list;
    sem_list = s;
    return key;
}

typedef struct msg_node {
    uint8_t *data;
    uint64_t len;
    long type;
    struct msg_node *next;
} msg_node_t;

typedef struct msg_seg {
    int key;
    msg_node_t *head;
    msg_node_t *tail;
    struct msg_seg *next;
} msg_seg_t;

static msg_seg_t *msg_list = NULL;

static int sys_msgget(int key, const char *unused2, int unused3) {
    msg_seg_t *s;
    (void)unused2; (void)unused3;
    for (s = msg_list; s; s = s->next) {
        if (s->key == key) return key;
    }
    s = (msg_seg_t *)kmalloc(sizeof(msg_seg_t));
    if (!s) return -ENOMEM;
    memset(s, 0, sizeof(*s));
    s->key = key;
    s->next = msg_list;
    msg_list = s;
    return key;
}

static uint64_t ns_seq = 1;

static int sys_unshare(int flags, const char *unused2, int unused3) {
    (void)unused2; (void)unused3;
    if (!current_task) return -ESRCH;
    if (flags & CLONE_NEWNS) {
        if (vfs_unshare_ns(current_task) != 0) return -ENOMEM;
    }
    current_task->ns_id = ns_seq++;
    return 0;
}

static int sys_seccomp(int op, int flags, const void *prog) {
    if (!current_task) return -ESRCH;
    if (op == 0) return 0;
    if (op != 1) return -EINVAL;
    if (flags != 0) return -EINVAL;
    if (!creds_get_no_new_privs(current_task) &&
        !creds_has_capability(current_task, 21)) return -EPERM;
    return seccomp_install(current_task, prog);
}

static void splice_release_end(task_fd_t *entry) {
    if (!entry->in_use) return;
    if (FD_TYPE_IS_PIPE(entry->type))
        pipe_release_reference(entry->private_data, entry->type);
    if (entry->type == FD_TYPE_SOCKET)
        socket_release_task_fd(entry);
    if (entry->type == FD_TYPE_FILE) {
        if (task_fd_position_release(entry))
            file_flock_release(entry->identity, entry->node);
        vfs_close(entry->node);
    }
}

static int splice_hold_end(int fd, task_fd_t *held, int output) {
    task_fd_t *entry;
    int locked;
    int result;

    locked = task_fd_lock(current_task);
    entry = task_fd_get(current_task, fd);
    result = -EBADF;
    if (entry && entry->type != (output ? FD_TYPE_PIPE_R : FD_TYPE_PIPE_W) &&
        (entry->type == FD_TYPE_SOCKET ||
         (entry->flags & 3) != (output ? VFS_O_RDONLY : VFS_O_WRONLY))) {
        *held = *entry;
        result = 0;
        if (FD_TYPE_IS_PIPE(entry->type)) {
            pipe_retain_reference(entry->private_data, entry->type);
        } else if (entry->type == FD_TYPE_SOCKET) {
            socket_retain_task_fd(held);
        } else if (entry->type == FD_TYPE_FILE) {
            result = task_fd_position_share(entry, held) < 0 ? -ENOMEM : 0;
            if (!result) vfs_open(entry->node, 0);
        }
        if (result) held->in_use = 0;
    }
    task_fd_unlock(locked);
    return result;
}

static int splice_copy(int fd_in, int64_t *off_in, int fd_out,
                       int64_t *off_out, size_t len, unsigned int flags, int consume) {
    task_fd_t in __attribute__((cleanup(splice_release_end))) = {0};
    task_fd_t out __attribute__((cleanup(splice_release_end))) = {0};
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    pipe_t *in_pipe;
    pipe_t *out_pipe;
    vfs_node_t *node;
    task_fd_t *file;
    int64_t *offset;
    int64_t pos;
    int64_t got;
    int64_t put;
    int result;
    int nonblock;
    int socket_output;
    size_t count;
    uint8_t buffer[4096];

    if (flags & ~15u) return -EINVAL;
    if (!current_task) return -ESRCH;
    if (!len) return 0;
    result = splice_hold_end(fd_in, &in, 0);
    if (result < 0) return result;
    result = splice_hold_end(fd_out, &out, 1);
    if (result < 0) return result;
    in_pipe = FD_TYPE_IS_PIPE(in.type) ? in.private_data : NULL;
    out_pipe = FD_TYPE_IS_PIPE(out.type) ? out.private_data : NULL;
    if ((in_pipe && off_in) || (out_pipe && off_out)) return -ESPIPE;
    nonblock = (flags & 2) ||
               ((task_fd_status_flags(&in) | task_fd_status_flags(&out)) & VFS_O_NONBLOCK);
    if (in_pipe && out_pipe) {
        if (in_pipe == out_pipe) return -EINVAL;
        result = syscall_pipe_transfer(in_pipe, out_pipe, len, nonblock, consume);
        if (result == -EPIPE) deliver_signal_to_task(current_task, 13);
        return result;
    }
    if (!consume || (!in_pipe && !out_pipe)) return -EINVAL;
    file = in_pipe ? &out : &in;
    socket_output = in_pipe && out.type == FD_TYPE_SOCKET;
    if (socket_output && off_out) return -ESPIPE;
    if (!socket_output && (file->type != FD_TYPE_FILE || !file->node)) return -EINVAL;
    if (in_pipe && task_fd_status_flags(&out) & VFS_O_APPEND) return -EINVAL;
    offset = in_pipe ? off_out : off_in;
    node = file->node;
    if (node && VFS_GET_TYPE(node->flags) != VFS_FILE) return -EINVAL;
    if (in_pipe && node && vfs_get_mount_flags_for_node(node) & VFS_MS_RDONLY)
        return -EROFS;
    if (node && vfs_check_perm(node, in_pipe ? VFS_PERM_WRITE : VFS_PERM_READ) < 0)
        return -EACCES;
    task_fd_io_begin(&io, offset || socket_output ? NULL : file, NULL);
    pos = socket_output ? 0 : (int64_t)task_fd_position_get(file);
    if (offset) {
        if (copy_from_user(&pos, offset, sizeof(pos)) < 0 ||
            !user_access_ok(offset, sizeof(pos), UACCESS_WRITE)) return -EFAULT;
        user_access_end();
    }
    if (pos < 0) return -EINVAL;
    count = len < sizeof(buffer) ? len : sizeof(buffer);
    if ((uint64_t)pos > INT64_MAX - count) return -EOVERFLOW;
    got = in_pipe ? syscall_pipe_peek_kernel(in_pipe, buffer, count, nonblock) :
          (int64_t)vfs_read(node, (uint64_t)pos, count, buffer);
    if (got <= 0) return (int)got;
    if ((uint64_t)got > count) got = count;
    if (out_pipe) {
        put = syscall_pipe_write_kernel(out_pipe, buffer, (size_t)got, 0, nonblock);
    } else if (socket_output) {
        put = socket_write_entry(&out, buffer, (int)got, nonblock);
    } else {
        put = (int64_t)vfs_write(node, (uint64_t)pos, (uint64_t)got, buffer);
    }
    if (put > got) put = -EIO;
    if (in_pipe) syscall_pipe_finish_read(in_pipe, put > 0 ? (size_t)put : 0);
    if (put == -EPIPE) deliver_signal_to_task(current_task, 13);
    if (put <= 0) return put < 0 ? (int)put : -EIO;
    pos += put;
    if (offset) {
        if (copy_to_user(offset, &pos, sizeof(pos)) < 0) return -EFAULT;
    } else if (!socket_output) {
        task_fd_position_set(file, (uint64_t)pos);
    }
    return (int)put;
}

static int sys_splice(int fd_in, int64_t *off_in, int fd_out,
                      int64_t *off_out, size_t len, unsigned int flags) {
    return splice_copy(fd_in, off_in, fd_out, off_out, len, flags, 1);
}

static int sys_tee(int fd_in, int fd_out, size_t len, unsigned int flags) {
    return splice_copy(fd_in, NULL, fd_out, NULL, len, flags, 0);
}

static int sys_vring_path_rule(int minor, const char *range_ptr, int perms) {
    uint64_t *range = (uint64_t *)(uintptr_t)range_ptr;
    uint64_t r[2];
    if (minor <= 0 || minor > 255) return -EINVAL;
    if (!range) return -EFAULT;
    if (copy_from_user(r, range, sizeof(r)) != 0) return -EFAULT;
    if (r[0] >= r[1] || perms == 0) return -EINVAL;
    return vring_add_region((uint8_t)minor, r[0], r[1], (uint8_t)perms);
}

static int sys_ktls_tx(int sockfd, const char *unused2, int unused3) {
    (void)sockfd; (void)unused2; (void)unused3;
    return -EOPNOTSUPP;
}

void syscalls_misc_init(void) {
    init_default_environ();
    
    syscall_table_set(SYSCALL_UNAME, (void *)(sys_uname));
    syscall_table_set(SYSCALL_SYSINFO, (void *)(sys_sysinfo));
    syscall_table_set(SYSCALL_SYSLOG, (void *)(sys_syslog));
    syscall_table_set(SYSCALL_SETHOSTNAME, (void *)(sys_sethostname));
    syscall_table_set(SYSCALL_GETHOSTNAME, (void *)(sys_gethostname));
    syscall_table_set(SYSCALL_SETDOMAINNAME, (void *)(sys_setdomainname));
    syscall_table_set(SYSCALL_GETDOMAINNAME, (void *)(sys_getdomainname));
    syscall_table_set(SYSCALL_TIMES, (void *)(sys_times));
    syscall_table_set(SYSCALL_MEMBARRIER, (void *)(sys_membarrier));
    syscall_table_set(SYSCALL_GETRLIMIT, (void *)(sys_getrlimit));
    syscall_table_set(SYSCALL_SETRLIMIT, (void *)(sys_setrlimit));
    syscall_table_set(SYSCALL_GETRUSAGE, (void *)(sys_getrusage));
    syscall_table_set(SYSCALL_PRLIMIT64, (void *)(sys_prlimit64));
    syscall_table_set(SYSCALL_GETRANDOM, (void *)(sys_getrandom));
    syscall_table_set(SYSCALL_PRCTL, (void *)(sys_prctl));
    syscall_table_set(SYSCALL_ARCH_PRCTL, (void *)(sys_arch_prctl));
    syscall_table_set(SYSCALL_SET_TID_ADDRESS, (void *)(sys_set_tid_address));
    syscall_table_set(SYSCALL_SETITIMER, (void *)(sys_setitimer));
    syscall_table_set(SYSCALL_GETITIMER, (void *)(sys_getitimer));
    syscall_table_set(SYSCALL_ALARM, (void *)(sys_alarm));
    syscall_table_set(SYSCALL_NANOSLEEP, (void *)(sys_nanosleep));
    syscall_table_set(SYSCALL_CHMOD, (void *)(sys_chmod));
    syscall_table_set(SYSCALL_CHOWN, (void *)(sys_chown));
    syscall_table_set(SYSCALL_LCHOWN, (void *)(sys_lchown));
    syscall_table_set(SYSCALL_SETENV, (void *)(sys_setenv));
    syscall_table_set(SYSCALL_GETENV, (void *)(sys_getenv));
    syscall_table_set(SYSCALL_UNSETENV, (void *)(sys_unsetenv));
    syscall_table_set(SYSCALL_CLEARENV, (void *)(sys_clearenv));
    syscall_table_set(SYSCALL_POSIX_OPENPT, (void *)(sys_posix_openpt));
    syscall_table_set(SYSCALL_GRANTPT, (void *)(sys_grantpt));
    syscall_table_set(SYSCALL_UNLOCKPT, (void *)(sys_unlockpt));
    syscall_table_set(SYSCALL_PTSNAME, (void *)(sys_ptsname));
    syscall_table_set(SYSCALL_GETPRIORITY, (void *)(sys_getpriority));
    syscall_table_set(SYSCALL_SETPRIORITY, (void *)(sys_setpriority));
    syscall_table_set(SYSCALL_SCHED_SETPARAM, (void *)(sys_sched_setparam));
    syscall_table_set(SYSCALL_SCHED_GETPARAM, (void *)(sys_sched_getparam));
    syscall_table_set(SYSCALL_SCHED_SETSCHEDULER, (void *)(sys_sched_setscheduler));
    syscall_table_set(SYSCALL_SCHED_GETSCHEDULER, (void *)(sys_sched_getscheduler));
    syscall_table_set(SYSCALL_SCHED_GET_PRIORITY_MAX, (void *)(sys_sched_priority_max));
    syscall_table_set(SYSCALL_SCHED_GET_PRIORITY_MIN, (void *)(sys_sched_priority_min));
    syscall_table_set(SYSCALL_SCHED_RR_GET_INTERVAL, (void *)(sys_sched_rr_interval));
    syscall_table_set(SYSCALL_SCHED_SETAFFINITY, (void *)(sys_sched_setaffinity));
    syscall_table_set(SYSCALL_SCHED_GETAFFINITY, (void *)(sys_sched_getaffinity));
    syscall_table_set(SYSCALL_GETCPU, (void *)(sys_getcpu));
    syscall_table_set(SYSCALL_LKE_LOAD, (void *)(sys_lke_load));
    syscall_table_set(SYSCALL_LKE_UNLOAD, (void *)(sys_lke_unload));
    syscall_table_set(SYSCALL_LKE_LIST, (void *)(sys_lke_list));
    syscall_table_set(SYSCALL_TIMER_CREATE_ABI, (void *)(sys_timer_create_abi));
    syscall_table_set(SYSCALL_TIMER_SETTIME_ABI, (void *)(sys_timer_settime_abi));
    syscall_table_set(SYSCALL_TIMER_GETTIME_ABI, (void *)(sys_timer_gettime_abi));
    syscall_table_set(SYSCALL_TIMER_GETOVERRUN_ABI, (void *)(sys_timer_getoverrun));
    syscall_table_set(SYSCALL_TIMER_DELETE_ABI, (void *)(sys_timer_delete));
    syscall_table_set(SYSCALL_TIMER_CREATE, (void *)(sys_timer_create));
    syscall_table_set(SYSCALL_TIMER_SETTIME, (void *)(sys_timer_settime));
    syscall_table_set(SYSCALL_TIMER_DELETE, (void *)(sys_timer_delete));
    syscall_table_set(SYSCALL_TIMER_GETTIME, (void *)(sys_timer_gettime));
    syscall_table_set(SYSCALL_TIMER_GETOVERRUN, (void *)(sys_timer_getoverrun));
    syscall_table_set(SYSCALL_SPLICE, (void *)(sys_splice));
    syscall_table_set(SYSCALL_TEE, (void *)(sys_tee));
    syscall_table_set(SYSCALL_MQ_OPEN, (void *)(sys_mq_open));
    syscall_table_set(SYSCALL_MQ_SEND, (void *)(sys_mq_send));
    syscall_table_set(SYSCALL_MQ_RECEIVE, (void *)(sys_mq_receive));
    syscall_table_set(SYSCALL_SEMGET, (void *)(sys_semget));
    syscall_table_set(SYSCALL_MSGGET, (void *)(sys_msgget));
    syscall_table_set(SYSCALL_UNSHARE, (void *)(sys_unshare));
    syscall_table_set(SYSCALL_SECCOMP, (void *)(sys_seccomp));
    syscall_table_set(SYSCALL_VRING_ADD_PATH_RULE, (void *)(sys_vring_path_rule));
    syscall_table_set(SYSCALL_KTLS_TX, (void *)(sys_ktls_tx));
}
