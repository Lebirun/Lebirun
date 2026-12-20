#include "syscall_defs.h"
#include <lebirun/debug.h>
#include <lebirun/kstack.h>

#define SIGHUP    1
#define SIGINT    2
#define SIGQUIT   3
#define SIGILL    4
#define SIGTRAP   5
#define SIGABRT   6
#define SIGBUS    7
#define SIGFPE    8
#define SIGKILL   9
#define SIGUSR1   10
#define SIGSEGV   11
#define SIGUSR2   12
#define SIGPIPE   13
#define SIGALRM   14
#define SIGTERM   15
#define SIGSTKFLT 16
#define SIGCHLD   17
#define SIGCONT   18
#define SIGSTOP   19
#define SIGTSTP   20
#define SIGTTIN   21
#define SIGTTOU   22
#define SIGURG    23

#define SIGXCPU   24
#define SIGXFSZ   25
#define SIGVTALRM 26
#define SIGPROF   27
#define SIGWINCH  28
#define SIGIO     29
#define SIGPWR    30
#define SIGSYS    31

#define NSIG      65
#define _NSIG     NSIG

#define SIG_DFL ((void (*)(int))0)
#define SIG_IGN ((void (*)(int))1)
#define SIG_ERR ((void (*)(int))-1)

#define SA_NOCLDSTOP 0x00000001
#define SA_NOCLDWAIT 0x00000002
#define SA_SIGINFO   0x00000004
#define SA_ONSTACK   0x08000000
#define SA_RESTART   0x10000000
#define SA_NODEFER   0x40000000
#define SA_RESETHAND 0x80000000
#define SA_RESTORER  0x04000000

#define SIGNAL_STOP_MASK ((1ULL << (SIGSTOP - 1)) | (1ULL << (SIGTSTP - 1)) | \
                          (1ULL << (SIGTTIN - 1)) | (1ULL << (SIGTTOU - 1)))

#define SS_ONSTACK  1
#define SS_DISABLE  2
#define MINSIGSTKSZ 2048

#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

typedef struct {
    unsigned long sig[1];
} sigset_k;

typedef struct {
    void *ss_sp;
    int ss_flags;
    size_t ss_size;
} stack_k;

typedef struct {
    void (*sa_handler)(int);
    unsigned long sa_flags;
    void (*sa_restorer)(void);
    unsigned int sa_mask[2];
} sigaction_k;

typedef struct {
    uint64_t uc_flags;
    uint64_t uc_link;
    stack_k uc_stack;
    uint64_t gregs[23];
    uint64_t fpregs;
    uint64_t reserved[8];
    sigset_k uc_sigmask;
    unsigned long sigmask_pad[15];
} ucontext_k;

enum {
    UC_R8, UC_R9, UC_R10, UC_R11, UC_R12, UC_R13, UC_R14, UC_R15,
    UC_RDI, UC_RSI, UC_RBP, UC_RBX, UC_RDX, UC_RAX, UC_RCX, UC_RSP,
    UC_RIP, UC_EFL
};

typedef struct {
    int signum;
    sigaction_k action;
} signal_action_entry_t;

typedef struct queued_signal {
    struct queued_signal *next;
    int signum;
    int info_size;
    uint8_t info[];
} queued_signal_t;

static spinlock_t signal_queue_lock;

typedef struct {
    pid_t owner_pid;
    uint8_t action_count;
    uint8_t action_capacity;
    sigset_k pending;
    uint64_t pending_sequence;
    sigset_k blocked;
    signal_action_entry_t *actions;
    stack_k altstack;
    queued_signal_t *queue_head;
    queued_signal_t *queue_tail;
    uint32_t queue_count;
} task_signals_t;

static void default_signal_action(sigaction_k *act);
int deliver_signal_to_task(task_t *target, int sig);
static int deliver_signal(task_t *target, int sig, queued_signal_t *entry, int from_user);
extern uint64_t pit_freq;

static void init_signal_slot(task_signals_t *slot, pid_t pid) {
    memset(slot, 0, sizeof(task_signals_t));
    slot->owner_pid = pid;
}

static void free_signal_actions(task_signals_t *slot) {
    if (!slot || !slot->actions) return;
    kfree(slot->actions);
    slot->actions = NULL;
    slot->action_count = 0;
    slot->action_capacity = 0;
}

static void free_signal_queue(task_signals_t *slot) {
    queued_signal_t *entry;
    queued_signal_t *next;
    uint64_t flags;

    if (!slot) return;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    spin_lock(&signal_queue_lock);
    entry = slot->queue_head;
    slot->queue_head = NULL;
    slot->queue_tail = NULL;
    slot->queue_count = 0;
    spin_unlock(&signal_queue_lock);
    if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
    while (entry) {
        next = entry->next;
        kfree(entry);
        entry = next;
    }
}

static int find_signal_action(task_signals_t *slot, int signum) {
    int i;

    if (!slot || !slot->actions) return -1;
    for (i = 0; i < slot->action_count; i++) {
        if (slot->actions[i].signum == signum) return i;
    }
    return -1;
}

static void shrink_signal_actions(task_signals_t *slot) {
    int new_capacity;
    signal_action_entry_t *new_actions;

    if (!slot || !slot->actions) return;
    if (slot->action_count == 0) {
        free_signal_actions(slot);
        return;
    }
    if (slot->action_capacity <= 1 ||
        slot->action_count > slot->action_capacity / 4) return;
    new_capacity = slot->action_capacity / 2;
    if (new_capacity < 1) new_capacity = 1;
    new_actions = (signal_action_entry_t *)krealloc(
        slot->actions, new_capacity * sizeof(signal_action_entry_t));
    if (!new_actions) return;
    slot->actions = new_actions;
    slot->action_capacity = new_capacity;
}

static int signal_action_is_default(sigaction_k *act) {
    if (!act) return 1;
    return act->sa_handler == SIG_DFL && act->sa_flags == 0 &&
        act->sa_restorer == NULL && act->sa_mask[0] == 0 &&
        act->sa_mask[1] == 0;
}

static sigaction_k *ensure_signal_action(task_signals_t *slot, int signum) {
    int idx;
    int new_capacity;
    signal_action_entry_t *new_actions;

    if (!slot) return NULL;
    idx = find_signal_action(slot, signum);
    if (idx >= 0) return &slot->actions[idx].action;
    if (slot->action_count >= slot->action_capacity) {
        new_capacity = slot->action_capacity ? slot->action_capacity * 2 : 1;
        if (new_capacity > NSIG - 1) new_capacity = NSIG - 1;
        if (new_capacity <= slot->action_capacity) return NULL;
        new_actions = (signal_action_entry_t *)krealloc(
            slot->actions, new_capacity * sizeof(signal_action_entry_t));
        if (!new_actions) return NULL;
        slot->actions = new_actions;
        slot->action_capacity = new_capacity;
    }
    idx = slot->action_count;
    slot->actions[idx].signum = signum;
    default_signal_action(&slot->actions[idx].action);
    slot->action_count++;
    return &slot->actions[idx].action;
}

static sigaction_k *get_signal_action(task_signals_t *slot, int signum, sigaction_k *default_act) {
    int idx;

    idx = find_signal_action(slot, signum);
    if (idx >= 0) return &slot->actions[idx].action;
    default_signal_action(default_act);
    return default_act;
}

