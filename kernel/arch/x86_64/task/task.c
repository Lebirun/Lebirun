#include <lebirun/pit.h>
#include "task_priv.h"

_Static_assert(sizeof(task_t) == 976, "task size changed");

task_ext_t *task_ext_get(task_t *task, int create) {
    task_ext_t *e;
    if (!task) return NULL;
    e = (task_ext_t *)task->task_ext;
    if (e || !create) return e;
    e = (task_ext_t *)kmalloc(sizeof(task_ext_t));
    if (!e) return NULL;
    memset(e, 0, sizeof(*e));
    task->task_ext = e;
    return e;
}

spinlock_t sched_lock = {0};
int scheduler_initialized = 0;
task_t* bootstrap_task = NULL;
task_t* all_tasks_head = NULL;
int idle_wake_pending;

static char *task_path_copy(const char *path) {
    char *copy;
    size_t size;

    if (!path) return NULL;
    size = strlen(path) + 1;
    copy = kmalloc(size);
    if (copy) memcpy(copy, path, size);
    return copy;
}

int task_set_cwd(task_t *task, const char *cwd) {
    char *copy;
    char *previous;
    const char *visible;
    size_t root_len;

    if (!task || !cwd) return -1;
    lock_scheduler();
    visible = cwd;
    if (task->root) {
        root_len = strlen(task->root);
        if (!strncmp(cwd, task->root, root_len) &&
            (!cwd[root_len] || cwd[root_len] == '/'))
            visible = cwd[root_len] ? cwd + root_len : "/";
    }
    copy = NULL;
    if (strcmp(visible, "/") && !(copy = task_path_copy(visible))) {
        unlock_scheduler();
        return -1;
    }
    previous = task->cwd;
    task->cwd = copy;
    unlock_scheduler();
    kfree(previous);
    return 0;
}

int task_set_root(task_t *task, const char *root) {
    char *copy;
    char *previous;

    if (!task || !root || root[0] != '/') return -1;
    copy = NULL;
    if (root[1] && !(copy = task_path_copy(root))) return -1;
    lock_scheduler();
    previous = task->root;
    task->root = copy;
    unlock_scheduler();
    kfree(previous);
    return 0;
}

int task_copy_cwd(task_t *task, const task_t *source) {
    char *cwd;
    char *root;

    if (!source) return task_set_cwd(task, "/");
    lock_scheduler();
    cwd = task_path_copy(source->cwd);
    root = task_path_copy(source->root);
    if ((source->cwd && !cwd) || (source->root && !root)) {
        unlock_scheduler();
        kfree(cwd);
        kfree(root);
        return -1;
    }
    kfree(task->cwd);
    kfree(task->root);
    task->cwd = cwd;
    task->root = root;
    unlock_scheduler();
    return 0;
}

void task_free_cwd(task_t *task) {
    char *cwd;
    char *root;

    if (!task) return;
    lock_scheduler();
    cwd = task->cwd;
    root = task->root;
    task->cwd = NULL;
    task->root = NULL;
    unlock_scheduler();
    kfree(cwd);
    kfree(root);
}

char *task_cwd_path(const task_t *task, const char *suffix) {
    const char *cwd;
    size_t length;
    size_t suffix_len;
    size_t separator;
    char *path;

    suffix_len = suffix ? strlen(suffix) : 0;
    lock_scheduler();
    cwd = task && task->cwd ? task->cwd : "/";
    length = strlen(cwd);
    separator = suffix_len && cwd[length - 1] != '/';
    path = length > SIZE_MAX - suffix_len - separator - 1 ?
           NULL : kmalloc(length + separator + suffix_len + 1);
    if (path) {
        memcpy(path, cwd, length);
        if (separator) path[length++] = '/';
        if (suffix_len) memcpy(path + length, suffix, suffix_len);
        path[length + suffix_len] = '\0';
    }
    unlock_scheduler();
    return path;
}

struct task_cwd_move {
    struct task_cwd_move *next;
    pid_t pid;
    uint64_t id;
    char *expected;
    char *replacement;
    const char *original;
    const char *root;
    struct vfs_mnt_ns *ns;
};

