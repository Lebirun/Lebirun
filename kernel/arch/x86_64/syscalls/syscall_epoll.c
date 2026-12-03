#include "syscall_defs.h"
#include <lebirun/task.h>
#include <lebirun/mutex.h>
#include <lebirun/inotify.h>
#include <lebirun/mem_map.h>
#include <lebirun/rtc.h>
#include <lebirun/evdev.h>

#define EPOLL_INIT_COUNT 1
#define EVENTFD_INIT_COUNT 1
#define TIMERFD_INIT_COUNT 1
#define SIGNALFD_INIT_COUNT 1

#define EPOLL_BASE_FD    0x40000000
#define EVENTFD_BASE_FD  0x50000000
#define TIMERFD_BASE_FD  0x60000000
#define SIGNALFD_BASE_FD 0x70000000
#define SIGNALFD_END_FD  0x78000000

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

#define EPOLLIN     0x001
#define EPOLLPRI    0x002
#define EPOLLOUT    0x004
#define EPOLLERR    0x008
#define EPOLLHUP    0x010
#define EPOLLRDNORM 0x040
#define EPOLLRDBAND 0x080
#define EPOLLWRNORM 0x100
#define EPOLLWRBAND 0x200
#define EPOLLMSG    0x400
#define EPOLLRDHUP  0x2000
#define EPOLLONESHOT 0x40000000
#define EPOLLET     0x80000000
#define EPOLL_CLOEXEC 0x80000

#define FUTEX_WAIT          0
#define FUTEX_WAKE          1
#define FUTEX_FD            2
#define FUTEX_REQUEUE       3
#define FUTEX_CMP_REQUEUE   4
#define FUTEX_WAKE_OP       5
#define FUTEX_LOCK_PI       6
#define FUTEX_UNLOCK_PI     7
#define FUTEX_TRYLOCK_PI    8
#define FUTEX_WAIT_BITSET   9
#define FUTEX_WAKE_BITSET   10
#define FUTEX_PRIVATE_FLAG  128
#define FUTEX_CLOCK_REALTIME 256
#define FUTEX_BITSET_MATCH_ANY 0xFFFFFFFFU
#define FUTEX_WAITERS          0x80000000U
#define FUTEX_OWNER_DIED       0x40000000U
#define FUTEX_TID_MASK         0x3FFFFFFFU
#define FUTEX_OP_SET           0
#define FUTEX_OP_ADD           1
#define FUTEX_OP_OR            2
#define FUTEX_OP_ANDN          3
#define FUTEX_OP_XOR           4
#define FUTEX_OP_ARG_SHIFT     8

#define EFD_SEMAPHORE 1
#define EFD_CLOEXEC   0x80000
#define EFD_NONBLOCK  0x800

typedef struct {
    uint32_t events;
    union {
        void *ptr;
        int fd;
        uint32_t u32;
        uint64_t u64;
    } data;
} __attribute__((packed)) epoll_event_t;

typedef struct {
    int fd;
    uint32_t events;
    uint32_t last_ready;
    int poll_fd;
    uint64_t identity;
    uint64_t last_input;
    uint64_t last_output;
    epoll_event_t event;
    int active;
    pid_t special_owner;
    uint32_t pending_events;
    int *delivery;
} epoll_fd_entry_t;

typedef struct epoll_binding {
    uint64_t table;
    int flags;
    struct epoll_binding *next;
} epoll_binding_t;

typedef struct {
    epoll_binding_t *bindings;
    epoll_fd_entry_t *fds;
    int fd_count;
    int fd_capacity;
    int next_ready;
    int delivery_waiting;
    int special_watches;
    uint64_t generation;
} epoll_instance_t;

typedef struct {
    epoll_binding_t *bindings;
    uint64_t identity;
    uint64_t counter;
    uint64_t read_sequence;
    uint64_t write_sequence;
    int nonblock;
    int semaphore;
} eventfd_instance_t;

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} event_timespec_t;

typedef struct {
    event_timespec_t it_interval;
    event_timespec_t it_value;
} event_itimerspec_t;

typedef struct {
    uint32_t ssi_signo;
    int32_t ssi_errno;
    int32_t ssi_code;
    uint32_t ssi_pid;
    uint32_t ssi_uid;
    int32_t ssi_fd;
    uint32_t ssi_tid;
    uint32_t ssi_band;
    uint32_t ssi_overrun;
    uint32_t ssi_trapno;
    int32_t ssi_status;
    int32_t ssi_int;
    uint64_t ssi_ptr;
    uint64_t ssi_utime;
    uint64_t ssi_stime;
    uint64_t ssi_addr;
    uint8_t padding[48];
} event_signalfd_info_t;

_Static_assert(sizeof(epoll_event_t) == 12, "epoll event ABI");
_Static_assert(sizeof(event_signalfd_info_t) == 128, "signalfd ABI");

typedef struct {
    int in_use;
    pid_t owner_pid;
    int flags;
    uint64_t interval_ticks;
    uint64_t next_tick;
} timerfd_instance_t;

typedef struct {
    int in_use;
    pid_t owner_pid;
    int flags;
    uint64_t mask;
} signalfd_instance_t;

static epoll_instance_t *epoll_instances = NULL;
static int epoll_capacity = 0;
static int epoll_count;
static uint64_t epoll_generation;
static mutex_t epoll_lock;

static eventfd_instance_t *eventfds = NULL;
static int eventfd_capacity = 0;
static int eventfd_count;
static uint64_t eventfd_generation;
static mutex_t eventfd_lock;
static timerfd_instance_t *timerfds = NULL;
static int timerfd_capacity = 0;
static mutex_t timerfd_lock;
static signalfd_instance_t *signalfds = NULL;
static int signalfd_capacity = 0;
static mutex_t signalfd_lock;

extern volatile uint64_t tick_count;
extern uint64_t pit_freq;

static int epoll_grow(void) {
    epoll_instance_t *new_arr;
    int new_cap;

    new_arr = krealloc_grow_array(epoll_instances, epoll_capacity, &new_cap,
                                  EPOLL_INIT_COUNT, sizeof(*new_arr));
    if (!new_arr) return -1;
    epoll_instances = new_arr;
    epoll_capacity = new_cap;
    return 0;
}

static int eventfd_grow(void) {
    eventfd_instance_t *new_arr;
    int new_cap;

    new_arr = krealloc_grow_array(eventfds, eventfd_capacity, &new_cap,
                                  EVENTFD_INIT_COUNT, sizeof(*new_arr));
    if (!new_arr) return -1;
    eventfds = new_arr;
    eventfd_capacity = new_cap;
    return 0;
}

static int timerfd_grow(void) {
    timerfd_instance_t *new_array;
    int new_capacity;

    new_array = krealloc_grow_array(timerfds, timerfd_capacity, &new_capacity,
                                    TIMERFD_INIT_COUNT, sizeof(*new_array));
    if (!new_array) return -1;
    timerfds = new_array;
    timerfd_capacity = new_capacity;
    return 0;
}

static int signalfd_grow(void) {
    signalfd_instance_t *new_array;
    int new_capacity;

    new_array = krealloc_grow_array(signalfds, signalfd_capacity,
                                    &new_capacity, SIGNALFD_INIT_COUNT,
                                    sizeof(*new_array));
    if (!new_array) return -1;
    signalfds = new_array;
    signalfd_capacity = new_capacity;
    return 0;
}

static int timerfd_allocate(void) {
    int index;

    for (index = 0; index < timerfd_capacity; index++) {
        if (!timerfds[index].in_use) return index;
    }
    if (timerfd_grow() < 0) return -1;
    return timerfd_capacity / 2;
}

static int signalfd_allocate(void) {
    int index;

    for (index = 0; index < signalfd_capacity; index++) {
        if (!signalfds[index].in_use) return index;
    }
    if (signalfd_grow() < 0) return -1;
    return signalfd_capacity / 2;
}

static uint64_t timespec_to_ticks(const event_timespec_t *value) {
    uint64_t seconds;
    uint64_t nanoseconds;
    uint64_t ticks;
    uint64_t partial;

    if (!value || value->tv_sec < 0 || value->tv_nsec < 0 ||
        value->tv_nsec >= 1000000000LL || pit_freq == 0) return UINT64_MAX;
    seconds = (uint64_t)value->tv_sec;
    nanoseconds = (uint64_t)value->tv_nsec;
    if (seconds > UINT64_MAX / pit_freq) return UINT64_MAX;
    ticks = seconds * pit_freq;
    if (nanoseconds != 0) {
        if (nanoseconds > (UINT64_MAX - 999999999ULL) / pit_freq)
            return UINT64_MAX;
        partial = (nanoseconds * pit_freq + 999999999ULL) / 1000000000ULL;
        if (partial > UINT64_MAX - ticks) return UINT64_MAX;
        ticks += partial;
    }
    return ticks;
}

static void ticks_to_timespec(uint64_t ticks, event_timespec_t *value) {
    if (!value || pit_freq == 0) return;
    value->tv_sec = (int64_t)(ticks / pit_freq);
    value->tv_nsec = (int64_t)(((ticks % pit_freq) * 1000000000ULL) /
                               pit_freq);
}

static uint64_t timerfd_expirations(timerfd_instance_t *timer, int consume) {
    uint64_t expirations;
    uint64_t elapsed;

    if (!timer || timer->next_tick == 0 || tick_count < timer->next_tick)
        return 0;
    expirations = 1;
    if (timer->interval_ticks != 0) {
        elapsed = tick_count - timer->next_tick;
        expirations += elapsed / timer->interval_ticks;
        if (consume) timer->next_tick += expirations * timer->interval_ticks;
    } else if (consume) {
        timer->next_tick = 0;
    }
    return expirations;
}