static int set_signal_action(task_signals_t *slot, int signum, sigaction_k *act) {
    int idx;
    sigaction_k *action;

    if (!slot || !act) return -1;
    if (signal_action_is_default(act)) {
        idx = find_signal_action(slot, signum);
        if (idx >= 0) {
            if (idx + 1 < slot->action_count) {
                memmove(&slot->actions[idx], &slot->actions[idx + 1],
                        (slot->action_count - idx - 1) *
                        sizeof(signal_action_entry_t));
            }
            slot->action_count--;
            shrink_signal_actions(slot);
        }
        return 0;
    }
    action = ensure_signal_action(slot, signum);
    if (!action) return -1;
    memcpy(action, act, sizeof(sigaction_k));
    return 0;
}

static void default_signal_action(sigaction_k *act) {
    memset(act, 0, sizeof(sigaction_k));
    act->sa_handler = SIG_DFL;
}

static task_signals_t *get_task_signals(void) {
    task_signals_t *slot;

    if (!current_task) return NULL;
    slot = (task_signals_t *)current_task->signal_data;
    if (!slot) {
        slot = (task_signals_t *)kmalloc(sizeof(task_signals_t));
        if (!slot) return NULL;
        init_signal_slot(slot, current_task->pid);
        current_task->signal_data = slot;
    }
    if (slot->owner_pid != current_task->pid) {
        free_signal_actions(slot);
        free_signal_queue(slot);
        init_signal_slot(slot, current_task->pid);
    }
    return slot;
}

static task_signals_t *ensure_task_signals(task_t *task) {
    task_signals_t *slot;

    if (!task) return NULL;
    if (task == current_task) return get_task_signals();
    slot = (task_signals_t *)task->signal_data;
    if (slot && slot->owner_pid == task->pid) return slot;
    if (slot) return NULL;
    slot = (task_signals_t *)kmalloc(sizeof(task_signals_t));
    if (!slot) return NULL;
    init_signal_slot(slot, task->pid);
    task->signal_data = slot;
    return slot;
}

int signals_copy_task(task_t *child, task_t *parent) {
    task_signals_t *source;
    task_signals_t *copy;
    size_t size;

    source = (task_signals_t *)parent->signal_data;
    if (!source) return 0;
    copy = (task_signals_t *)kmalloc(sizeof(*copy));
    if (!copy) return -ENOMEM;
    init_signal_slot(copy, child->pid);
    copy->blocked = source->blocked;
    if (!child->shares_address_space) copy->altstack = source->altstack;
    if (source->action_count) {
        size = source->action_count * sizeof(*source->actions);
        copy->actions = (signal_action_entry_t *)kmalloc(size);
        if (!copy->actions) {
            kfree(copy);
            return -ENOMEM;
        }
        memcpy(copy->actions, source->actions, size);
        copy->action_count = source->action_count;
        copy->action_capacity = source->action_count;
    }
    child->signal_data = copy;
    return 0;
}

static void clear_pending_signals(task_signals_t *sigs, uint64_t mask) {
    queued_signal_t **link;
    queued_signal_t *entry;
    queued_signal_t *removed;
    uint64_t flags;

    removed = NULL;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    spin_lock(&signal_queue_lock);
    __atomic_fetch_and(&sigs->pending.sig[0], ~mask, __ATOMIC_ACQ_REL);
    sigs->queue_tail = NULL;
    link = &sigs->queue_head;
    while ((entry = *link)) {
        if (mask & (1ULL << (entry->signum - 1))) {
            *link = entry->next;
            entry->next = removed;
            removed = entry;
            sigs->queue_count--;
        } else {
            sigs->queue_tail = entry;
            link = &entry->next;
        }
    }
    spin_unlock(&signal_queue_lock);
    if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
    while ((entry = removed)) {
        removed = entry->next;
        kfree(entry);
    }
}

static int take_pending_signal(task_signals_t *sigs, uint64_t mask,
                                 uint8_t *info) {
    queued_signal_t **link;
    queued_signal_t *entry;
    queued_signal_t *scan;
    int still_pending;
    int signum;
    uint64_t bit;
    uint64_t flags;

    if (!sigs) return 0;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    spin_lock(&signal_queue_lock);
    mask &= __atomic_load_n(&sigs->pending.sig[0], __ATOMIC_ACQUIRE);
    link = &sigs->queue_head;
    while (*link) {
        entry = *link;
        if (mask & (1ULL << (entry->signum - 1))) {
            *link = entry->next;
            if (sigs->queue_tail == entry) {
                sigs->queue_tail = NULL;
                scan = sigs->queue_head;
                while (scan && scan->next) scan = scan->next;
                sigs->queue_tail = scan;
            }
            if (sigs->queue_count) sigs->queue_count--;
            still_pending = 0;
            scan = sigs->queue_head;
            while (scan) {
                if (scan->signum == entry->signum) {
                    still_pending = 1;
                    break;
                }
                scan = scan->next;
            }
            if (!still_pending)
                __atomic_fetch_and(&sigs->pending.sig[0],
                                   ~(1ULL << (entry->signum - 1)),
                                   __ATOMIC_ACQ_REL);
            spin_unlock(&signal_queue_lock);
            if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
            if (info) memcpy(info, entry->info, entry->info_size);
            still_pending = entry->signum;
            kfree(entry);
            return still_pending;
        }
        link = &entry->next;
    }
    signum = 0;
    while (mask) {
        signum = __builtin_ctzll(mask) + 1;
        bit = 1ULL << (signum - 1);
        if (__atomic_fetch_and(&sigs->pending.sig[0], ~bit, __ATOMIC_ACQ_REL) & bit)
            break;
        mask &= ~bit;
        signum = 0;
    }
    spin_unlock(&signal_queue_lock);
    if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
    if (signum && info) memcpy(info, &signum, sizeof(signum));
    return signum;
}

void task_free_signal_data(task_t *task) {
    task_signals_t *sigs;

    if (!task || !task->signal_data) return;
    sigs = (task_signals_t *)task->signal_data;
    free_signal_actions(sigs);
    free_signal_queue(sigs);
    kfree(sigs);
    task->signal_data = NULL;
}

void task_reset_signals_on_exec(void) {
    task_signals_t *sigs;
    sigaction_k default_act;
    signal_action_entry_t *entry;
    int i;
    int signum;

    if (!current_task) return;
    sigs = (task_signals_t *)current_task->signal_data;
    if (!sigs) return;
    if (sigs->owner_pid != current_task->pid) {
        free_signal_actions(sigs);
        free_signal_queue(sigs);
        init_signal_slot(sigs, current_task->pid);
        return;
    }

    memset(&sigs->altstack, 0, sizeof(sigs->altstack));

    default_signal_action(&default_act);
    for (i = sigs->action_count - 1; i >= 0; i--) {
        entry = &sigs->actions[i];
        signum = entry->signum;
        if (entry->action.sa_handler != SIG_IGN ||
                signum == SIGINT || signum == SIGQUIT ||
                signum == SIGTSTP || signum == SIGTTIN ||
                signum == SIGTTOU) {
            set_signal_action(sigs, signum, &default_act);
            continue;
        }
        entry->action.sa_flags = 0;
        entry->action.sa_restorer = NULL;
        entry->action.sa_mask[0] = 0;
        entry->action.sa_mask[1] = 0;
    }
    if (sigs->action_count == 0 && sigs->blocked.sig[0] == 0 &&
        !sigs->queue_head &&
        !__atomic_load_n(&sigs->pending.sig[0], __ATOMIC_ACQUIRE)) {
        kfree(sigs);
        current_task->signal_data = NULL;
    }
}