int task_prepare_cwd_move(const char *from, const char *to,
                          struct task_cwd_move **moves) {
    task_t *task;
    const char *old_path;
    const char *new_path;
    const char *suffix;
    size_t root_len;
    size_t old_len;
    size_t new_len;
    size_t suffix_len;
    struct task_cwd_move *move;

    if (!current_task || !strcmp(from, to)) return 0;
    lock_scheduler();
    for (task = all_tasks_head; task && task_ptr_valid(task); task = task->all_next) {
        if (!task->cwd || task->state == TASK_DEAD ||
            task->mnt_ns != current_task->mnt_ns) continue;
        old_path = from;
        new_path = to;
        if (task->root) {
            root_len = strlen(task->root);
            if (strncmp(from, task->root, root_len) || from[root_len] != '/' ||
                strncmp(to, task->root, root_len) || to[root_len] != '/')
                continue;
            old_path += root_len;
            new_path += root_len;
        }
        old_len = strlen(old_path);
        if (strncmp(task->cwd, old_path, old_len) ||
            (task->cwd[old_len] && task->cwd[old_len] != '/')) continue;
        suffix = task->cwd + old_len;
        suffix_len = strlen(suffix);
        new_len = strlen(new_path);
        move = kmalloc(sizeof(*move));
        if (!move) goto failed;
        move->replacement = new_len > SIZE_MAX - suffix_len - 1 ?
                            NULL : kmalloc(new_len + suffix_len + 1);
        move->expected = task_path_copy(task->cwd);
        move->original = task->cwd;
        move->root = task->root;
        move->ns = task->mnt_ns;
        move->pid = task->pid;
        move->id = task->id;
        move->next = *moves;
        *moves = move;
        if (!move->replacement || !move->expected) goto failed;
        memcpy(move->replacement, new_path, new_len);
        memcpy(move->replacement + new_len, suffix, suffix_len + 1);
    }
    unlock_scheduler();
    return 0;

failed:
    unlock_scheduler();
    return -1;
}

void task_finish_cwd_move(struct task_cwd_move *moves, int moved) {
    struct task_cwd_move *move;
    struct task_cwd_move *next;
    task_t *task;
    char *previous;

    if (moved && moves) {
        lock_scheduler();
        for (move = moves; move; move = move->next) {
            task = task_find(move->pid);
            if (task && task->id == move->id && task->cwd == move->original &&
                task->root == move->root && task->mnt_ns == move->ns &&
                !strcmp(task->cwd, move->expected)) {
                previous = task->cwd;
                task->cwd = move->replacement;
                move->replacement = previous;
            }
        }
        unlock_scheduler();
    }
    while (moves) {
        next = moves->next;
        kfree(moves->expected);
        kfree(moves->replacement);
        kfree(moves);
        moves = next;
    }
}

volatile uint32_t task_deferred_pending = 0;
volatile uint64_t task_context_switches = 0;

static uint64_t next_task_id = 1;
uint64_t task_processes_created;
static pid_t next_kernel_pid = -1;

task_vm_t task_vm_none = { .refs = 1 };

task_vm_t *task_vm_alloc(void) {
    task_vm_t *vm;

    vm = (task_vm_t *)kmalloc(sizeof(task_vm_t));
    if (!vm) return NULL;
    memset(vm, 0, sizeof(task_vm_t));
    vm->refs = 1;
    mutex_init(&vm->lock);
    return vm;
}

void task_vm_share(task_t *child, task_t *parent) {
    child->vm = parent->vm;
    __atomic_add_fetch(&child->vm->refs, 1, __ATOMIC_ACQ_REL);
}

void task_vm_lock(task_t *t) {
    if (t && t->vm) mutex_lock(&t->vm->lock);
}

int task_vm_trylock(task_t *t) {
    return t && t->vm && mutex_trylock(&t->vm->lock);
}

void task_vm_unlock(task_t *t) {
    if (t && t->vm) mutex_unlock(&t->vm->lock);
}
uint64_t task_allocate_id(void) {
    return __atomic_fetch_add(&next_task_id, 1, __ATOMIC_RELAXED);
}

pid_t task_last_id(void) {
    return (pid_t)(__atomic_load_n(&next_task_id, __ATOMIC_RELAXED) - 1);
}

pid_t getpid(void) {
    if (!current_task) return 0;
    return current_task->thread ? current_task->ppid : current_task->pid;
}

int task_ptr_valid(task_t *t) {
    uint64_t a;

    if (!t) return 0;
    a = (uint64_t)t;
    if ((a & 0xFFFF0000u) == 0xFEFE0000u) return 0;
    if (a < KERNEL_VMA) return 0;
    return 1;
}

task_t* task_find(pid_t pid) {
    task_t *t;

    lock_scheduler();
    t = all_tasks_head;
    while (t) {
        if (!task_ptr_valid(t)) break;
        if (t->pid == pid) {
            unlock_scheduler();
            return t;
        }
        t = t->all_next;
    }
    unlock_scheduler();
    return NULL;
}