uint64_t event_descriptor_wait_timeout(uint64_t timeout_ticks,
                                       uint64_t timer_deadline) {
    uint64_t now;
    uint64_t remaining;

    if (timer_deadline == UINT64_MAX) return timeout_ticks;
    now = tick_count;
    remaining = timer_deadline > now ? timer_deadline - now : 1;
    return remaining < timeout_ticks ? remaining : timeout_ticks;
}

static epoll_binding_t **descriptor_binding(epoll_binding_t **link,
                                             uint64_t table) {
    for (; *link; link = &(*link)->next)
        if ((*link)->table == table) break;
    return link;
}

static int descriptor_remove_binding(epoll_binding_t **head, uint64_t table) {
    epoll_binding_t **link;
    epoll_binding_t *binding;

    link = descriptor_binding(head, table);
    binding = *link;
    if (!binding) return 0;
    *link = binding->next;
    kfree(binding);
    return 1;
}

static int epoll_remove_binding(epoll_instance_t *ep, uint64_t table) {
    if (!descriptor_remove_binding(&ep->bindings, table)) return 0;
    if (!ep->bindings) {
        kfree(ep->fds);
        memset(ep, 0, sizeof(*ep));
        epoll_count--;
    }
    return 1;
}

static int eventfd_remove_binding(eventfd_instance_t *event, uint64_t table) {
    if (!descriptor_remove_binding(&event->bindings, table)) return 0;
    if (!event->bindings) {
        memset(event, 0, sizeof(*event));
        eventfd_count--;
    }
    return 1;
}

int eventfd_copy_table(uint64_t source, uint64_t target, int exec) {
    epoll_binding_t *binding;
    epoll_binding_t *copy;
    int i;

    mutex_lock(&eventfd_lock);
    for (i = 0; i < eventfd_capacity; i++) {
        binding = *descriptor_binding(&eventfds[i].bindings, source);
        if (!binding || (exec && (binding->flags & EFD_CLOEXEC))) continue;
        copy = kmalloc(sizeof(*copy));
        if (!copy) {
            while (i > 0) eventfd_remove_binding(&eventfds[--i], target);
            mutex_unlock(&eventfd_lock);
            return -ENOMEM;
        }
        copy->table = target;
        copy->flags = binding->flags;
        copy->next = eventfds[i].bindings;
        eventfds[i].bindings = copy;
    }
    mutex_unlock(&eventfd_lock);
    return 0;
}

static int eventfd_update_table(uint64_t table, unsigned int first,
                                unsigned int last, int cloexec, int exec) {
    epoll_binding_t *binding;
    unsigned int begin;
    unsigned int end;
    int changed;
    int i;

    if (!table || last < EVENTFD_BASE_FD || first >= TIMERFD_BASE_FD) return 0;
    changed = 0;
    mutex_lock(&eventfd_lock);
    begin = first < EVENTFD_BASE_FD ? 0 : first - EVENTFD_BASE_FD;
    end = last - EVENTFD_BASE_FD + 1;
    if (end > (unsigned int)eventfd_capacity) end = eventfd_capacity;
    for (i = (int)begin; i < (int)end; i++) {
        if (cloexec || exec) {
            binding = *descriptor_binding(&eventfds[i].bindings, table);
            if (!binding) continue;
            if (cloexec) {
                binding->flags |= EFD_CLOEXEC;
                continue;
            }
            if (!(binding->flags & EFD_CLOEXEC)) continue;
        }
        changed |= eventfd_remove_binding(&eventfds[i], table);
    }
    if (!eventfd_count) {
        kfree(eventfds);
        eventfds = NULL;
        eventfd_capacity = 0;
    }
    mutex_unlock(&eventfd_lock);
    if (changed) descriptor_ready_notify();
    return changed;
}

static uint64_t eventfd_identity(int fd, uint64_t table) {
    uint64_t identity;
    int index;

    if (fd < EVENTFD_BASE_FD || fd >= TIMERFD_BASE_FD) return 0;
    index = fd - EVENTFD_BASE_FD;
    identity = 0;
    mutex_lock(&eventfd_lock);
    if (index < eventfd_capacity && *descriptor_binding(&eventfds[index].bindings, table))
        identity = eventfds[index].identity;
    mutex_unlock(&eventfd_lock);
    return identity;
}

static void epoll_release_empty_array(void) {
    if (epoll_count) return;
    kfree(epoll_instances);
    epoll_instances = NULL;
    epoll_capacity = 0;
}

int epoll_copy_table(uint64_t source, uint64_t target, int exec) {
    epoll_instance_t *ep;
    epoll_binding_t *binding;
    epoll_binding_t *copy;
    int i;

    mutex_lock(&epoll_lock);
    for (i = 0; i < epoll_capacity; i++) {
        ep = &epoll_instances[i];
        binding = *descriptor_binding(&ep->bindings, source);
        if (!binding || (exec && (binding->flags & EPOLL_CLOEXEC))) continue;
        copy = kmalloc(sizeof(*copy));
        if (!copy) {
            while (i > 0) epoll_remove_binding(&epoll_instances[--i], target);
            mutex_unlock(&epoll_lock);
            return -ENOMEM;
        }
        copy->table = target;
        copy->flags = binding->flags;
        copy->next = ep->bindings;
        ep->bindings = copy;
    }
    mutex_unlock(&epoll_lock);
    return 0;
}

static void epoll_update_table(uint64_t table, unsigned int first,
                               unsigned int last, int cloexec, int exec) {
    epoll_instance_t *ep;
    epoll_binding_t *binding;
    unsigned int fd;
    int changed;
    int i;

    if (!table || last < EPOLL_BASE_FD || first >= EVENTFD_BASE_FD) return;
    changed = 0;
    mutex_lock(&epoll_lock);
    for (i = 0; i < epoll_capacity; i++) {
        fd = EPOLL_BASE_FD + i;
        if (fd < first || fd > last) continue;
        ep = &epoll_instances[i];
        if (cloexec || exec) {
            binding = *descriptor_binding(&ep->bindings, table);
            if (!binding) continue;
            if (cloexec) {
                binding->flags |= EPOLL_CLOEXEC;
                continue;
            }
            if (!(binding->flags & EPOLL_CLOEXEC)) continue;
        }
        changed |= epoll_remove_binding(ep, table);
    }
    if (changed) epoll_release_empty_array();
    mutex_unlock(&epoll_lock);
    if (changed) descriptor_ready_notify();
}

void epoll_close_table(uint64_t table) {
    epoll_update_table(table, 0, UINT32_MAX, 0, 0);
    eventfd_update_table(table, 0, UINT32_MAX, 0, 0);
}

static epoll_instance_t *get_epoll(int fd, uint64_t table) {
    int idx;

    if (fd < EPOLL_BASE_FD || fd >= EVENTFD_BASE_FD || !table) return NULL;
    idx = fd - EPOLL_BASE_FD;
    if (idx >= epoll_capacity || !*descriptor_binding(&epoll_instances[idx].bindings, table))
        return NULL;
    return &epoll_instances[idx];
}

extern int socket_poll_events(int fd);
extern uint64_t socket_poll_key(int fd);
extern int is_socket_fd(int fd);

static int sys_epoll_create1(int flags) {
    epoll_binding_t *binding;
    uint64_t table;
    int idx;
    int locked;
    int result;

    if (flags & ~EPOLL_CLOEXEC) return -EINVAL;
    binding = kmalloc(sizeof(*binding));
    if (!binding) return -ENOMEM;

    locked = task_fd_lock(current_task);
    table = task_fd_table_id(current_task);
    result = -EBADF;
    if (table) {
        mutex_lock(&epoll_lock);
        for (idx = 0; idx < epoll_capacity; idx++)
            if (!epoll_instances[idx].bindings) break;
        result = -EMFILE;
        if (idx < EVENTFD_BASE_FD - EPOLL_BASE_FD &&
            (idx < epoll_capacity || epoll_grow() == 0)) {
            binding->table = table;
            binding->flags = flags;
            binding->next = NULL;
            epoll_instances[idx].bindings = binding;
            epoll_instances[idx].generation = ++epoll_generation;
            epoll_count++;
            result = EPOLL_BASE_FD + idx;
        }
        mutex_unlock(&epoll_lock);
    }
    task_fd_unlock(locked);
    if (result < 0) kfree(binding);
    return result;
}

static int sys_epoll_create(int size) {
    if (size <= 0) return -EINVAL;
    return sys_epoll_create1(0);
}

static void epoll_trim_watches(epoll_instance_t *ep) {
    epoll_fd_entry_t *smaller;

    if (ep->fd_count == 0) {
        kfree(ep->fds);
        ep->fds = NULL;
        ep->fd_capacity = 0;
    } else if (ep->fd_count <= ep->fd_capacity / 4) {
        smaller = krealloc(ep->fds, ep->fd_count * sizeof(*smaller));
        if (smaller) {
            ep->fds = smaller;
            ep->fd_capacity = ep->fd_count;
        }
    }
}

static void epoll_delete_watch(epoll_instance_t *ep, int index) {
    int i;

    if (!ep->fds[index].identity) ep->special_watches--;
    if (ep->fds[index].delivery) *ep->fds[index].delivery = -1;
    ep->fd_count--;
    for (i = index; i < ep->fd_count; i++) {
        ep->fds[i] = ep->fds[i + 1];
        if (ep->fds[i].delivery) *ep->fds[i].delivery = i;
    }
    if (index < ep->next_ready) ep->next_ready--;
    if (ep->next_ready == ep->fd_count) ep->next_ready = 0;
}