int task_has_pending_signals(void) {
    task_signals_t *sigs;
    unsigned long unblocked;
    sigaction_k *act;
    sigaction_k default_act;
    int sig;

    if (!current_task) return 0;
    if (__atomic_load_n(&current_task->exit_code, __ATOMIC_ACQUIRE) &
        TASK_EXIT_PENDING) return 1;
    sigs = (task_signals_t *)current_task->signal_data;
    if (!sigs) return 0;
    if (sigs->owner_pid != current_task->pid) return 0;
    unblocked = __atomic_load_n(&sigs->pending.sig[0], __ATOMIC_ACQUIRE) &
        ~sigs->blocked.sig[0];
    while (unblocked) {
        sig = __builtin_ctzl(unblocked) + 1;
        if (task_is_traced(current_task)) return 1;
        act = get_signal_action(sigs, sig, &default_act);
        if (act->sa_handler != SIG_IGN &&
                (act->sa_handler != SIG_DFL ||
                 (sig != SIGCHLD && sig != SIGURG && sig != SIGWINCH &&
                  sig != SIGCONT))) return 1;
        unblocked &= unblocked - 1;
    }
    return 0;
}

uint64_t signal_pending_mask(task_t *task) {
    task_signals_t *sigs;

    if (!task || !task->signal_data) return 0;
    sigs = (task_signals_t *)task->signal_data;
    if (sigs->owner_pid != task->pid) return 0;
    return __atomic_load_n(&sigs->pending.sig[0], __ATOMIC_ACQUIRE);
}

uint64_t signal_pending_sequence(task_t *task) {
    task_signals_t *sigs;

    if (!task || !task->signal_data) return 0;
    sigs = task->signal_data;
    return __atomic_load_n(&sigs->pending_sequence, __ATOMIC_ACQUIRE);
}

uint64_t signal_blocked_mask(task_t *task) {
    task_signals_t *sigs;

    if (!task || !task->signal_data) return 0;
    sigs = (task_signals_t *)task->signal_data;
    if (sigs->owner_pid != task->pid) return 0;
    return sigs->blocked.sig[0];
}

int signal_set_blocked_mask(task_t *task, uint64_t mask) {
    task_signals_t *sigs;

    if (!task) return -ESRCH;
    sigs = ensure_task_signals(task);
    if (!sigs) return -ENOMEM;
    mask &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
    sigs->blocked.sig[0] = mask;
    return 0;
}

void signal_finish_wait_mask(uint64_t mask, int result) {
    extern void signal_deliver_pending(registers_t *regs);
    registers_t *frame;
    uint64_t wait_mask;
    uint64_t rip;

    frame = current_task ? current_task->syscall_frame : NULL;
    if (result == -EINTR && frame && task_has_pending_signals() &&
        kstack_expand_syscall() == 0) {
        frame->rax = (uint64_t)(int64_t)result;
        wait_mask = signal_blocked_mask(current_task);
        rip = frame->rip;
        signal_deliver_pending(frame);
        if (frame->rip != rip) {
            copy_to_user((void *)(uintptr_t)(frame->rsp + 8 +
                         offsetof(ucontext_k, uc_sigmask)), &mask,
                         sizeof(mask));
            mask |= signal_blocked_mask(current_task) & ~wait_mask;
        }
    }
    signal_set_blocked_mask(current_task, mask);
}

uint32_t signal_queue_count(task_t *task) {
    task_signals_t *sigs;

    if (!task || !task->signal_data) return 0;
    sigs = (task_signals_t *)task->signal_data;
    if (sigs->owner_pid != task->pid) return 0;
    return sigs->queue_count;
}

int signal_take_pending_info(task_t *task, uint64_t mask, uint8_t info[128]) {
    task_signals_t *sigs;

    memset(info, 0, 128);
    if (!task || !task->signal_data) return 0;
    sigs = task->signal_data;
    if (sigs->owner_pid != task->pid) return 0;
    return take_pending_signal(sigs, mask, info);
}

static pid_t signal_find_next_thread(task_vm_t *vm, pid_t after) {
    task_t *t;
    uint64_t address;
    pid_t result;

    result = 0;
    lock_scheduler();
    t = all_tasks_head;
    while (t) {
        address = (uint64_t)t;
        if (address < KERNEL_VMA) break;
        if ((address & 0xFFFF0000u) == 0xFEFE0000u) break;
        if (t->vm == vm && t->is_user && !t->sighand_private &&
            t->state != TASK_DEAD &&
            t->pid > after && (result == 0 || t->pid < result)) {
            result = t->pid;
        }
        t = t->all_next;
    }
    unlock_scheduler();
    return result;
}

static void signal_share_action(int signum, sigaction_k *act) {
    task_t *t;
    task_signals_t *slot;
    pid_t last;
    pid_t next;

    if (!current_task->vm || current_task->sighand_private) return;
    last = 0;
    while ((next = signal_find_next_thread(current_task->vm, last)) > 0) {
        last = next;
        if (next == current_task->pid) continue;
        t = task_find_retain(next);
        if (!t) continue;
        slot = ensure_task_signals(t);
        if (slot) set_signal_action(slot, signum, act);
        task_release_ref(t);
    }
}

static int sys_rt_sigaction(int signum, const char *act_ptr,
                            uint64_t oldact_ptr) {
    task_signals_t *sigs;
    uint64_t act_addr;
    uint64_t old_addr;
    sigaction_k local_act;
    sigaction_k default_act;
    sigaction_k *old_action;

    if (signum < 1 || signum >= NSIG) return -EINVAL;
    if (signum == SIGKILL || signum == SIGSTOP) return -EINVAL;

    act_addr = (uint64_t)(uintptr_t)act_ptr;
    old_addr = (uint64_t)oldact_ptr;

    default_signal_action(&default_act);
    sigs = (current_task ? (task_signals_t *)current_task->signal_data : NULL);
    if (act_addr && act_addr < KERNEL_VMA && act_addr >= 0x1000 &&
        copy_from_user(&local_act, (void *)act_addr, sizeof(sigaction_k)) < 0)
        return -EFAULT;

    if (old_addr && old_addr < KERNEL_VMA && old_addr >= 0x1000) {
        old_action = &default_act;
        if (sigs && sigs->owner_pid == current_task->pid)
            old_action = get_signal_action(sigs, signum, &default_act);
        if (copy_to_user((void *)old_addr, old_action, sizeof(sigaction_k)) < 0)
            return -EFAULT;
    }

    if (act_addr && act_addr < KERNEL_VMA && act_addr >= 0x1000) {
        if (local_act.sa_handler == SIG_DFL && local_act.sa_flags == 0 &&
            local_act.sa_restorer == NULL && local_act.sa_mask[0] == 0 &&
            local_act.sa_mask[1] == 0 && (!sigs || sigs->owner_pid != current_task->pid)) {
            signal_share_action(signum, &local_act);
            return 0;
        }
        if (!sigs || sigs->owner_pid != current_task->pid) {
            sigs = get_task_signals();
            if (!sigs) return -ESRCH;
        }
        if (set_signal_action(sigs, signum, &local_act) != 0) return -ESRCH;
        signal_share_action(signum, &local_act);
    }

    return 0;
}