task_t* task_find_retain(pid_t pid) {
    task_t *t;

    lock_scheduler();
    t = all_tasks_head;
    while (t) {
        if (!task_ptr_valid(t)) break;
        if (t->pid == pid) {
            t->refs++;
            unlock_scheduler();
            return t;
        }
        t = t->all_next;
    }
    unlock_scheduler();
    return NULL;
}

void task_release_ref(task_t *t) {
    if (!t || !task_ptr_valid(t)) return;
    lock_scheduler();
    t->refs--;
    unlock_scheduler();
}

int task_find_from_irq(pid_t pid, task_t **result) {
    task_t *t;

    if (!result) return 0;
    *result = NULL;
    if (!spin_trylock(&sched_lock)) return 0;
    t = all_tasks_head;
    while (t) {
        if (!task_ptr_valid(t)) break;
        if (t->pid == pid) {
            *result = t;
            break;
        }
        t = t->all_next;
    }
    spin_unlock(&sched_lock);
    return 1;
}

task_t* task_find_by_pml4(uint64_t pml4_phys) {
    task_t *t;

    if (!pml4_phys) return NULL;
    t = all_tasks_head;
    while (t) {
        if (!task_ptr_valid(t)) break;
        if (t->pml4_phys == pml4_phys) {
            return t;
        }
        t = t->all_next;
    }
    return NULL;
}

void KERNEL_INIT init_tasks(void) {
    uint64_t boot_rsp = 0;
    task_t *initial_task;

    initial_task = (task_t*)kmalloc(sizeof(task_t));
    bootstrap_task = initial_task;
    task_set_current(initial_task);
    memset(current_task, 0, sizeof(task_t));
    current_task->vm = &task_vm_none;
    fpu_init_default_state();
    current_task->id = 0;
    current_task->pid = 0;
    strcpy(current_task->name, "idle");
    current_task->state = TASK_RUNNING;
    current_task->running_cpu = 0;
    current_task->cr3 = read_cr3();
    current_task->next = current_task;
    current_task->rq_prev = current_task;
    current_task->time_slice = SCHED_DEFAULT_TIMESLICE;
    current_task->base_time_slice = SCHED_DEFAULT_TIMESLICE;
    current_task->nice_value = 0;
    current_task->sched_policy = TASK_SCHED_OTHER;
    current_task->sched_priority = 0;
    current_task->stack_size = 0;
    
    current_task->kernel_stack_base = NULL;
    current_task->kernel_stack_size = 0;

    current_task->wake_deadline_ns = 0;
    current_task->sleep_next = NULL;
    current_task->in_sleep_queue = 0;
    current_task->in_wait_queue = 0;
    current_task->wait_next = NULL;
    current_task->waiting_queue = NULL;
    current_task->join_target = NULL;
    waitq_init(&current_task->join_waiters);
    current_task->join_refs = 0;
    current_task->exit_code = 0;
    current_task->syscall_frame = NULL;
    asm volatile ("mov %%rsp, %0" : "=r" (boot_rsp));
    current_task->regs.rsp = boot_rsp;
    
    tss_set_rsp0(boot_rsp);

    current_task->regs.rip = 0;
    current_task->regs.rflags = 0x202;
    current_task->regs.cs = 0x08;
    current_task->regs.ds = current_task->regs.es = 0x10;
    current_task->vring_minor = 0;
    current_task->is_kernel_task = false;
    current_task->affinity64 = 0xFFFFFFFFFFFFFFFFULL;
    current_task->affinity_nwords = -1;
    current_task->vruntime = 0;
    all_tasks_head = current_task;
    current_task->all_next = NULL;

    {
        cpu_info_t *bsp;
        bsp = smp_this_cpu();
        bsp->running_task = current_task;
        bsp->rq_head = current_task;
        bsp->rq_tail = current_task;
        bsp->nr_running = 1;
        bsp->idle_frame = NULL;
        bsp->scheduler_lock_depth = 0;
        bsp->sched_saved_rflags = 0;
        bsp->schedule_force = 0;
    }
    
    scheduler_initialized = 1;
}

task_t* KERNEL_INIT create_task(void (*entry)(void),
                                task_state_t initial_state,
                                bool user_mode) {
    return create_task_with_cr3(entry, initial_state, user_mode, read_cr3());
}