static void epoll_compact_watches(epoll_instance_t *ep, pid_t pid,
                                  int closed_fd) {
    epoll_fd_entry_t *watch;
    int source;
    int target;

    target = 0;
    for (source = 0; source < ep->fd_count; source++) {
        watch = &ep->fds[source];
        if (watch->poll_fd < 0 ||
            (!watch->identity && pid && watch->special_owner == pid &&
             (closed_fd == -1 || watch->fd == closed_fd))) {
            if (!watch->identity) ep->special_watches--;
            if (watch->delivery) *watch->delivery = -1;
            if (target < ep->next_ready) ep->next_ready--;
            continue;
        }
        if (target != source) {
            if (watch->delivery) *watch->delivery = target;
            ep->fds[target] = *watch;
        }
        target++;
    }
    if (target == ep->fd_count) return;
    ep->fd_count = target;
    if (ep->next_ready == target) ep->next_ready = 0;
    epoll_trim_watches(ep);
}

static int epoll_watch_fd(epoll_fd_entry_t *watch) {
    task_fd_t *descriptor;
    int fd;

    if (!watch->identity) return watch->fd;
    if (watch->fd >= EVENTFD_BASE_FD && watch->fd < TIMERFD_BASE_FD)
        return eventfd_identity(watch->fd, task_fd_table_id(current_task)) ==
               watch->identity ? watch->fd : -1;
    descriptor = task_fd_get(current_task, watch->poll_fd);
    if (descriptor && descriptor->identity == watch->identity)
        return watch->poll_fd;
    for (fd = 0; fd < current_task->fds_capacity; fd++) {
        descriptor = task_fd_get(current_task, fd);
        if (descriptor && descriptor->identity == watch->identity) {
            watch->poll_fd = fd;
            return fd;
        }
    }
    return -1;
}

static int sys_epoll_ctl(int epfd, const char *op_ptr, int fd) {
    int op;
    int locked;
    int result;
    int copied;
    epoll_instance_t *ep;
    task_fd_t *descriptor;
    uint64_t identity;
    uint64_t table;
    int found;
    int i;
    int new_cap;
    epoll_fd_entry_t *new_fds;
    epoll_fd_entry_t *watch;
    epoll_event_t requested_event;
    epoll_event_t *event_ptr;

    op = (int)(uintptr_t)op_ptr;
    if (op != EPOLL_CTL_ADD && op != EPOLL_CTL_MOD && op != EPOLL_CTL_DEL)
        return -EINVAL;
    if (fd == epfd) return -EINVAL;
    copied = 1;
    if (op != EPOLL_CTL_DEL) {
        event_ptr = current_task && current_task->syscall_frame ?
                    (epoll_event_t *)(uintptr_t)current_task->syscall_frame->rsi :
                    NULL;
        copied = event_ptr && copy_from_user(&requested_event, event_ptr,
                                              sizeof(requested_event)) == 0;
    }

    locked = task_fd_lock(current_task);
    table = task_fd_table_id(current_task);
    mutex_lock(&epoll_lock);
    result = -EBADF;
    ep = get_epoll(epfd, table);
    if (!ep) goto out;
    descriptor = task_fd_get(current_task, fd);
    if (!descriptor && event_descriptor_poll(fd) < 0) goto out;
    if (!copied) {
        result = -EFAULT;
        goto out;
    }
    identity = descriptor ? descriptor->identity : eventfd_identity(fd, table);
    found = -1;
    for (i = 0; i < ep->fd_count;) {
        if (ep->fds[i].fd == fd) {
            if (ep->fds[i].identity == identity &&
                (identity || ep->fds[i].special_owner == current_task->pid)) {
                found = i;
                break;
            }
            if (!ep->bindings->next && epoll_watch_fd(&ep->fds[i]) < 0) {
                epoll_delete_watch(ep, i);
                continue;
            }
        }
        i++;
    }

    if (op == EPOLL_CTL_ADD) {
        result = -EEXIST;
        if (found >= 0) goto trim_watches;
        if (ep->fd_count == ep->fd_capacity) {
            new_fds = krealloc_grow_array(ep->fds, ep->fd_capacity,
                                         &new_cap, 1, sizeof(*new_fds));
            result = -ENOMEM;
            if (!new_fds) goto trim_watches;
            ep->fds = new_fds;
            ep->fd_capacity = new_cap;
        }
        found = ep->fd_count++;
        if (!identity) ep->special_watches++;
    } else {
        result = -ENOENT;
        if (found < 0) goto trim_watches;
    }

    if (op == EPOLL_CTL_DEL) {
        epoll_delete_watch(ep, found);
    } else {
        watch = &ep->fds[found];
        if (op == EPOLL_CTL_MOD && watch->delivery) *watch->delivery = -1;
        memset(watch, 0, sizeof(*watch));
        watch->fd = fd;
        watch->poll_fd = fd;
        watch->identity = identity;
        watch->special_owner = identity ? 0 : current_task->pid;
        watch->events = requested_event.events;
        watch->event = requested_event;
        watch->active = 1;
    }
    result = 0;

trim_watches:
    epoll_trim_watches(ep);
out:
    mutex_unlock(&epoll_lock);
    task_fd_unlock(locked);
    if (result == 0) descriptor_ready_notify();
    return result;
}

uint64_t epoll_target_key(int fd) {
    task_fd_t *descriptor;

    if (is_socket_fd(fd)) return socket_poll_key(fd);
    descriptor = task_fd_get(current_task, fd);
    if (descriptor && FD_TYPE_IS_PIPE(descriptor->type))
        return (uint64_t)(uintptr_t)descriptor->private_data;
    if (descriptor && FD_TYPE_IS_PTY(descriptor->type))
        return pty_poll_key((int)(uintptr_t)descriptor->private_data);
    if (fd >= EVENTFD_BASE_FD && fd < PIDFD_BASE_FD)
        return (uint64_t)fd;
    return 0;
}

static void epoll_poll_sequence(int fd, uint64_t *input, uint64_t *output) {
    task_fd_t *descriptor;
    pipe_t *pipe;
    vfs_node_t *node;
    uint64_t flags;
    int index;

    extern void socket_poll_sequence(int fd, uint64_t *input, uint64_t *output);

    *input = 0;
    *output = 0;
    if (is_socket_fd(fd)) {
        socket_poll_sequence(fd, input, output);
        return;
    }
    descriptor = task_fd_get(current_task, fd);
    if (descriptor && FD_TYPE_IS_PIPE(descriptor->type)) {
        pipe = descriptor->private_data;
        if (!pipe) return;
        flags = pipe_lock_irqsave(pipe);
        *input = pipe->read_sequence;
        *output = pipe->write_sequence;
        pipe_unlock_irqrestore(pipe, flags);
        return;
    }
    if (descriptor && FD_TYPE_IS_PTY(descriptor->type)) {
        *input = pty_poll_sequence((int)(uintptr_t)descriptor->private_data);
        return;
    }
    if (descriptor && descriptor->type == FD_TYPE_FILE && descriptor->node) {
        node = descriptor->node;
        if (strcmp(vfs_node_name(node), "event0") == 0 ||
            strcmp(vfs_node_name(node), "event1") == 0) {
            *input = evdev_node_sequence(node);
            return;
        }
    }
    if (inotify_is_fd(fd)) {
        *input = inotify_poll_sequence(fd);
        return;
    }
    if (fd >= SIGNALFD_BASE_FD && fd < SIGNALFD_END_FD) {
        *input = signal_pending_sequence(current_task);
        return;
    }
    index = fd - EVENTFD_BASE_FD;
    mutex_lock(&eventfd_lock);
    if (index >= 0 && index < eventfd_capacity && eventfds[index].bindings) {
        *input = eventfds[index].read_sequence;
        *output = eventfds[index].write_sequence;
    }
    mutex_unlock(&eventfd_lock);
    index = fd - TIMERFD_BASE_FD;
    mutex_lock(&timerfd_lock);
    if (index >= 0 && index < timerfd_capacity && timerfds[index].in_use)
        *input = timerfds[index].next_tick + timerfd_expirations(&timerfds[index], 0);
    mutex_unlock(&timerfd_lock);
}