static int sys_rt_sigprocmask(int how, const char *set_ptr,
                              uint64_t oldset_ptr) {
    task_signals_t *sigs;
    uint64_t set_addr;
    uint64_t old_addr;
    sigset_k local_set;
    sigset_k empty_set;

    set_addr = (uint64_t)(uintptr_t)set_ptr;
    old_addr = (uint64_t)oldset_ptr;
    sigs = (current_task ? (task_signals_t *)current_task->signal_data : NULL);
    memset(&empty_set, 0, sizeof(empty_set));

    if (old_addr && old_addr < KERNEL_VMA && old_addr >= 0x1000) {
        if (copy_to_user((void *)old_addr,
                         sigs && sigs->owner_pid == current_task->pid ?
                         &sigs->blocked : &empty_set, sizeof(sigset_k)) < 0)
            return -EFAULT;
    }

    if (set_addr && set_addr < KERNEL_VMA && set_addr >= 0x1000) {
        if (copy_from_user(&local_set, (const void *)set_addr,
                           sizeof(sigset_k)) < 0)
            return -EFAULT;

        local_set.sig[0] &= ~((1UL << (SIGKILL - 1)) | (1UL << (SIGSTOP - 1)));

        if (how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK) return -EINVAL;
        if ((!sigs || sigs->owner_pid != current_task->pid) &&
            (local_set.sig[0] == 0 || how == SIG_UNBLOCK)) {
            return 0;
        }
        if (!sigs || sigs->owner_pid != current_task->pid) {
            sigs = get_task_signals();
            if (!sigs) return -ESRCH;
        }

        switch (how) {
            case SIG_BLOCK:
                sigs->blocked.sig[0] |= local_set.sig[0];
                break;
            case SIG_UNBLOCK:
                sigs->blocked.sig[0] &= ~local_set.sig[0];
                break;
            case SIG_SETMASK:
                sigs->blocked.sig[0] = local_set.sig[0];
                break;
            default:
                return -EINVAL;
        }
    }

    return 0;
}

static int sys_rt_sigpending(uint64_t set_ptr, const char *sigsetsize_ptr,
                             int unused) {
    task_signals_t *sigs;
    uint64_t addr;
    sigset_k pending_set;

    (void)sigsetsize_ptr; (void)unused;

    addr = (uint64_t)set_ptr;
    if (!addr || addr >= KERNEL_VMA || addr < 0x1000) return -EFAULT;
    sigs = (current_task ? (task_signals_t *)current_task->signal_data : NULL);
    memset(&pending_set, 0, sizeof(pending_set));
    if (sigs && sigs->owner_pid == current_task->pid) {
        pending_set.sig[0] = __atomic_load_n(&sigs->pending.sig[0],
                                             __ATOMIC_ACQUIRE);
    }
    return copy_to_user((void *)addr, &pending_set, sizeof(sigset_k)) < 0 ?
           -EFAULT : 0;
}

static int sys_rt_sigsuspend(uint64_t mask_ptr, const char *sigsetsize_ptr,
                             int unused) {
    task_signals_t *sigs;
    uint64_t addr;
    sigset_k old_mask;
    sigset_k mask;

    (void)sigsetsize_ptr; (void)unused;
    
    sigs = get_task_signals();
    if (!sigs) return -ESRCH;
    
    addr = (uint64_t)mask_ptr;
    if (!addr || addr >= KERNEL_VMA || addr < 0x1000) return -EFAULT;
    if (copy_from_user(&mask, (void *)addr, sizeof(mask)) != 0)
        return -EFAULT;
    
    old_mask = sigs->blocked;
    signal_set_blocked_mask(current_task, mask.sig[0]);
    task_sleep_until(UINT64_MAX);
    signal_finish_wait_mask(old_mask.sig[0], -EINTR);
    
    return -EINTR;
}

static int64_t sys_rt_sigreturn(int unused1, const char *unused2,
                                int unused3) {
    registers_t *regs;
    ucontext_k uc;
    uint64_t *g;
    uint8_t *fpu;
    uint32_t fpu_size;

    (void)unused1; (void)unused2; (void)unused3;

    regs = current_task ? current_task->syscall_frame : NULL;
    if (!regs) return 0;

    if (copy_from_user(&uc, (const void *)(uintptr_t)regs->rsp,
                       sizeof(uc)) < 0)
        return -EFAULT;
    g = uc.gregs;
    if (g[UC_RIP] < 0x1000 || g[UC_RIP] >= 0x0000800000000000ULL ||
        g[UC_RSP] < 0x1000 || g[UC_RSP] >= 0x0000800000000000ULL)
        return -EFAULT;

    regs->rax    = g[UC_RAX];
    regs->rcx    = g[UC_RCX];
    regs->rdx    = g[UC_RDX];
    regs->rbx    = g[UC_RBX];
    regs->rbp    = g[UC_RBP];
    regs->rsi    = g[UC_RSI];
    regs->rdi    = g[UC_RDI];
    regs->rip    = g[UC_RIP];
    regs->rflags = (g[UC_EFL] & 0x0000000000254FD5ULL) | 0x202ULL;
    regs->rsp    = g[UC_RSP];
    regs->r8     = g[UC_R8];
    regs->r9     = g[UC_R9];
    regs->r10    = g[UC_R10];
    regs->r11    = g[UC_R11];
    regs->r12    = g[UC_R12];
    regs->r13    = g[UC_R13];
    regs->r14    = g[UC_R14];
    regs->r15    = g[UC_R15];
    signal_set_blocked_mask(current_task, uc.uc_sigmask.sig[0]);
    fpu_size = task_fpu_frame_size(current_task);
    if (uc.fpregs && fpu_size && (fpu = (uint8_t *)kmalloc(fpu_size))) {
        if (copy_from_user(fpu, (const void *)(uintptr_t)uc.fpregs,
                           fpu_size) == 0)
            task_fpu_signal_restore(current_task, fpu);
        kfree(fpu);
    }

    return (int64_t)regs->rax;
}

static int64_t sys_sigreturn(int unused1, const char *unused2, int unused3) {
    return sys_rt_sigreturn(unused1, unused2, unused3);
}