task_t* KERNEL_INIT create_task_with_cr3(void (*entry)(void),
                                         task_state_t initial_state,
                                         bool user_mode, uint64_t cr3) {
    uint8_t *kernel_stack_base;
    uint64_t *krsp;
    uint64_t user_rsp;
    task_t *new_task;
    registers_t *frame;

    if (!entry) return NULL;

    new_task = (task_t*)kmalloc(sizeof(task_t));
    kernel_stack_base = kstack_alloc();
    if (!new_task || !kernel_stack_base) {
        printf("Task alloc fail!\n");
        if (new_task) kfree(new_task);
        if (kernel_stack_base) kstack_free(kernel_stack_base);
        return NULL;
    }
    memset(new_task, 0, sizeof(task_t));
    new_task->vm = user_mode ? task_vm_alloc() : &task_vm_none;
    if (!new_task->vm) {
        kfree(new_task);
        kstack_free(kernel_stack_base);
        return NULL;
    }
    if (user_mode && task_set_cwd(new_task, "/") != 0) {
        kfree(new_task->vm);
        kfree(new_task);
        kstack_free(kernel_stack_base);
        return NULL;
    }
    if (user_mode && task_init_fpu_state(new_task) != 0) {
        printf("Task fpu alloc fail!\n");
        task_free_cwd(new_task);
        kfree(new_task->vm);
        kfree(new_task);
        kstack_free(kernel_stack_base);
        return NULL;
    }
    if (user_mode) task_init_fds(new_task);

    lock_scheduler();
    if (user_mode) {
        new_task->id = task_allocate_id();
        new_task->pid = (pid_t)new_task->id;
    } else {
        new_task->id = 0x8000000000000000ULL |
                       (uint64_t)(-(int64_t)next_kernel_pid);
        new_task->pid = next_kernel_pid;
        next_kernel_pid--;
    }
    unlock_scheduler();

    creds_init_task(new_task);
    new_task->creation_mask = 022;
    signals_init_task(new_task);

    new_task->start_tick = tick_count;
    new_task->state = initial_state;
    new_task->next = NULL;
    new_task->cr3 = cr3;
    new_task->console_id = -1; 
    new_task->running_cpu = -1;
    new_task->time_slice = SCHED_DEFAULT_TIMESLICE;
    new_task->base_time_slice = SCHED_DEFAULT_TIMESLICE;
    new_task->nice_value = 0;
    new_task->sched_policy = TASK_SCHED_OTHER;
    new_task->sched_priority = 0;
    new_task->stack_size = 0;
    new_task->kernel_stack_base = kernel_stack_base;
    new_task->kernel_stack_size = KSTACK_USABLE_SIZE;
    new_task->wake_deadline_ns = 0;
    new_task->sleep_next = NULL;
    new_task->in_sleep_queue = 0;
    new_task->in_wait_queue = 0;
    new_task->wait_next = NULL;
    new_task->waiting_queue = NULL;
    new_task->join_target = NULL;
    waitq_init(&new_task->join_waiters);
    new_task->join_refs = 0;
    new_task->refs = 0;
    new_task->exit_code = 0;
    new_task->waiting_for_any_child = 0;
    new_task->is_user = user_mode;
    new_task->syscall_frame = NULL;
    new_task->vring_minor = 0;
    new_task->is_kernel_task = false;
    new_task->affinity64 = 0xFFFFFFFFFFFFFFFFULL;
    new_task->affinity_nwords = -1;
    new_task->vruntime = 0;

    if (user_mode) {
        krsp = (uint64_t*)(kernel_stack_base + KSTACK_USABLE_SIZE);
        
        user_rsp = USER_STACK_INIT_ESP;
        
        *--krsp = 0x23;
        *--krsp = user_rsp;
        *--krsp = 0x202;
        *--krsp = 0x1B;
        *--krsp = (uint64_t)entry;
        
        *--krsp = 0;
        *--krsp = 0;
        
        *--krsp = 0;
        *--krsp = 0;
        *--krsp = 0;
        *--krsp = 0;
        *--krsp = 0;
        *--krsp = 0;
        *--krsp = 0;
        
        *--krsp = 0;
        *--krsp = 0;
        *--krsp = 0;
        *--krsp = 0;
        *--krsp = 0;
        *--krsp = 0;
        *--krsp = 0;
        *--krsp = 0;
        *--krsp = 0;
        
        *--krsp = 0x23;
        *--krsp = 0x23;
        *--krsp = cr3;
        *--krsp = cr3;

        new_task->regs.rsp = (uint64_t)krsp;
        new_task->regs.rip = (uint64_t)entry;
        new_task->regs.rflags = 0x202;
        new_task->regs.cs = 0x1B;
        new_task->regs.ds = new_task->regs.es = 0x23;
        new_task->vm->user_brk = 0;
        new_task->vm->user_brk_start = 0;
        new_task->vm->mmap_next_addr = task_random_mmap_base();
        
    } else {
        frame = (registers_t *)(kernel_stack_base + KSTACK_USABLE_SIZE - sizeof(registers_t));
        memset(frame, 0, sizeof(registers_t));
        frame->return_cr3 = cr3;
        frame->entry_cr3 = cr3;
        frame->es = 0x10;
        frame->ds = 0x10;
        frame->int_no = 48;
        frame->rip = (uint64_t)entry;
        frame->cs = 0x08;
        frame->rflags = 0x202;
        frame->rsp = (uint64_t)(kernel_stack_base + KSTACK_USABLE_SIZE);
        frame->ss = 0x10;
        new_task->regs.rsp = (uint64_t)frame;
        new_task->regs.rip = (uint64_t)entry;
        new_task->regs.rflags = 0x202;
        new_task->regs.cs = 0x08;
        new_task->regs.ds = new_task->regs.es = 0x10;
    }

    lock_scheduler();
    new_task->all_next = all_tasks_head;
    if (all_tasks_head) all_tasks_head->all_prev = new_task;
    all_tasks_head = new_task;
    if (user_mode) __atomic_add_fetch(&task_processes_created, 1, __ATOMIC_RELAXED);
    unlock_scheduler();

    return new_task;
}