static int sys_epoll_wait(int epfd, const char *events_ptr, int maxevents) {
    epoll_instance_t *ep;
    epoll_event_t *events;
    epoll_fd_entry_t *watch;
    uint64_t table;
    uint64_t generation;
    int index;
    int delivered;
    int *deliveries;
    int wake;
    int count;
    int i;
    int remaining;
    int removed;
    int locked;
    uint64_t revents;
    int fd;
    uint64_t wanted;
    int sock_events;
    int descriptor_events;
    int timeout;
    uint64_t timeout_ticks;
    uint64_t start_tick;
    uint64_t ready_generation;
    uint64_t elapsed_ticks;
    uint64_t wait_ticks;
    uint64_t timer_deadline;
    uint64_t *keys;
    int key_count;
    uint64_t input_sequence;
    uint64_t output_sequence;
    uint32_t ready;
    uint32_t edges;
    epoll_event_t *out;
    int cap;

    events = (epoll_event_t *)(uintptr_t)events_ptr;
    if (maxevents <= 0) return -EINVAL;
    if (!events) return -EFAULT;
    timeout = 0;
    if (current_task && current_task->syscall_frame)
        timeout = (int)current_task->syscall_frame->rsi;
    timeout_ticks = timeout > 0 ?
                    ((uint64_t)timeout * pit_freq + 999) / 1000 : 0;
    if (timeout > 0 && timeout_ticks == 0) timeout_ticks = 1;
    start_tick = tick_count;
    generation = 0;
    index = epfd >= EPOLL_BASE_FD ? epfd - EPOLL_BASE_FD : -1;

    for (;;) {
        ready_generation = descriptor_ready_generation();
        locked = task_fd_lock(current_task);
        table = task_fd_table_id(current_task);
        mutex_lock(&epoll_lock);
        ep = get_epoll(epfd, table);
        if (!ep || (generation && ep->generation != generation)) {
            mutex_unlock(&epoll_lock);
            task_fd_unlock(locked);
            return -EBADF;
        }
        generation = ep->generation;
        count = 0;
        timer_deadline = UINT64_MAX;
        cap = maxevents < ep->fd_count ? maxevents : ep->fd_count;
        out = NULL;
        deliveries = NULL;
        removed = 0;
        for (remaining = ep->fd_count; remaining && count < cap; remaining--) {
            i = ep->next_ready;
            ep->next_ready = i + 1 == ep->fd_count ? 0 : i + 1;
            watch = &ep->fds[i];
            fd = epoll_watch_fd(watch);
            if (fd < 0) {
                if (ep->bindings->next) continue;
                watch->poll_fd = -1;
                removed = 1;
                continue;
            }
            if (!watch->active) continue;
            if (watch->delivery) {
                ep->delivery_waiting = 1;
                continue;
            }

            revents = 0;
            wanted = watch->events;

            if (is_socket_fd(fd)) {
                sock_events = socket_poll_events(fd);
                revents = (uint64_t)sock_events &
                          ((wanted & (EPOLLIN | EPOLLPRI | EPOLLOUT)) |
                           EPOLLERR | EPOLLHUP);
            } else if ((descriptor_events = event_descriptor_poll_deadline(
                            fd, wanted & EPOLLIN ? &timer_deadline : NULL)) >= 0) {
                revents = (uint64_t)descriptor_events &
                          (wanted | EPOLLERR | EPOLLHUP);
            } else if (task_fd_get(current_task, fd)) {
                if (wanted & EPOLLIN) revents |= EPOLLIN;
                if (wanted & EPOLLOUT) revents |= EPOLLOUT;
            } else {
                revents = EPOLLERR | EPOLLHUP;
            }

            ready = (uint32_t)revents;
            if (wanted & EPOLLET) {
                epoll_poll_sequence(fd, &input_sequence, &output_sequence);
                edges = ready & ~watch->last_ready;
                if (input_sequence != watch->last_input)
                    edges |= ready & (EPOLLIN | EPOLLPRI | EPOLLRDNORM);
                if (output_sequence != watch->last_output)
                    edges |= ready & (EPOLLOUT | EPOLLWRNORM);
                revents = edges;
            }
            if ((revents || watch->pending_events) && !out &&
                !(out = kmalloc((size_t)cap * (sizeof(*out) + sizeof(*deliveries))))) {
                ep->next_ready = i;
                if (removed) epoll_compact_watches(ep, 0, -1);
                mutex_unlock(&epoll_lock);
                task_fd_unlock(locked);
                return -ENOMEM;
            }
            if (wanted & EPOLLET) {
                watch->last_ready = ready;
                watch->last_input = input_sequence;
                watch->last_output = output_sequence;
            }
            watch->pending_events |= revents;
            if (watch->pending_events) {
                if (!count) deliveries = (int *)(out + cap);
                deliveries[count] = i;
                out[count].events = watch->pending_events;
                out[count].data = watch->event.data;
                watch->delivery = &deliveries[count];
                count++;
            }
        }
        if (removed) epoll_compact_watches(ep, 0, -1);
        keys = NULL;
        key_count = 0;
        if (!count && timeout != 0) {
            for (i = 0; i < ep->fd_count; i++) {
                if (!ep->fds[i].active) continue;
                if (!epoll_target_key(ep->fds[i].poll_fd)) {
                    key_count = 0;
                    break;
                }
                key_count++;
            }
            if (key_count) keys = kmalloc((size_t)key_count * sizeof(*keys));
            key_count = 0;
            if (keys) {
                for (i = 0; i < ep->fd_count; i++) {
                    if (ep->fds[i].active)
                        keys[key_count++] = epoll_target_key(ep->fds[i].poll_fd);
                }
            }
        }
        mutex_unlock(&epoll_lock);
        task_fd_unlock(locked);
        if (count) {
            delivered = count;
            if (copy_to_user(events, out, (size_t)count * sizeof(*out)) < 0)
                count = -EFAULT;
            wake = 0;
            mutex_lock(&epoll_lock);
            if (index >= 0 && index < epoll_capacity &&
                epoll_instances[index].generation == generation) {
                ep = &epoll_instances[index];
                wake = count < 0 || ep->delivery_waiting;
                for (i = 0; i < delivered; i++) {
                    if (deliveries[i] < 0) continue;
                    watch = &ep->fds[deliveries[i]];
                    watch->delivery = NULL;
                    if (count > 0 || !(watch->events & EPOLLET))
                        watch->pending_events = 0;
                    if (count > 0 && (watch->events & EPOLLONESHOT))
                        watch->active = 0;
                }
                if (wake) ep->delivery_waiting = 0;
            }
            mutex_unlock(&epoll_lock);
            kfree(out);
            if (wake) descriptor_ready_notify();
            return count;
        }
        if (timeout == 0) return 0;
        if (timeout > 0 && tick_count - start_tick >= timeout_ticks) {
            kfree(keys);
            return 0;
        }
        if (task_has_pending_signals()) {
            kfree(keys);
            return -EINTR;
        }
        wait_ticks = UINT64_MAX;
        if (timeout > 0) {
            elapsed_ticks = tick_count - start_tick;
            if (elapsed_ticks >= timeout_ticks) {
                kfree(keys);
                return 0;
            }
            wait_ticks = timeout_ticks - elapsed_ticks;
        }
        wait_ticks = event_descriptor_wait_timeout(wait_ticks, timer_deadline);
        descriptor_ready_wait_owned_keys(ready_generation, wait_ticks, keys,
                                   key_count);
    }
}

static int sys_epoll_pwait(int epfd, const char *events_ptr, int maxevents,
                           int timeout, const uint64_t *sigmask,
                           size_t sigset_size) {
    uint64_t old_mask;
    uint64_t mask;
    int result;

    (void)timeout;
    if (!sigmask) return sys_epoll_wait(epfd, events_ptr, maxevents);
    if (current_task && current_task->syscall_frame &&
        !(current_task->syscall_frame->rax & LEBIRUN_SYSCALL_FLAG) &&
        sigset_size != sizeof(mask)) return -EINVAL;
    if (copy_from_user(&mask, sigmask, sizeof(mask)) < 0) return -EFAULT;
    old_mask = signal_blocked_mask(current_task);
    result = signal_set_blocked_mask(current_task, mask);
    if (result < 0) return result;
    result = sys_epoll_wait(epfd, events_ptr, maxevents);
    signal_finish_wait_mask(old_mask, result);
    return result;
}

static int futex_get_key(int *uaddr, int private_futex, uint64_t *key) {
    uint64_t address;

    if (!current_task || !uaddr || !key) return -EFAULT;
    address = (uint64_t)(uintptr_t)uaddr;
    if (address < 0x1000 || address >= KERNEL_VMA ||
        (address & (sizeof(int) - 1)) != 0) return -EINVAL;
    *key = task_futex_key(current_task, uaddr, private_futex);
    return *key ? 0 : -EFAULT;
}

static int futex_timeout_ticks(const event_timespec_t *user_timeout,
                               int absolute, int realtime,
                               uint64_t *timeout_ticks) {
    event_timespec_t timeout;
    uint64_t deadline;
    uint64_t now;

    if (!timeout_ticks) return -EINVAL;
    if (!user_timeout) {
        *timeout_ticks = UINT64_MAX;
        return 0;
    }
    if (copy_from_user(&timeout, user_timeout, sizeof(timeout)) < 0)
        return -EFAULT;
    deadline = timespec_to_ticks(&timeout);
    if (deadline == UINT64_MAX) return -EINVAL;
    if (!absolute) {
        *timeout_ticks = deadline;
        return 0;
    }
    if (realtime) {
        now = rtc_get_time();
        if (now > UINT64_MAX / pit_freq) return -EINVAL;
        now *= pit_freq;
        now += tick_count % pit_freq;
    } else {
        now = tick_count;
    }
    *timeout_ticks = deadline > now ? deadline - now : 0;
    return 0;
}