static int sys_rt_sigtimedwait(const sigset_k *set_ptr, void *info_ptr,
                               const struct kernel_timespec *timeout_ptr,
                               size_t sigset_size) {
    sigset_k set;
    struct kernel_timespec timeout;
    task_signals_t *sigs;
    uint8_t info[128];
    uint64_t timeout_ticks;
    uint64_t seconds;
    uint64_t frequency;
    int signum;

    if (!set_ptr) return -EFAULT;
    if (sigset_size != sizeof(sigset_k)) return -EINVAL;
    if (copy_from_user(&set, set_ptr, sizeof(set)) < 0) return -EFAULT;
    timeout_ticks = UINT64_MAX;
    if (timeout_ptr) {
        if (copy_from_user(&timeout, timeout_ptr, sizeof(timeout)) < 0)
            return -EFAULT;
        if (timeout.tv_sec < 0 || timeout.tv_nsec < 0 ||
            timeout.tv_nsec >= 1000000000L) return -EINVAL;
        frequency = pit_freq ? pit_freq : 1000;
        seconds = (uint64_t)timeout.tv_sec;
        if (seconds > UINT64_MAX / frequency) return -EINVAL;
        timeout_ticks = seconds * frequency;
        timeout_ticks += ((uint64_t)timeout.tv_nsec * frequency +
                          999999999ULL) / 1000000000ULL;
    }
    sigs = ensure_task_signals(current_task);
    if (!sigs) return -ENOMEM;
    signum = signal_take_pending_info(current_task, set.sig[0], info);
    if (!signum && timeout_ticks != 0) {
        if (timeout_ptr)
            sleep_ticks(timeout_ticks);
        else
            block_current();
        signum = signal_take_pending_info(current_task, set.sig[0], info);
    }
    if (!signum) return -EAGAIN;
    if (info_ptr && copy_to_user(info_ptr, info, sizeof(info)) < 0)
        return -EFAULT;
    return signum;
}

static int signal_permitted(uint64_t uid, uint64_t euid, task_t *t) {
    return euid == 0 || uid == t->uid || uid == t->suid ||
           euid == t->uid || euid == t->suid;
}

static int sys_rt_sigqueueinfo(int pid, const char *sig_ptr, void *info_ptr) {
    task_t *target;
    task_signals_t *sigs;
    queued_signal_t *entry;
    unsigned long limit;
    int sig;
    int code;

    sig = (int)(uintptr_t)sig_ptr;
    if (sig < 1 || sig >= NSIG) return -EINVAL;
    if (!info_ptr) return -EFAULT;
    target = task_find_retain((pid_t)pid);
    if (!target) return -ESRCH;
    if (target->state == TASK_DEAD) {
        task_release_ref(target);
        return -ESRCH;
    }
    if (target->is_kernel_task || (current_task &&
        !signal_permitted(current_task->uid, current_task->euid, target))) {
        task_release_ref(target);
        return -EPERM;
    }
    sigs = ensure_task_signals(target);
    if (!sigs) {
        task_release_ref(target);
        return -ENOMEM;
    }
    limit = task_rlimit_get(target, 11, 0);
    if (sigs->queue_count == UINT32_MAX || sigs->queue_count >= limit) {
        task_release_ref(target);
        return -EAGAIN;
    }
    entry = (queued_signal_t *)kmalloc(sizeof(*entry) + 128);
    if (!entry) {
        task_release_ref(target);
        return -ENOMEM;
    }
    entry->next = NULL;
    entry->info_size = 128;
    if (copy_from_user(entry->info, info_ptr, (size_t)entry->info_size) < 0) {
        kfree(entry);
        task_release_ref(target);
        return -EFAULT;
    }
    memcpy(&code, entry->info + 8, sizeof(code));
    if ((code >= 0 || code == -6) && target != current_task) {
        kfree(entry);
        task_release_ref(target);
        return -EPERM;
    }
    entry->signum = sig;
    memcpy(entry->info, &sig, sizeof(sig));
    code = deliver_signal(target, sig, entry, 0);
    task_release_ref(target);
    return code;
}

static void signal_notify_parent_job(task_t *child) {
    task_t *parent;
    task_signals_t *psigs;
    sigaction_k default_act;

    parent = task_find_retain(child->ppid);
    if (!parent) return;
    psigs = (task_signals_t *)parent->signal_data;
    if (!psigs || psigs->owner_pid != parent->pid ||
        !(get_signal_action(psigs, SIGCHLD, &default_act)->sa_flags &
          SA_NOCLDSTOP))
        deliver_signal_to_task(parent, SIGCHLD);
    task_release_ref(parent);
}

static void free_pending_signal(queued_signal_t **entry) {
    kfree(*entry);
}