task_t* KERNEL_INIT create_kernel_task(void (*entry)(void),
                                       task_state_t initial_state) {
    task_t *t;

    t = create_task(entry, initial_state, false);
    if (!t) return NULL;
    t->is_kernel_task = true;
    return t;
}

bool task_is_kernel_pid(int32_t pid) {
    return pid < 0;
}

void task_set_vring(task_t *task, uint8_t vring_minor) {
    uint64_t stack_base;
    uint64_t stack_end;
    vring_t *ring;

    if (!task) return;
    task->vring_minor = vring_minor;
    task->is_kernel_task = (vring_minor != 0);

    if (vring_minor != 0 && !task->is_user && task->kernel_stack_base && task->kernel_stack_size) {
        stack_base = (uint64_t)task->kernel_stack_base;
        stack_end = stack_base + task->kernel_stack_size;
        vring_add_region(vring_minor, stack_base, stack_end, VRING_PERM_READ | VRING_PERM_WRITE);
    }

    if (vring_minor != 0 && !task->is_user) {
        ring = vring_get(vring_minor);
        if (ring && ring->vring_pml4) {
            task->pml4_phys = ring->vring_pml4;
        }
    }
}

static int cached_proc_count = 1;
static int cached_runnable = 1;
static int cached_total = 1;
static uint64_t load_average[3];
static uint64_t load_tick;

void task_update_cached_stats(void) {
    static const unsigned int decay[] = {1884, 2014, 2037};
    task_t *t;
    int count, total, running, i;
    uint64_t now, period, average;

    if (!spin_trylock(&sched_lock)) return;
    count = 0;
    total = 0;
    running = 0;
    for (t = all_tasks_head; t && task_ptr_valid(t); t = t->all_next) {
        if (t->state == TASK_DEAD) continue;
        count++;
        if (t->pid != 0) total++;
        if (t->pid != 0 && (t->state == TASK_RUNNING || t->state == TASK_READY))
            running++;
    }
    __atomic_store_n(&cached_proc_count, count > 0 ? count : 1, __ATOMIC_RELAXED);
    cached_runnable = running;
    cached_total = total;
    now = tick_count;
    period = (pit_freq ? pit_freq : 1000) * 5;
    if (now - load_tick >= period) {
        for (i = 0; i < 3; i++) {
            average = load_average[i];
            load_average[i] = (average * decay[i] +
                               (uint64_t)running * 2048 * (2048 - decay[i]) + 1024) / 2048;
        }
        load_tick = now;
    }
    spin_unlock(&sched_lock);
}

void task_get_load_stats(uint64_t averages[3], int *running, int *total) {
    int i;

    lock_scheduler();
    for (i = 0; i < 3; i++) averages[i] = (load_average[i] * 100 + 1024) / 2048;
    *running = cached_runnable;
    *total = cached_total;
    unlock_scheduler();
}

void task_get_cached_stats(int *proc_count, int *unused1, int *unused2, pid_t *unused3) {
    if (proc_count) *proc_count = __atomic_load_n(&cached_proc_count, __ATOMIC_RELAXED);
    (void)unused1;
    (void)unused2;
    (void)unused3;
}