static int sys_futex(int *uaddr, const char *op_ptr, int val,
                     const event_timespec_t *timeout, int *uaddr2,
                     unsigned int val3) {
    int op;
    int cmd;
    int ret;
    int realtime;
    int private_futex;
    uint64_t key;
    uint64_t key2;
    uint64_t timeout_ticks;
    int value;
    int compare_value;
    int operation;
    int comparison;
    int operation_argument;
    int comparison_argument;
    int result;
    uint64_t saved_flags;
    uint64_t temporary;
    uint64_t physical;
    uint32_t *word;

    op = (int)(uintptr_t)op_ptr;
    cmd = op & 127;
    if (op & ~(127 | FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME))
        return -EINVAL;
    realtime = (op & FUTEX_CLOCK_REALTIME) != 0;
    private_futex = (op & FUTEX_PRIVATE_FLAG) != 0;
    ret = futex_get_key(uaddr, private_futex, &key);
    if (ret < 0) return ret;

    switch (cmd) {
        case FUTEX_WAIT:
            if (realtime) return -EINVAL;
            ret = futex_timeout_ticks(timeout, 0, 0, &timeout_ticks);
            if (ret < 0) return ret;
            return task_futex_wait(key, uaddr, val, timeout_ticks,
                                   FUTEX_BITSET_MATCH_ANY);

        case FUTEX_WAKE:
            if (realtime) return -EINVAL;
            return task_futex_wake(key, val);

        case FUTEX_REQUEUE:
            ret = futex_get_key(uaddr2, private_futex, &key2);
            if (ret < 0) return ret;
            return task_futex_requeue(key, key2, val,
                                      (int)(uintptr_t)timeout, NULL, 0);

        case FUTEX_CMP_REQUEUE:
            ret = futex_get_key(uaddr2, private_futex, &key2);
            if (ret < 0) return ret;
            return task_futex_requeue(key, key2, val,
                                      (int)(uintptr_t)timeout, uaddr,
                                      (int)val3);

        case FUTEX_WAKE_OP:
            operation = (int)((val3 >> 28) & 0xF);
            comparison = (int)((val3 >> 24) & 0xF);
            operation_argument = (int)((val3 >> 12) & 0xFFF);
            comparison_argument = (int)(val3 & 0xFFF);
            if (operation_argument & 0x800) operation_argument |= ~0xFFF;
            if (comparison_argument & 0x800)
                comparison_argument |= ~0xFFF;
            if (operation & FUTEX_OP_ARG_SHIFT) {
                operation &= ~FUTEX_OP_ARG_SHIFT;
                if (operation_argument < 0 || operation_argument > 31)
                    return -EINVAL;
                operation_argument = (int)(1U << operation_argument);
            }
            if (operation > FUTEX_OP_XOR || comparison > 5)
                return -EINVAL;
            if ((uintptr_t)uaddr2 & (sizeof(*uaddr2) - 1))
                return -EINVAL;
            if (!user_access_ok(uaddr2, sizeof(*uaddr2), UACCESS_WRITE))
                return -EFAULT;
            ret = futex_get_key(uaddr2, private_futex, &key2);
            if (ret < 0) return ret;
            pfa_lock_acquire(&saved_flags);
            physical = vmm_get_user_page_in_pml4(current_task->pml4_phys,
                (uint64_t)(uintptr_t)uaddr2, 1);
            if (!physical) {
                pfa_lock_release(saved_flags);
                return -EFAULT;
            }
            temporary = TEMP_SLOT(7);
            vmm_temp_map_raw(temporary, physical);
            word = (uint32_t *)(temporary + ((uintptr_t)uaddr2 &
                                             (PAGE_SIZE - 1)));
            if (operation == FUTEX_OP_SET)
                value = (int)__atomic_exchange_n(word,
                    (uint32_t)operation_argument, __ATOMIC_SEQ_CST);
            else if (operation == FUTEX_OP_ADD)
                value = (int)__atomic_fetch_add(word,
                    (uint32_t)operation_argument, __ATOMIC_SEQ_CST);
            else if (operation == FUTEX_OP_OR)
                value = (int)__atomic_fetch_or(word,
                    (uint32_t)operation_argument, __ATOMIC_SEQ_CST);
            else if (operation == FUTEX_OP_ANDN)
                value = (int)__atomic_fetch_and(word,
                    ~(uint32_t)operation_argument, __ATOMIC_SEQ_CST);
            else
                value = (int)__atomic_fetch_xor(word,
                    (uint32_t)operation_argument, __ATOMIC_SEQ_CST);
            vmm_temp_unmap_raw(temporary);
            pfa_lock_release(saved_flags);
            result = task_futex_wake(key, val);
            compare_value = comparison_argument;
            if ((comparison == 0 && value == compare_value) ||
                (comparison == 1 && value != compare_value) ||
                (comparison == 2 && value < compare_value) ||
                (comparison == 3 && value <= compare_value) ||
                (comparison == 4 && value > compare_value) ||
                (comparison == 5 && value >= compare_value))
                result += task_futex_wake(key2, (int)(uintptr_t)timeout);
            return result;

        case FUTEX_WAIT_BITSET:
            if (val3 == 0) return -EINVAL;
            ret = futex_timeout_ticks(timeout, 1, realtime,
                                      &timeout_ticks);
            if (ret < 0) return ret;
            return task_futex_wait(key, uaddr, val, timeout_ticks, val3);

        case FUTEX_WAKE_BITSET:
            if (realtime) return -EINVAL;
            if (val3 == 0) return -EINVAL;
            return task_futex_wake_bitset(key, val, val3);

        default:
            return -ENOSYS;
    }
}

static int eventfd_create(unsigned int initval, int flags) {
    epoll_binding_t *binding;
    uint64_t table;
    int idx;
    int locked;

    if (flags & ~(EFD_SEMAPHORE | EFD_CLOEXEC | EFD_NONBLOCK)) return -EINVAL;
    binding = kmalloc(sizeof(*binding));
    if (!binding) return -ENOMEM;
    locked = task_fd_lock(current_task);
    table = task_fd_table_id(current_task);
    if (!table) {
        task_fd_unlock(locked);
        kfree(binding);
        return -EBADF;
    }
    mutex_lock(&eventfd_lock);
    for (idx = 0; idx < eventfd_capacity; idx++)
        if (!eventfds[idx].bindings) break;
    if (idx == TIMERFD_BASE_FD - EVENTFD_BASE_FD ||
        (idx == eventfd_capacity && eventfd_grow() < 0)) {
        mutex_unlock(&eventfd_lock);
        task_fd_unlock(locked);
        kfree(binding);
        return -EMFILE;
    }
    binding->table = table;
    binding->flags = flags & EFD_CLOEXEC;
    binding->next = NULL;
    eventfds[idx].bindings = binding;
    eventfds[idx].identity = ++eventfd_generation;
    eventfds[idx].counter = initval;
    eventfds[idx].nonblock = (flags & EFD_NONBLOCK) != 0;
    eventfds[idx].semaphore = (flags & EFD_SEMAPHORE) != 0;
    eventfd_count++;
    mutex_unlock(&eventfd_lock);
    task_fd_unlock(locked);
    return EVENTFD_BASE_FD + idx;
}

static int sys_eventfd(unsigned int initval, const char *flags_ptr, int unused) {
    (void)flags_ptr;
    (void)unused;
    return eventfd_create(initval, 0);
}

static int sys_eventfd2(unsigned int initval, const char *flags_ptr, int unused) {
    (void)unused;
    return eventfd_create(initval, (int)(uintptr_t)flags_ptr);
}

static int sys_set_robust_list(void *head, size_t length, int unused) {
    (void)unused;
    if (!current_task) return -ESRCH;
    if (length != 3 * sizeof(long)) return -EINVAL;
    current_task->robust_list = head;
    current_task->robust_list_len = length;
    return 0;
}

static int sys_get_robust_list(int pid, void **head_ptr, size_t *length_ptr) {
    task_t *task;
    void *head;
    size_t length;
    int denied;

    if (!head_ptr || !length_ptr) return -EFAULT;
    task = pid ? task_find_retain((pid_t)pid) : current_task;
    if (!task) return -ESRCH;
    head = task->robust_list;
    length = task->robust_list_len;
    denied = task != current_task && current_task && current_task->euid != 0 &&
             current_task->euid != task->euid;
    if (pid) task_release_ref(task);
    if (denied) return -EPERM;
    if (copy_to_user(head_ptr, &head, sizeof(head)) < 0) return -EFAULT;
    if (copy_to_user(length_ptr, &length, sizeof(length)) < 0) return -EFAULT;
    return 0;
}

typedef struct robust_list_head {
    struct robust_list_head *next;
    long futex_offset;
    struct robust_list_head *pending;
} robust_list_head_t;

static int robust_task_range_mapped(task_t *task, const void *address,
                                    size_t size) {
    uint64_t start;
    uint64_t end;
    uint64_t page;

    if (!task || !address || size == 0 || !task->pml4_phys) return 0;
    start = (uint64_t)(uintptr_t)address;
    end = start + size - 1;
    if (start < 0x1000 || end < start || end >= KERNEL_VMA) return 0;
    page = start & ~(PAGE_SIZE - 1);
    while (page <= end) {
        if (!vmm_get_phys_in_pml4(task->pml4_phys, page)) return 0;
        if (page > UINT64_MAX - PAGE_SIZE) return 0;
        page += PAGE_SIZE;
    }
    return 1;
}

static int robust_task_read(task_t *task, const void *address, void *value,
                            size_t size) {
    if (!robust_task_range_mapped(task, address, size)) return -1;
    if (task == current_task)
        return copy_from_user(value, address, size);
    vmm_read_from_pml4(task->pml4_phys, (uint64_t)(uintptr_t)address,
                       value, size);
    return 0;
}

static int robust_task_write(task_t *task, void *address, const void *value,
                             size_t size) {
    if (!robust_task_range_mapped(task, address, size)) return -1;
    if (task == current_task)
        return copy_to_user(address, value, size);
    vmm_copy_to_pml4(task->pml4_phys, (uint64_t)(uintptr_t)address,
                     value, size);
    return 0;
}