static int deliver_signal(task_t *target, int sig,
                          queued_signal_t *entry, int from_user) {
    queued_signal_t *pending __attribute__((cleanup(free_pending_signal))) = entry;
    uint64_t flags;
    uint64_t bit;
    uint32_t sender;
    uint32_t uid;
    task_signals_t *sigs;
    sigaction_k *act;
    sigaction_k default_act;
    int has_sigs;
    int ignored;

    if (!target) return -ESRCH;
    if (target->state == TASK_DEAD) return 0;
    if (sig < 1 || sig >= NSIG) return -EINVAL;

    sigs = (task_signals_t *)target->signal_data;
    has_sigs = (sigs && sigs->owner_pid == target->pid);

    if (target->pid == 1) {
        if (!has_sigs) return 0;
        act = get_signal_action(sigs, sig, &default_act);
        if (act->sa_handler == SIG_DFL || act->sa_handler == SIG_IGN)
            return 0;
    }

    if (sig == SIGKILL) {
        task_kill(target, TASK_EXIT_SIGNAL | SIGKILL);
        return 0;
    }

    if (sig == SIGCONT) {
        if (target->state == TASK_STOPPED && task_is_traced(target)) return 0;
        if (has_sigs)
            clear_pending_signals(sigs, SIGNAL_STOP_MASK);
        if (task_job_continue(target)) signal_notify_parent_job(target);
        if (!has_sigs) return 0;
    }
    if ((1ULL << (sig - 1)) & SIGNAL_STOP_MASK) {
        if (has_sigs)
            clear_pending_signals(sigs, 1ULL << (SIGCONT - 1));
        if (!has_sigs) {
            sigs = ensure_task_signals(target);
            if (!sigs) return -ENOMEM;
            has_sigs = 1;
        }
    }

    if (!has_sigs && (task_is_traced(target) || task_rlimit_get(target, 4, 0))) {
        sigs = ensure_task_signals(target);
        if (!sigs) return -ENOMEM;
        has_sigs = 1;
    }
    if (!has_sigs) {
        switch (sig) {
            case SIGCHLD:
            case SIGURG:
            case SIGWINCH:
                return 0;
            default:
                if (target != current_task) {
                    task_kill(target, TASK_EXIT_SIGNAL | sig);
                } else {
                    task_exit_deferred(TASK_EXIT_SIGNAL | sig);
                }
                return 0;
        }
    }

    act = get_signal_action(sigs, sig, &default_act);
    if (act->sa_handler == SIG_IGN) {
        return 0;
    }
    ignored = act->sa_handler == SIG_DFL && !task_is_traced(target) &&
        !(sigs->blocked.sig[0] & (1ULL << (sig - 1))) &&
        (sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH ||
         sig == SIGCONT);

    bit = 1ULL << (sig - 1);
    if (!pending && from_user && current_task && !ignored &&
        !(__atomic_load_n(&sigs->pending.sig[0], __ATOMIC_ACQUIRE) & bit)) {
        pending = kmalloc(sizeof(*pending) + 24);
        if (pending) {
            pending->next = NULL;
            pending->signum = sig;
            pending->info_size = 24;
            memset(pending->info, 0, 24);
            memcpy(pending->info, &sig, sizeof(sig));
            sender = (uint32_t)getpid();
            uid = (uint32_t)current_task->uid;
            memcpy(pending->info + 16, &sender, sizeof(sender));
            memcpy(pending->info + 20, &uid, sizeof(uid));
        }
    }
    if (pending) {
        __asm__ volatile ("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
        spin_lock(&signal_queue_lock);
        if ((__atomic_load_n(&sigs->pending.sig[0], __ATOMIC_RELAXED) & bit) == 0 ||
            sig >= 32) {
            if (sigs->queue_tail) sigs->queue_tail->next = pending;
            else sigs->queue_head = pending;
            sigs->queue_tail = pending;
            sigs->queue_count++;
            pending = NULL;
        }
        __atomic_fetch_or(&sigs->pending.sig[0], bit, __ATOMIC_ACQ_REL);
        spin_unlock(&signal_queue_lock);
        if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
    } else {
        __atomic_fetch_or(&sigs->pending.sig[0], bit, __ATOMIC_ACQ_REL);
    }
    __atomic_add_fetch(&sigs->pending_sequence, 1, __ATOMIC_RELEASE);

    if (target->state == TASK_BLOCKED && !ignored) {
        wake_task(target);
        descriptor_ready_notify();
    }

    return 0;
}

int deliver_signal_to_task(task_t *target, int sig) {
    return deliver_signal(target, sig, NULL, 0);
}

static pid_t signal_find_next_pgrp(pid_t pgid, pid_t after) {
    task_t *t;
    uint64_t address;
    pid_t task_pgid;
    pid_t result;

    result = 0;
    lock_scheduler();
    t = all_tasks_head;
    while (t) {
        address = (uint64_t)t;
        if (address < KERNEL_VMA) break;
        if ((address & 0xFFFF0000u) == 0xFEFE0000u) break;
        task_pgid = t->pgid ? t->pgid : t->pid;
        if (task_pgid == pgid && t->pid > after &&
            (result == 0 || t->pid < result)) {
            result = t->pid;
        }
        t = t->all_next;
    }
    unlock_scheduler();
    return result;
}

int deliver_signal_to_pgrp(pid_t pgid, int sig) {
    task_t *task;
    pid_t last_pid;
    pid_t next_pid;
    int sent;

    if (pgid <= 0) return 0;
    last_pid = 0;
    sent = 0;
    for (;;) {
        next_pid = signal_find_next_pgrp(pgid, last_pid);
        if (next_pid <= 0) break;
        last_pid = next_pid;
        task = task_find_retain(next_pid);
        if (task) {
            deliver_signal_to_task(task, sig);
            task_release_ref(task);
            sent++;
        }
    }
    return sent;
}

static pid_t signal_find_next_permitted(pid_t after, pid_t self_pid,
                                        uint64_t uid, uint64_t euid) {
    task_t *t;
    uint64_t address;
    pid_t result;

    result = 0;
    lock_scheduler();
    t = all_tasks_head;
    while (t) {
        address = (uint64_t)t;
        if (address < KERNEL_VMA) break;
        if ((address & 0xFFFF0000u) == 0xFEFE0000u) break;
        if (t->is_user && t->pid != self_pid && t->pid != 1 &&
            t->pid > after &&
            signal_permitted(uid, euid, t) &&
            (result == 0 || t->pid < result)) {
            result = t->pid;
        }
        t = t->all_next;
    }
    unlock_scheduler();
    return result;
}

int sys_kill_impl(int pid, const char *sig_ptr, int unused) {
    int sig;
    int sent;
    int result;
    task_t *t;
    task_t *target;
    pid_t pgid;
    pid_t self_pid;
    pid_t last_pid;
    pid_t next_pid;
    uint64_t uid;
    uint64_t euid;

    (void)unused;
    sig = (int)(uintptr_t)sig_ptr;
    
    if (sig < 0 || sig >= NSIG) return -EINVAL;
    
    if (sig == 0) {
        if (pid > 0) {
            t = task_find_retain((pid_t)pid);
            if (!t) return -ESRCH;
            if (current_task &&
                !signal_permitted(current_task->uid, current_task->euid, t)) {
                task_release_ref(t);
                return -EPERM;
            }
            task_release_ref(t);
            return 0;
        }
        if (!current_task) return -ESRCH;
        pgid = 0;
        if (pid == 0) pgid = current_task->pgid ? current_task->pgid : current_task->pid;
        else pgid = (pid_t)(-pid);
        next_pid = signal_find_next_pgrp(pgid, 0);
        if (next_pid <= 0) return -ESRCH;
        if (current_task->euid == 0) return 0;
        last_pid = 0;
        for (;;) {
            next_pid = signal_find_next_pgrp(pgid, last_pid);
            if (next_pid <= 0) break;
            last_pid = next_pid;
            t = task_find_retain(next_pid);
            if (!t) continue;
            if (!t->is_kernel_task &&
                signal_permitted(current_task->uid, current_task->euid, t)) {
                task_release_ref(t);
                return 0;
            }
            task_release_ref(t);
        }
        return -EPERM;
    }

    if (pid > 0) {
        target = task_find_retain((pid_t)pid);
        if (!target) return -ESRCH;
        if (target->is_kernel_task) {
            task_release_ref(target);
            return -EPERM;
        }
        if (current_task &&
            !signal_permitted(current_task->uid, current_task->euid, target)) {
            task_release_ref(target);
            return -EPERM;
        }
        result = deliver_signal(target, sig, NULL, 1);
        task_release_ref(target);
        return result;
    }

    if (!current_task) return -ESRCH;

    if (pid == -1) {
        sent = 0;
        self_pid = current_task->pid;
        uid = current_task->uid;
        euid = current_task->euid;
        last_pid = 0;
        for (;;) {
            next_pid = signal_find_next_permitted(last_pid, self_pid, uid,
                                                  euid);
            if (next_pid <= 0) break;
            last_pid = next_pid;
            t = task_find_retain(next_pid);
            if (t) {
                result = deliver_signal(t, sig, NULL, 1);
                task_release_ref(t);
                if (result == 0) sent++;
            }
        }
        return sent > 0 ? 0 : -ESRCH;
    }

    if (pid == 0) {
        pgid = current_task->pgid ? current_task->pgid : current_task->pid;
    } else {
        pgid = (pid_t)(-pid);
    }
    if (pgid <= 0) return -EINVAL;

    sent = 0;
    last_pid = 0;
    for (;;) {
        next_pid = signal_find_next_pgrp(pgid, last_pid);
        if (next_pid <= 0) break;
        last_pid = next_pid;
        t = task_find_retain(next_pid);
        if (!t) continue;
        if (t->is_kernel_task) {
            task_release_ref(t);
            continue;
        }
        if (current_task &&
            !signal_permitted(current_task->uid, current_task->euid, t)) {
            task_release_ref(t);
            continue;
        }
        result = deliver_signal(t, sig, NULL, 1);
        if (result == 0) sent++;
        task_release_ref(t);
    }
    if (sent > 0) return 0;
    return signal_find_next_pgrp(pgid, 0) > 0 ? -EPERM : -ESRCH;
}

static int sys_tgkill(int tgid, const char *tid_ptr, int sig) {
    int tid;

    tid = (int)(uintptr_t)tid_ptr;
    if (tgid <= 0 || tid <= 0) return -EINVAL;
    return sys_kill_impl(tid, (const char *)(uintptr_t)sig, 0);
}

static int sys_tkill(int tid, const char *sig_ptr, int unused) {
    if (tid <= 0) return -EINVAL;
    return sys_kill_impl(tid, sig_ptr, unused);
}

static int signal_altstack_usable(task_signals_t *sigs) {
    return sigs && sigs->altstack.ss_sp && sigs->altstack.ss_size &&
           !(sigs->altstack.ss_flags & SS_DISABLE);
}

static int signal_on_altstack(task_signals_t *sigs, uint64_t sp) {
    uint64_t base;

    if (!signal_altstack_usable(sigs)) return 0;
    base = (uint64_t)(uintptr_t)sigs->altstack.ss_sp;
    return sp > base && sp - base <= sigs->altstack.ss_size;
}

static int sys_sigaltstack(uint64_t ss_ptr, const char *old_ss_ptr,
                           int unused) {
    task_signals_t *sigs;
    uint64_t old_addr;
    uint64_t new_addr;
    uint64_t sp;
    stack_k old_stack;
    stack_k new_stack;

    (void)unused;

    old_addr = (uint64_t)(uintptr_t)old_ss_ptr;
    new_addr = (uint64_t)ss_ptr;
    sigs = (current_task ? (task_signals_t *)current_task->signal_data : NULL);
    if (sigs && sigs->owner_pid != current_task->pid) sigs = NULL;
    sp = current_task && current_task->syscall_frame ?
         current_task->syscall_frame->rsp : 0;

    if (new_addr && new_addr < KERNEL_VMA && new_addr >= 0x1000 &&
        copy_from_user(&new_stack, (void *)new_addr, sizeof(stack_k)) < 0)
        return -EFAULT;

    if (old_addr && old_addr < KERNEL_VMA && old_addr >= 0x1000) {
        memset(&old_stack, 0, sizeof(old_stack));
        if (signal_altstack_usable(sigs)) old_stack = sigs->altstack;
        else old_stack.ss_flags = SS_DISABLE;
        if (signal_on_altstack(sigs, sp)) old_stack.ss_flags = SS_ONSTACK;
        if (copy_to_user((void *)old_addr, &old_stack, sizeof(stack_k)) < 0)
            return -EFAULT;
    }

    if (new_addr && new_addr < KERNEL_VMA && new_addr >= 0x1000) {
        if (signal_on_altstack(sigs, sp)) return -EPERM;
        if (new_stack.ss_flags & ~SS_DISABLE) return -EINVAL;
        if (new_stack.ss_flags & SS_DISABLE)
            memset(&new_stack, 0, sizeof(new_stack));
        else if (new_stack.ss_size < MINSIGSTKSZ)
            return -ENOMEM;
        if (!sigs) {
            sigs = get_task_signals();
            if (!sigs) return -ESRCH;
        }
        sigs->altstack = new_stack;
    }

    return 0;
}

static int sys_pause(int unused1, const char *unused2, int unused3) {
    (void)unused1; (void)unused2; (void)unused3;
    
    task_sleep_until(UINT64_MAX);
    
    return -EINTR;
}

static int signal_on_task_stack(void) {
    uint64_t sp;
    uint64_t base;

    sp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
    base = (uint64_t)(uintptr_t)current_task->kernel_stack_base;
    return base && sp >= base && sp - base < current_task->kernel_stack_size;
}

static int signal_frame_writable(registers_t *regs, uint64_t start,
                                 uint64_t size) {
    uint64_t page;
    uint64_t last;
    uint64_t flags;
    uint64_t rflags;
    int can_fault;
    int tries;
    int ok;

    page = start & ~(PAGE_SIZE - 1);
    last = (start + size - 1) & ~(PAGE_SIZE - 1);
    can_fault = -1;
    tries = 0;
    for (;;) {
        flags = vmm_get_flags_in_pml4(current_task->pml4_phys, page);
        if ((flags & (VMM_PTE_PRESENT | VMM_PTE_USER | VMM_PTE_WRITE)) !=
            (VMM_PTE_PRESENT | VMM_PTE_USER | VMM_PTE_WRITE)) {
            if (tries++ == 2 || ((flags & VMM_PTE_PRESENT) &&
                                 !(flags & VMM_PTE_USER))) return -1;
            if (can_fault < 0)
                can_fault = signal_on_task_stack() &&
                            kstack_expand_syscall() == 0;
            if (!can_fault) return 0;
            __asm__ volatile ("pushf; pop %0" : "=r"(rflags) :: "memory");
            ok = task_user_fault_from_interrupt(current_task, page,
                                                regs->rflags, 1,
                                                (flags & VMM_PTE_PRESENT) != 0);
            if (rflags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
            if (!ok) return -1;
            continue;
        }
        if (page == last) return 1;
        page += PAGE_SIZE;
        tries = 0;
    }
}

static int signal_write_user(uint64_t address, const void *data,
                             uint64_t size) {
    const uint8_t *src;
    uint64_t chunk;

    src = (const uint8_t *)data;
    while (size) {
        chunk = PAGE_SIZE - (address & (PAGE_SIZE - 1));
        if (chunk > size) chunk = size;
        if (vmm_copy_user_page(current_task->pml4_phys, address,
                               (void *)src, chunk, 1) < 0) return -1;
        address += chunk;
        src += chunk;
        size -= chunk;
    }
    return 0;
}

static int signal_has_handler(sigaction_k *act) {
    return act->sa_handler != SIG_IGN && act->sa_handler != SIG_DFL;
}

static uint64_t signal_frame_layout(registers_t *regs, task_signals_t *sigs,
                                    sigaction_k *act, uint64_t *frame_top,
                                    uint64_t *fpu_address,
                                    uint64_t *info_address) {
    uint64_t sp;
    uint32_t fpu_size;

    sp = regs->rsp - 128;
    if ((act->sa_flags & SA_ONSTACK) && signal_altstack_usable(sigs) &&
        !signal_on_altstack(sigs, regs->rsp))
        sp = (uint64_t)(uintptr_t)sigs->altstack.ss_sp +
             sigs->altstack.ss_size;
    *frame_top = sp;
    fpu_size = task_fpu_frame_size(current_task);
    *fpu_address = 0;
    if (fpu_size) {
        sp = (sp - fpu_size) & ~63ULL;
        *fpu_address = sp;
    }
    *info_address = 0;
    if (act->sa_flags & SA_SIGINFO) {
        sp -= 128;
        *info_address = sp;
    }
    sp -= sizeof(ucontext_k);
    sp &= ~0xFULL;
    if (sp < 0x1008 || *frame_top > 0x0000800000000000ULL ||
        sp >= *frame_top ||
        (uint64_t)(uintptr_t)act->sa_handler >= 0x0000800000000000ULL)
        return 0;
    return sp;
}

void signal_deliver_pending(registers_t *regs) {
    task_signals_t *sigs;
    int sig;
    sigaction_k *act;
    sigaction_k default_act;
    uint64_t sp;
    uint64_t frame_top;
    uint64_t fpu_address;
    uint64_t info_address;
    uint64_t restorer;
    ucontext_k uc;
    uint64_t *g;
    uint64_t bit;
    uint8_t signal_info[128];
    uint64_t exit_code;

    if (!current_task || !regs) return;
    if (!current_task->is_user) return;
    exit_code = __atomic_load_n(&current_task->exit_code, __ATOMIC_ACQUIRE);
    if ((exit_code & TASK_EXIT_PENDING) && (regs->cs & 3) == 3) {
        task_exit_deferred(exit_code & ~TASK_EXIT_PENDING);
        return;
    }
    if (task_trace_resume(regs)) return;

    sigs = (task_signals_t *)current_task->signal_data;
    if (!sigs) return;
    if (sigs->owner_pid != current_task->pid) return;

    for (sig = 1; sig < NSIG; sig++) {
        bit = 1UL << (sig - 1);
        if (!(__atomic_load_n(&sigs->pending.sig[0], __ATOMIC_ACQUIRE) & bit))
            continue;
        if (sigs->blocked.sig[0] & bit) continue;

        act = get_signal_action(sigs, sig, &default_act);
        if (signal_has_handler(act)) {
            sp = signal_frame_layout(regs, sigs, act, &frame_top,
                                     &fpu_address, &info_address);
            if (sp && signal_frame_writable(regs, sp - 8,
                                            frame_top - sp + 8) == 0)
                return;
        }

        if (!signal_take_pending_info(current_task, bit, signal_info)) continue;
        if (task_trace_signal(regs, sig)) return;
        act = get_signal_action(sigs, sig, &default_act);

        if (act->sa_handler == SIG_IGN) continue;

        if (act->sa_handler == SIG_DFL) {
            switch (sig) {
                case SIGCHLD:
                case SIGURG:
                case SIGWINCH:
                    continue;
                case SIGCONT:
                    continue;
                case SIGTSTP:
                case SIGTTIN:
                case SIGTTOU:
                    if (task_pgrp_orphaned(current_task->pgid ?
                                           current_task->pgid :
                                           current_task->pid))
                        continue;
                    __attribute__((fallthrough));
                case SIGSTOP:
                    task_job_stop(sig);
                    signal_notify_parent_job(current_task);
                    return;
                default:
                    exit_code = TASK_EXIT_SIGNAL | sig;
                    if (task_core_dump(regs, sig)) exit_code |= TASK_WAIT_CORE;
                    task_exit_deferred(exit_code);
                    return;
            }
        }

        sp = signal_frame_layout(regs, sigs, act, &frame_top, &fpu_address,
                                 &info_address);
        memset(&uc, 0, sizeof(uc));
        g = uc.gregs;
        g[UC_R8] = regs->r8;
        g[UC_R9] = regs->r9;
        g[UC_R10] = regs->r10;
        g[UC_R11] = regs->r11;
        g[UC_R12] = regs->r12;
        g[UC_R13] = regs->r13;
        g[UC_R14] = regs->r14;
        g[UC_R15] = regs->r15;
        g[UC_RDI] = regs->rdi;
        g[UC_RSI] = regs->rsi;
        g[UC_RBP] = regs->rbp;
        g[UC_RBX] = regs->rbx;
        g[UC_RDX] = regs->rdx;
        g[UC_RAX] = regs->rax;
        g[UC_RCX] = regs->rcx;
        g[UC_RSP] = regs->rsp;
        g[UC_RIP] = regs->rip;
        g[UC_EFL] = regs->rflags;
        uc.uc_sigmask = sigs->blocked;
        uc.uc_stack = sigs->altstack;
        uc.fpregs = fpu_address;
        restorer = (uint64_t)(uintptr_t)act->sa_restorer;

        if (!sp ||
            (info_address && signal_write_user(info_address, signal_info,
                                               sizeof(signal_info)) < 0) ||
            signal_write_user(sp, &uc, sizeof(uc)) < 0 ||
            (fpu_address && signal_write_user(fpu_address,
                task_fpu_signal_save(current_task),
                task_fpu_frame_size(current_task)) < 0) ||
            signal_write_user(sp - 8, &restorer, sizeof(restorer)) < 0) {
            task_exit_deferred(TASK_EXIT_SIGNAL | sig);
            return;
        }
        if (fpu_address) task_fpu_signal_reset(current_task);

        regs->rdi = (uint64_t)sig;
        if (act->sa_flags & SA_SIGINFO) {
            regs->rsi = info_address;
            regs->rdx = sp;
        }
        regs->rip = (uint64_t)(uintptr_t)act->sa_handler;
        regs->rsp = sp - 8;
        regs->rflags &= ~0x400ULL;

        signal_set_blocked_mask(current_task, sigs->blocked.sig[0] |
            act->sa_mask[0] | ((uint64_t)act->sa_mask[1] << 32) |
            ((act->sa_flags & SA_NODEFER) ? 0 : bit));

        if (act->sa_flags & SA_RESETHAND) {
            default_signal_action(&default_act);
            set_signal_action(sigs, sig, &default_act);
        }

        return;
    }
}

void signals_init_task(task_t *task) {
    task_signals_t *slot;

    if (!task) return;
    if (task->signal_data) {
        slot = (task_signals_t *)task->signal_data;
        free_signal_actions(slot);
        free_signal_queue(slot);
        init_signal_slot(slot, task->pid);
    } else {
        task->signal_data = NULL;
    }
}

void syscalls_signal_init(void) {
    syscall_table_set(SYSCALL_SIGACTION, (void *)(sys_rt_sigaction));
    syscall_table_set(SYSCALL_RT_SIGACTION, (void *)(sys_rt_sigaction));
    syscall_table_set(SYSCALL_SIGPROCMASK, (void *)(sys_rt_sigprocmask));
    syscall_table_set(SYSCALL_RT_SIGPROCMASK, (void *)(sys_rt_sigprocmask));
    syscall_table_set(SYSCALL_RT_SIGPENDING, (void *)(sys_rt_sigpending));
    syscall_table_set(SYSCALL_RT_SIGSUSPEND, (void *)(sys_rt_sigsuspend));
    syscall_table_set(SYSCALL_RT_SIGRETURN, (void *)(sys_rt_sigreturn));
    syscall_table_set(SYSCALL_RT_SIGTIMEDWAIT, (void *)(sys_rt_sigtimedwait));
    syscall_table_set(SYSCALL_RT_SIGQUEUEINFO, (void *)(sys_rt_sigqueueinfo));
    syscall_table_set(SYSCALL_TGKILL, (void *)(sys_tgkill));
    syscall_table_set(SYSCALL_TKILL, (void *)(sys_tkill));
    syscall_table_set(SYSCALL_SIGALTSTACK, (void *)(sys_sigaltstack));
    syscall_table_set(SYSCALL_PAUSE, (void *)(sys_pause));
    syscall_table_set(SYSCALL_SIGRETURN, (void *)(sys_sigreturn));
}