static void robust_mark_owner_dead(task_t *task, void *entry, long offset,
                                   pid_t pid) {
    int *futex_word;
    int value;
    int replacement;

    if (!entry) return;
    futex_word = (int *)((uint8_t *)entry + offset);
    if (robust_task_read(task, futex_word, &value, sizeof(value)) < 0) return;
    if (((uint32_t)value & FUTEX_TID_MASK) != ((uint32_t)pid & FUTEX_TID_MASK))
        return;
    replacement = (int)(((uint32_t)value & FUTEX_WAITERS) | FUTEX_OWNER_DIED);
    if (robust_task_write(task, futex_word, &replacement,
                          sizeof(replacement)) < 0)
        return;
    task_futex_wake_in(task, futex_word, 1);
}

void syscall_robust_list_exit(task_t *task) {
    robust_list_head_t head;
    robust_list_head_t *entry;
    robust_list_head_t *next;
    int count;

    if (!task || !task->robust_list) return;
    if (robust_task_read(task, task->robust_list, &head,
                         sizeof(head)) < 0) return;
    entry = head.next;
    count = 0;
    while (entry && entry != task->robust_list && count < 2048) {
        if (robust_task_read(task, entry, &next, sizeof(next)) < 0) break;
        if (entry != head.pending)
            robust_mark_owner_dead(task, entry, head.futex_offset,
                                   task->pid);
        entry = next;
        count++;
    }
    robust_mark_owner_dead(task, head.pending, head.futex_offset, task->pid);
    task->robust_list = NULL;
    task->robust_list_len = 0;
}

static int sys_timerfd_create(int clockid, const char *flags_ptr, int unused) {
    int flags;
    int index;

    (void)unused;
    flags = (int)(uintptr_t)flags_ptr;
    if (clockid != 0 && clockid != 1) return -EINVAL;
    if (flags & ~(EFD_CLOEXEC | EFD_NONBLOCK)) return -EINVAL;
    mutex_lock(&timerfd_lock);
    index = timerfd_allocate();
    if (index < 0) {
        mutex_unlock(&timerfd_lock);
        return -EMFILE;
    }
    memset(&timerfds[index], 0, sizeof(timerfd_instance_t));
    timerfds[index].in_use = 1;
    timerfds[index].owner_pid = current_task ? current_task->pid : 0;
    timerfds[index].flags = flags;
    mutex_unlock(&timerfd_lock);
    return TIMERFD_BASE_FD + index;
}

static int sys_timerfd_settime(int fd, const char *flags_ptr,
                               const event_itimerspec_t *new_value) {
    int flags;
    int index;
    event_itimerspec_t requested;
    event_itimerspec_t previous;
    event_itimerspec_t *old_value;
    uint64_t initial_ticks;
    uint64_t interval_ticks;
    uint64_t remaining;

    flags = (int)(uintptr_t)flags_ptr;
    if (flags & ~1) return -EINVAL;
    if (copy_from_user(&requested, new_value,
                       sizeof(requested)) < 0) return -EFAULT;
    initial_ticks = timespec_to_ticks(&requested.it_value);
    interval_ticks = timespec_to_ticks(&requested.it_interval);
    if (initial_ticks == UINT64_MAX || interval_ticks == UINT64_MAX)
        return -EINVAL;
    old_value = NULL;
    if (current_task && current_task->syscall_frame) {
        old_value = (event_itimerspec_t *)(uintptr_t)
                    current_task->syscall_frame->rsi;
    }
    if (old_value && !user_access_ok(old_value, sizeof(previous),
                                     UACCESS_WRITE)) return -EFAULT;
    index = fd - TIMERFD_BASE_FD;
    if (index < 0 || index >= timerfd_capacity) return -EBADF;
    mutex_lock(&timerfd_lock);
    if (!timerfds[index].in_use || !current_task ||
        timerfds[index].owner_pid != current_task->pid) {
        mutex_unlock(&timerfd_lock);
        return -EBADF;
    }
    memset(&previous, 0, sizeof(previous));
    remaining = timerfds[index].next_tick > tick_count ?
                timerfds[index].next_tick - tick_count : 0;
    ticks_to_timespec(remaining, &previous.it_value);
    ticks_to_timespec(timerfds[index].interval_ticks, &previous.it_interval);
    timerfds[index].interval_ticks = interval_ticks;
    if (initial_ticks == 0) {
        timerfds[index].next_tick = 0;
    } else if (flags & 1) {
        timerfds[index].next_tick = initial_ticks;
    } else {
        timerfds[index].next_tick = tick_count + initial_ticks;
    }
    mutex_unlock(&timerfd_lock);
    descriptor_ready_notify_key((uint64_t)fd);
    if (old_value && copy_to_user(old_value, &previous, sizeof(previous)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_timerfd_gettime(int fd, const char *curr_value_ptr, int unused) {
    int index;
    uint64_t remaining;
    event_itimerspec_t value;

    (void)unused;
    index = fd - TIMERFD_BASE_FD;
    if (index < 0 || index >= timerfd_capacity) return -EBADF;
    mutex_lock(&timerfd_lock);
    if (!timerfds[index].in_use || !current_task ||
        timerfds[index].owner_pid != current_task->pid) {
        mutex_unlock(&timerfd_lock);
        return -EBADF;
    }
    memset(&value, 0, sizeof(value));
    remaining = timerfds[index].next_tick > tick_count ?
                timerfds[index].next_tick - tick_count : 0;
    ticks_to_timespec(remaining, &value.it_value);
    ticks_to_timespec(timerfds[index].interval_ticks, &value.it_interval);
    mutex_unlock(&timerfd_lock);
    if (copy_to_user((void *)curr_value_ptr, &value, sizeof(value)) < 0)
        return -EFAULT;
    return 0;
}

static int signalfd_configure(int fd, const char *mask_ptr, int flags) {
    uint64_t mask;
    int index;

    if (flags & ~(EFD_CLOEXEC | EFD_NONBLOCK)) return -EINVAL;
    if (copy_from_user(&mask, mask_ptr, sizeof(mask)) < 0) return -EFAULT;
    mutex_lock(&signalfd_lock);
    if (fd >= 0) {
        index = fd - SIGNALFD_BASE_FD;
        if (index < 0 || index >= signalfd_capacity ||
            !signalfds[index].in_use || !current_task ||
            signalfds[index].owner_pid != current_task->pid) {
            mutex_unlock(&signalfd_lock);
            return -EBADF;
        }
    } else {
        index = signalfd_allocate();
        if (index < 0) {
            mutex_unlock(&signalfd_lock);
            return -EMFILE;
        }
        memset(&signalfds[index], 0, sizeof(signalfd_instance_t));
        signalfds[index].in_use = 1;
        signalfds[index].owner_pid = current_task ? current_task->pid : 0;
    }
    signalfds[index].mask = mask;
    signalfds[index].flags = flags;
    mutex_unlock(&signalfd_lock);
    return SIGNALFD_BASE_FD + index;
}

static int sys_signalfd(int fd, const char *mask_ptr, int mask_size) {
    if (mask_size != (int)sizeof(uint64_t)) return -EINVAL;
    return signalfd_configure(fd, mask_ptr, 0);
}

static int sys_signalfd4(int fd, const char *mask_ptr, int mask_size) {
    int actual_flags;

    if (mask_size != (int)sizeof(uint64_t)) return -EINVAL;
    actual_flags = 0;
    if (current_task && current_task->syscall_frame) {
        actual_flags = (int)current_task->syscall_frame->rsi;
    }
    return signalfd_configure(fd, mask_ptr, actual_flags);
}

int event_descriptor_poll_deadline(int fd, uint64_t *deadline) {
    int index;
    int events;
    int found;
    uint64_t pending;
    uint64_t now;
    uint64_t next;
    uint64_t interval;
    uint64_t remaining;
    task_fd_t *descriptor;
    vfs_node_t *node;
    int pty_endpoint;
    pipe_t *pipe;
    uint64_t pipe_flags;
    uint64_t table;

    descriptor = task_fd_get(current_task, fd);
    if (descriptor && FD_TYPE_IS_PIPE(descriptor->type)) {
        pipe = descriptor->private_data;
        if (!pipe) return EPOLLERR;
        pipe_flags = pipe_lock_irqsave(pipe);
        events = 0;
        if (descriptor->type != FD_TYPE_PIPE_W) {
            if (pipe->count) events |= EPOLLIN;
            if (!pipe->writers) events |= EPOLLIN | EPOLLHUP;
        }
        if (descriptor->type != FD_TYPE_PIPE_R) {
            if (!pipe->readers) events |= EPOLLERR;
            else if (PIPE_CAPACITY - pipe->count >= PIPE_BUF_SIZE)
                events |= EPOLLOUT;
        }
        pipe_unlock_irqrestore(pipe, pipe_flags);
        return events;
    }
    if (descriptor && FD_TYPE_IS_PTY(descriptor->type)) {
        pty_endpoint = (int)(uintptr_t)descriptor->private_data;
        events = pty_poll_events(pty_endpoint);
        if (events >= 0) return events;
    }
    if (descriptor && descriptor->type == FD_TYPE_FILE && descriptor->node) {
        node = (vfs_node_t *)descriptor->node;
        if (strcmp(vfs_node_name(node), "event0") == 0 ||
            strcmp(vfs_node_name(node), "event1") == 0)
            return evdev_node_has_data(node) ? EPOLLIN : 0;
    }
    if (fd < EVENTFD_BASE_FD) return -EBADF;
    if (fd >= PIDFD_BASE_FD && fd < PIDFD_END_FD)
        return pidfd_poll_events(fd);
    if (fd >= SIGNALFD_END_FD) {
        events = inotify_poll_fd(fd);
        return events > 0 ? EPOLLIN : events;
    }
    events = 0;
    found = 0;
    table = task_fd_table_id(current_task);
    index = fd - EVENTFD_BASE_FD;
    mutex_lock(&eventfd_lock);
    if (index >= 0 && index < eventfd_capacity && eventfds &&
        *descriptor_binding(&eventfds[index].bindings, table)) {
        if (eventfds[index].counter != 0) events |= EPOLLIN;
        if (eventfds[index].counter != UINT64_MAX - 1) events |= EPOLLOUT;
        found = 1;
    }
    mutex_unlock(&eventfd_lock);
    if (found) return events;
    index = fd - TIMERFD_BASE_FD;
    mutex_lock(&timerfd_lock);
    if (index >= 0 && index < timerfd_capacity && timerfds &&
        timerfds[index].in_use && current_task &&
        timerfds[index].owner_pid == current_task->pid) {
        now = tick_count;
        next = timerfds[index].next_tick;
        if (next && now >= next) {
            events |= EPOLLIN;
            interval = timerfds[index].interval_ticks;
            if (deadline && interval) {
                remaining = interval - (now - next) % interval;
                next = remaining <= UINT64_MAX - now ? now + remaining : 0;
            } else {
                next = 0;
            }
        }
        if (deadline && next && next < *deadline) *deadline = next;
        found = 1;
    }
    mutex_unlock(&timerfd_lock);
    if (found) return events;
    index = fd - SIGNALFD_BASE_FD;
    mutex_lock(&signalfd_lock);
    if (index >= 0 && index < signalfd_capacity && signalfds &&
        signalfds[index].in_use && current_task &&
        signalfds[index].owner_pid == current_task->pid) {
        pending = signal_pending_mask(current_task) & signalfds[index].mask;
        if (pending != 0) events |= EPOLLIN;
        found = 1;
    }
    mutex_unlock(&signalfd_lock);
    if (found) return events;
    return -EBADF;
}

int event_descriptor_poll(int fd) {
    return event_descriptor_poll_deadline(fd, NULL);
}

int event_descriptor_read(int fd, void *buffer, int length) {
    int index;
    uint64_t value;
    int signal_number;
    event_signalfd_info_t signal_info;
    int descriptor_flags;
    uint64_t table;
    uint64_t identity;

    if (!buffer || length < 0) return -EINVAL;
    if (inotify_is_fd(fd)) return inotify_read_fd(fd, buffer, length);
    identity = 0;
    table = task_fd_table_id(current_task);
retry_read:
    index = fd - EVENTFD_BASE_FD;
    if (index >= 0 && fd < TIMERFD_BASE_FD) {
        if (length < (int)sizeof(uint64_t)) return -EINVAL;
        if (!user_access_ok(buffer, sizeof(uint64_t), UACCESS_WRITE))
            return -EFAULT;
        mutex_lock(&eventfd_lock);
        if (!eventfds || index >= eventfd_capacity ||
            !*descriptor_binding(&eventfds[index].bindings, table) ||
            (identity && identity != eventfds[index].identity)) {
            mutex_unlock(&eventfd_lock);
            return -EBADF;
        }
        if (eventfds[index].counter == 0) {
            identity = eventfds[index].identity;
            descriptor_flags = eventfds[index].nonblock ? EFD_NONBLOCK : 0;
            mutex_unlock(&eventfd_lock);
            if (descriptor_flags & EFD_NONBLOCK) return -EAGAIN;
            if (task_has_pending_signals()) return -EINTR;
            sleep_ticks(1);
            goto retry_read;
        }
        if (eventfds[index].semaphore) {
            value = 1;
            eventfds[index].counter--;
        } else {
            value = eventfds[index].counter;
            eventfds[index].counter = 0;
        }
        eventfds[index].write_sequence++;
        mutex_unlock(&eventfd_lock);
        descriptor_ready_notify_key((uint64_t)fd);
        if (copy_to_user(buffer, &value, sizeof(value)) < 0) return -EFAULT;
        return sizeof(value);
    }
    index = fd - TIMERFD_BASE_FD;
    if (index >= 0 && fd < SIGNALFD_BASE_FD) {
        if (length < (int)sizeof(uint64_t)) return -EINVAL;
        if (!user_access_ok(buffer, sizeof(uint64_t), UACCESS_WRITE))
            return -EFAULT;
        mutex_lock(&timerfd_lock);
        if (!timerfds || index >= timerfd_capacity ||
            !timerfds[index].in_use || !current_task ||
            timerfds[index].owner_pid != current_task->pid) {
            mutex_unlock(&timerfd_lock);
            return -EBADF;
        }
        value = timerfd_expirations(&timerfds[index], 1);
        descriptor_flags = timerfds[index].flags;
        mutex_unlock(&timerfd_lock);
        if (value == 0) {
            if (descriptor_flags & EFD_NONBLOCK) return -EAGAIN;
            if (task_has_pending_signals()) return -EINTR;
            sleep_ticks(1);
            goto retry_read;
        }
        if (copy_to_user(buffer, &value, sizeof(value)) < 0) return -EFAULT;
        return sizeof(value);
    }
    index = fd - SIGNALFD_BASE_FD;
    if (index >= 0 && fd < SIGNALFD_END_FD) {
        if (length < (int)sizeof(event_signalfd_info_t)) return -EINVAL;
        if (!user_access_ok(buffer, sizeof(event_signalfd_info_t),
                            UACCESS_WRITE)) return -EFAULT;
        mutex_lock(&signalfd_lock);
        if (!signalfds || index >= signalfd_capacity ||
            !signalfds[index].in_use || !current_task ||
            signalfds[index].owner_pid != current_task->pid) {
            mutex_unlock(&signalfd_lock);
            return -EBADF;
        }
        signal_number = signal_take_pending(current_task,
                                            signalfds[index].mask);
        descriptor_flags = signalfds[index].flags;
        mutex_unlock(&signalfd_lock);
        if (signal_number == 0) {
            if (descriptor_flags & EFD_NONBLOCK) return -EAGAIN;
            if (task_has_pending_signals()) return -EINTR;
            sleep_ticks(1);
            goto retry_read;
        }
        memset(&signal_info, 0, sizeof(signal_info));
        signal_info.ssi_signo = (uint32_t)signal_number;
        signal_info.ssi_pid = (uint32_t)current_task->pid;
        signal_info.ssi_uid = (uint32_t)current_task->uid;
        if (copy_to_user(buffer, &signal_info, sizeof(signal_info)) < 0)
            return -EFAULT;
        return sizeof(signal_info);
    }
    return -EBADF;
}

int event_descriptor_write(int fd, const void *buffer, int length) {
    int index;
    uint64_t value;
    int nonblock;
    uint64_t table;
    uint64_t identity;

    if (!buffer || length < 0) return -EINVAL;
    if (inotify_is_fd(fd)) return -EBADF;
    index = fd - EVENTFD_BASE_FD;
    if (index < 0 || fd >= TIMERFD_BASE_FD) return -EBADF;
    if (length < (int)sizeof(uint64_t)) return -EINVAL;
    if (copy_from_user(&value, buffer, sizeof(value)) < 0) return -EFAULT;
    if (value == UINT64_MAX) return -EINVAL;
    identity = 0;
    table = task_fd_table_id(current_task);
retry_write:
    mutex_lock(&eventfd_lock);
    if (!eventfds || index >= eventfd_capacity ||
        !*descriptor_binding(&eventfds[index].bindings, table) ||
        (identity && identity != eventfds[index].identity)) {
        mutex_unlock(&eventfd_lock);
        return -EBADF;
    }
    if (value > UINT64_MAX - 1 - eventfds[index].counter) {
        identity = eventfds[index].identity;
        nonblock = eventfds[index].nonblock;
        mutex_unlock(&eventfd_lock);
        if (nonblock) return -EAGAIN;
        if (task_has_pending_signals()) return -EINTR;
        sleep_ticks(1);
        goto retry_write;
    }
    eventfds[index].counter += value;
    eventfds[index].read_sequence++;
    mutex_unlock(&eventfd_lock);
    descriptor_ready_notify_key((uint64_t)fd);
    return sizeof(value);
}

int is_epoll_special_fd(int fd) {
    uint64_t table;
    int idx;
    int result;

    if (inotify_is_fd(fd)) return 1;
    if (fd < EPOLL_BASE_FD) return 0;
    if (fd < EVENTFD_BASE_FD) {
        table = task_fd_table_id(current_task);
        mutex_lock(&epoll_lock);
        result = get_epoll(fd, table) != NULL;
        mutex_unlock(&epoll_lock);
        return result;
    }
    if (fd < TIMERFD_BASE_FD)
        return eventfd_identity(fd, task_fd_table_id(current_task)) != 0;
    result = 0;
    idx = fd - TIMERFD_BASE_FD;
    mutex_lock(&timerfd_lock);
    if (idx >= 0 && idx < timerfd_capacity && timerfds &&
        timerfds[idx].in_use && current_task &&
        timerfds[idx].owner_pid == current_task->pid) result = 1;
    mutex_unlock(&timerfd_lock);
    if (result) return 1;
    idx = fd - SIGNALFD_BASE_FD;
    mutex_lock(&signalfd_lock);
    if (idx >= 0 && idx < signalfd_capacity && signalfds &&
        signalfds[idx].in_use && current_task &&
        signalfds[idx].owner_pid == current_task->pid) result = 1;
    mutex_unlock(&signalfd_lock);
    return result;
}

void epoll_forget_special_fd(pid_t pid, int fd) {
    epoll_instance_t *ep;
    int count;
    int i;
    int removed;

    removed = 0;
    mutex_lock(&epoll_lock);
    for (i = 0; i < epoll_capacity; i++) {
        ep = &epoll_instances[i];
        if (!ep->special_watches) continue;
        count = ep->fd_count;
        epoll_compact_watches(ep, pid, fd);
        if (ep->fd_count != count) removed = 1;
    }
    mutex_unlock(&epoll_lock);
    if (removed) descriptor_ready_notify();
}

int epoll_close_fd(int fd) {
    int idx;
    int i;
    int any_in_use;
    int removed;
    uint64_t table;
    epoll_instance_t *ep;

    if (inotify_is_fd(fd)) return inotify_close_fd(fd);
    if (fd >= EPOLL_BASE_FD && fd < EVENTFD_BASE_FD) {
        table = task_fd_table_id(current_task);
        mutex_lock(&epoll_lock);
        ep = get_epoll(fd, table);
        removed = ep && epoll_remove_binding(ep, table);
        if (removed) epoll_release_empty_array();
        mutex_unlock(&epoll_lock);
        if (!removed) return -EBADF;
        descriptor_ready_notify();
        return 0;
    }
    if (current_task) epoll_forget_special_fd(current_task->pid, fd);
    if (fd >= EVENTFD_BASE_FD && fd < TIMERFD_BASE_FD)
        return eventfd_update_table(task_fd_table_id(current_task),
                                    (unsigned int)fd, (unsigned int)fd, 0, 0) ?
               0 : -EBADF;
    idx = fd - TIMERFD_BASE_FD;
    if (idx >= 0 && idx < timerfd_capacity) {
        mutex_lock(&timerfd_lock);
        if (!timerfds[idx].in_use || !current_task ||
            timerfds[idx].owner_pid != current_task->pid) {
            mutex_unlock(&timerfd_lock);
            return -EBADF;
        }
        memset(&timerfds[idx], 0, sizeof(timerfd_instance_t));
        any_in_use = 0;
        for (i = 0; i < timerfd_capacity; i++) {
            if (timerfds[i].in_use) {
                any_in_use = 1;
                break;
            }
        }
        if (!any_in_use) {
            kfree(timerfds);
            timerfds = NULL;
            timerfd_capacity = 0;
        }
        mutex_unlock(&timerfd_lock);
        descriptor_ready_notify();
        return 0;
    }
    idx = fd - SIGNALFD_BASE_FD;
    if (idx >= 0 && idx < signalfd_capacity) {
        mutex_lock(&signalfd_lock);
        if (!signalfds[idx].in_use || !current_task ||
            signalfds[idx].owner_pid != current_task->pid) {
            mutex_unlock(&signalfd_lock);
            return -EBADF;
        }
        memset(&signalfds[idx], 0, sizeof(signalfd_instance_t));
        any_in_use = 0;
        for (i = 0; i < signalfd_capacity; i++) {
            if (signalfds[i].in_use) {
                any_in_use = 1;
                break;
            }
        }
        if (!any_in_use) {
            kfree(signalfds);
            signalfds = NULL;
            signalfd_capacity = 0;
        }
        mutex_unlock(&signalfd_lock);
        descriptor_ready_notify();
        return 0;
    }
    return -EBADF;
}

void event_descriptors_close_range(unsigned int first, unsigned int last,
                                   int cloexec) {
    unsigned int fd;
    int i;

    inotify_close_range(first, last, cloexec);
    pidfd_close_range(first, last, cloexec);
    if (!current_task) return;
    epoll_update_table(task_fd_table_id(current_task), first, last, cloexec, 0);
    eventfd_update_table(task_fd_table_id(current_task), first, last, cloexec, 0);
    if (cloexec) {
        mutex_lock(&timerfd_lock);
        for (i = 0; i < timerfd_capacity; i++) {
            fd = (unsigned int)(TIMERFD_BASE_FD + i);
            if (fd >= first && fd <= last && timerfds[i].in_use &&
                timerfds[i].owner_pid == current_task->pid)
                timerfds[i].flags |= EFD_CLOEXEC;
        }
        mutex_unlock(&timerfd_lock);
        mutex_lock(&signalfd_lock);
        for (i = 0; i < signalfd_capacity; i++) {
            fd = (unsigned int)(SIGNALFD_BASE_FD + i);
            if (fd >= first && fd <= last && signalfds[i].in_use &&
                signalfds[i].owner_pid == current_task->pid)
                signalfds[i].flags |= EFD_CLOEXEC;
        }
        mutex_unlock(&signalfd_lock);
        return;
    }
    for (i = timerfd_capacity - 1; i >= 0; i--) {
        fd = (unsigned int)(TIMERFD_BASE_FD + i);
        if (fd >= first && fd <= last && is_epoll_special_fd((int)fd))
            epoll_close_fd((int)fd);
    }
    for (i = signalfd_capacity - 1; i >= 0; i--) {
        fd = (unsigned int)(SIGNALFD_BASE_FD + i);
        if (fd >= first && fd <= last && is_epoll_special_fd((int)fd))
            epoll_close_fd((int)fd);
    }
}

void event_descriptors_close_cloexec(pid_t pid) {
    int fd;
    int i;

    inotify_close_cloexec(pid);
    pidfd_close_cloexec(pid);
    epoll_update_table(task_fd_table_id(current_task), 0, UINT32_MAX, 0, 1);
    eventfd_update_table(task_fd_table_id(current_task), 0, UINT32_MAX, 0, 1);
    for (i = timerfd_capacity - 1; i >= 0; i--) {
        if (!timerfds[i].in_use || timerfds[i].owner_pid != pid ||
            !(timerfds[i].flags & EFD_CLOEXEC))
            continue;
        fd = TIMERFD_BASE_FD + i;
        epoll_close_fd(fd);
    }
    for (i = signalfd_capacity - 1; i >= 0; i--) {
        if (!signalfds[i].in_use || signalfds[i].owner_pid != pid ||
            !(signalfds[i].flags & EFD_CLOEXEC))
            continue;
        fd = SIGNALFD_BASE_FD + i;
        epoll_close_fd(fd);
    }
}

void event_descriptors_close_task(pid_t pid) {
    int i;
    int any_in_use;

    epoll_forget_special_fd(pid, -1);
    inotify_close_task(pid);
    pidfd_close_task(pid);
    mutex_lock(&timerfd_lock);
    any_in_use = 0;
    for (i = 0; i < timerfd_capacity; i++) {
        if (timerfds[i].in_use && timerfds[i].owner_pid == pid)
            memset(&timerfds[i], 0, sizeof(timerfd_instance_t));
        if (timerfds[i].in_use) any_in_use = 1;
    }
    if (!any_in_use) {
        kfree(timerfds);
        timerfds = NULL;
        timerfd_capacity = 0;
    }
    mutex_unlock(&timerfd_lock);

    mutex_lock(&signalfd_lock);
    any_in_use = 0;
    for (i = 0; i < signalfd_capacity; i++) {
        if (signalfds[i].in_use && signalfds[i].owner_pid == pid)
            memset(&signalfds[i], 0, sizeof(signalfd_instance_t));
        if (signalfds[i].in_use) any_in_use = 1;
    }
    if (!any_in_use) {
        kfree(signalfds);
        signalfds = NULL;
        signalfd_capacity = 0;
    }
    mutex_unlock(&signalfd_lock);
}

void syscalls_epoll_init(void) {
    epoll_instances = NULL;
    epoll_capacity = 0;
    eventfds = NULL;
    eventfd_capacity = 0;
    timerfds = NULL;
    timerfd_capacity = 0;
    signalfds = NULL;
    signalfd_capacity = 0;
    mutex_init(&epoll_lock);
    mutex_init(&eventfd_lock);
    mutex_init(&timerfd_lock);
    mutex_init(&signalfd_lock);
    
    syscall_table_set(SYSCALL_EPOLL_CREATE, (void *)(sys_epoll_create));
    syscall_table_set(SYSCALL_EPOLL_CREATE1, (void *)(sys_epoll_create1));
    syscall_table_set(SYSCALL_EPOLL_CTL, (void *)(sys_epoll_ctl));
    syscall_table_set(SYSCALL_EPOLL_WAIT, (void *)(sys_epoll_wait));
    syscall_table_set(SYSCALL_EPOLL_PWAIT, (void *)(sys_epoll_pwait));
    syscall_table_set(SYSCALL_FUTEX, (void *)(sys_futex));
    syscall_table_set(SYSCALL_EVENTFD, (void *)(sys_eventfd));
    syscall_table_set(SYSCALL_EVENTFD2, (void *)(sys_eventfd2));
    syscall_table_set(SYSCALL_SET_ROBUST_LIST, (void *)(sys_set_robust_list));
    syscall_table_set(SYSCALL_GET_ROBUST_LIST, (void *)(sys_get_robust_list));
    syscall_table_set(SYSCALL_TIMERFD_CREATE, (void *)(sys_timerfd_create));
    syscall_table_set(SYSCALL_TIMERFD_SETTIME, (void *)(sys_timerfd_settime));
    syscall_table_set(SYSCALL_TIMERFD_GETTIME, (void *)(sys_timerfd_gettime));
    syscall_table_set(SYSCALL_SIGNALFD, (void *)(sys_signalfd));
    syscall_table_set(SYSCALL_SIGNALFD4, (void *)(sys_signalfd4));
}
