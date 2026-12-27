#include "syscall_defs.h"
#include <lebirun/task.h>
#include <lebirun/mutex.h>
#include <lebirun/inotify.h>
#include <lebirun/mem_map.h>
#include <lebirun/evdev.h>
#include <lebirun/timekeeping.h>

#define EPOLL_INIT_COUNT 1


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
#define EPOLL_MAX_NESTING 5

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
#define EVENT_SIGNAL  0x20000000
#define EVENT_TIMER   0x40000000
#define TFD_TIMER_ABSTIME 1
#define TFD_TIMER_CANCEL_ON_SET 2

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
    int nested_index;
    uint64_t nested_generation;
} epoll_fd_entry_t;

typedef struct {
    int refs;
    epoll_fd_entry_t *fds;
    int fd_count;
    int fd_capacity;
    int next_ready;
    int delivery_waiting;
    int special_watches;
    int inherited;
    int graph_depth;
    uint64_t generation;
} epoll_instance_t;

typedef struct {
    int refs;
    int flags;
    union {
        uint64_t signal_mask;
        struct {
            uint64_t counter;
            uint64_t read_sequence;
            uint64_t write_sequence;
        } event;
        struct {
            uint64_t interval;
            uint64_t deadline;
            uint64_t realtime_generation;
            int clock_id;
            int absolute;
            int cancel_on_set;
        } timer;
    };
} event_descriptor_t;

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

static epoll_instance_t *epoll_instances = NULL;
static int epoll_capacity = 0;
static int epoll_count;
static int epoll_inherited_count;
static uint64_t epoll_generation;
static mutex_t epoll_lock;

static mutex_t eventfd_lock;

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

static uint64_t clock_ticks(int clock_id) {
    uint64_t now;

    timekeeping_get_ns(clock_id, &now);
    return now / 1000000000ULL * pit_freq +
           now % 1000000000ULL * pit_freq / 1000000000ULL;
}

static int timerfd_canceled(event_descriptor_t *descriptor) {
    return descriptor->timer.cancel_on_set &&
           descriptor->timer.realtime_generation != timekeeping_realtime_generation();
}

static uint64_t timerfd_now(event_descriptor_t *descriptor) {
    return descriptor->timer.absolute ?
           clock_ticks(descriptor->timer.clock_id) : tick_count;
}

static uint64_t timerfd_expirations(event_descriptor_t *descriptor,
                                    uint64_t now, int consume) {
    uint64_t count;
    uint64_t interval;

    if (!descriptor->timer.deadline || now < descriptor->timer.deadline)
        return 0;
    interval = descriptor->timer.interval;
    count = interval ? 1 + (now - descriptor->timer.deadline) / interval : 1;
    if (consume) {
        if (interval && count <= (UINT64_MAX - descriptor->timer.deadline) / interval)
            descriptor->timer.deadline += count * interval;
        else
            descriptor->timer.deadline = 0;
    }
    return count;
}

static uint64_t timerfd_remaining(event_descriptor_t *descriptor, uint64_t now) {
    uint64_t deadline;
    uint64_t interval;

    deadline = descriptor->timer.deadline;
    if (!deadline) return 0;
    if (deadline > now) return deadline - now;
    interval = descriptor->timer.interval;
    return interval ? interval - (now - deadline) % interval : 0;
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

int epoll_has_inherited_instances(void) {
    return __atomic_load_n(&epoll_inherited_count, __ATOMIC_ACQUIRE) != 0;
}

static epoll_instance_t *get_epoll(const task_fd_t *entry) {
    return entry && entry->type == FD_TYPE_EPOLL ?
           &epoll_instances[(uintptr_t)entry->private_data] : NULL;
}

int event_descriptor_is_entry(const task_fd_t *entry) {
    return entry && (entry->type == FD_TYPE_EVENT || entry->type == FD_TYPE_TIMER ||
                     entry->type == FD_TYPE_SIGNAL || entry->type == FD_TYPE_EPOLL ||
                     entry->type == FD_TYPE_PIDFD || entry->type == FD_TYPE_INOTIFY);
}

void event_descriptor_retain(const task_fd_t *entry, int cross_table) {
    event_descriptor_t *descriptor;
    epoll_instance_t *ep;

    if (entry->type == FD_TYPE_INOTIFY) {
        inotify_retain(entry);
        return;
    }
    if (entry->type == FD_TYPE_PIDFD) {
        pidfd_retain(entry);
        return;
    }
    if (entry->type == FD_TYPE_EPOLL) {
        mutex_lock(&epoll_lock);
        ep = get_epoll(entry);
        ep->refs++;
        if (cross_table && !ep->inherited) {
            ep->inherited = 1;
            __atomic_add_fetch(&epoll_inherited_count, 1, __ATOMIC_RELEASE);
        }
        mutex_unlock(&epoll_lock);
        return;
    }
    descriptor = entry->private_data;
    __atomic_add_fetch(&descriptor->refs, 1, __ATOMIC_RELAXED);
}

static void event_descriptor_put(event_descriptor_t *descriptor) {
    if (__atomic_sub_fetch(&descriptor->refs, 1, __ATOMIC_ACQ_REL) == 0)
        kfree(descriptor);
}

void event_descriptor_release(const task_fd_t *entry) {
    event_descriptor_t *descriptor;
    epoll_instance_t *ep;

    if (entry->type == FD_TYPE_INOTIFY) {
        inotify_release(entry);
        return;
    }
    if (entry->type == FD_TYPE_PIDFD) {
        pidfd_release(entry);
        return;
    }
    if (entry->type == FD_TYPE_EPOLL) {
        mutex_lock(&epoll_lock);
        ep = get_epoll(entry);
        if (--ep->refs == 0) {
            if (ep->inherited)
                __atomic_sub_fetch(&epoll_inherited_count, 1, __ATOMIC_RELEASE);
            kfree(ep->fds);
            memset(ep, 0, sizeof(*ep));
            if (--epoll_count == 0) {
                kfree(epoll_instances);
                epoll_instances = NULL;
                epoll_capacity = 0;
            }
        }
        mutex_unlock(&epoll_lock);
        descriptor_ready_notify();
        return;
    }
    descriptor = entry->private_data;
    descriptor_ready_notify_key((uint64_t)(uintptr_t)descriptor);
    event_descriptor_put(descriptor);
}

static event_descriptor_t *event_descriptor_get(int fd, int type) {
    event_descriptor_t *descriptor;
    task_fd_t *entry;
    int locked;

    locked = task_fd_lock(current_task);
    entry = task_fd_get(current_task, fd);
    descriptor = NULL;
    if (event_descriptor_is_entry(entry) && entry->type != FD_TYPE_EPOLL &&
        entry->type != FD_TYPE_PIDFD && entry->type != FD_TYPE_INOTIFY &&
        (type < 0 || entry->type == type)) {
        event_descriptor_retain(entry, 0);
        descriptor = entry->private_data;
    }
    task_fd_unlock(locked);
    return descriptor;
}

int event_descriptor_status(const task_fd_t *entry, int *flags) {
    event_descriptor_t *descriptor;
    int result;

    if (entry->type == FD_TYPE_EPOLL) return VFS_O_RDONLY;
    if (entry->type == FD_TYPE_PIDFD) return pidfd_status(entry, flags);
    if (entry->type == FD_TYPE_INOTIFY) return inotify_status(entry, flags);
    descriptor = entry->private_data;
    mutex_lock(&eventfd_lock);
    if (flags)
        descriptor->flags = (descriptor->flags & ~EFD_NONBLOCK) |
                            (*flags & EFD_NONBLOCK);
    result = (descriptor->flags & EFD_NONBLOCK) |
             (entry->type == FD_TYPE_EVENT ? VFS_O_RDWR : VFS_O_RDONLY);
    mutex_unlock(&eventfd_lock);
    return result;
}

extern int socket_poll_events_entry(const task_fd_t *entry);
extern void socket_poll_sequence_entry(const task_fd_t *entry, uint64_t *input,
                                       uint64_t *output);
static int event_descriptor_poll_entry(const task_fd_t *descriptor,
                                       uint64_t *deadline);
extern uint64_t socket_poll_key(int fd);

static int sys_epoll_create1(int flags) {
    task_fd_t *entry;
    int index;
    int locked;
    int fd;

    if (!current_task) return -ESRCH;
    if (flags & ~EPOLL_CLOEXEC) return -EINVAL;
    locked = task_fd_lock(current_task);
    mutex_lock(&epoll_lock);
    for (index = 0; index < epoll_capacity; index++) {
        if (!epoll_instances[index].refs) break;
    }
    fd = -ENOMEM;
    if (index < epoll_capacity || epoll_grow() == 0) {
        fd = task_fd_alloc(current_task, 0);
        if (fd >= 0) {
            entry = task_fd_get(current_task, fd);
            entry->type = FD_TYPE_EPOLL;
            entry->flags = flags & EPOLL_CLOEXEC ? VFS_O_CLOEXEC : 0;
            entry->private_data = (void *)(uintptr_t)index;
            epoll_instances[index].refs = 1;
            epoll_instances[index].generation = ++epoll_generation;
            epoll_count++;
        } else {
            fd = -EMFILE;
        }
    }
    if (fd < 0 && !epoll_count) {
        kfree(epoll_instances);
        epoll_instances = NULL;
        epoll_capacity = 0;
    }
    mutex_unlock(&epoll_lock);
    task_fd_unlock(locked);
    return fd;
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

static int epoll_graph_depth(int index, int source, int added) {
    epoll_instance_t *ep;
    epoll_fd_entry_t *watch;
    int depth;
    int nested;
    int i;

    ep = &epoll_instances[index];
    if (ep->graph_depth == -2) return -ELOOP;
    if (ep->graph_depth >= 0) return ep->graph_depth;
    ep->graph_depth = -2;
    depth = 0;
    for (i = 0; i <= ep->fd_count; i++) {
        if (i == ep->fd_count) {
            if (index != source) break;
            nested = added;
        } else {
            watch = &ep->fds[i];
            if (!watch->nested_generation ||
                epoll_instances[watch->nested_index].generation != watch->nested_generation)
                continue;
            nested = watch->nested_index;
        }
        nested = epoll_graph_depth(nested, source, added);
        if (nested < 0 || nested >= EPOLL_MAX_NESTING) return -ELOOP;
        if (depth <= nested) depth = nested + 1;
    }
    ep->graph_depth = depth;
    return depth;
}

static int epoll_validate_link(epoll_instance_t *ep, int target) {
    int i;
    int source;

    source = (int)(ep - epoll_instances);
    if (source == target) return -EINVAL;
    for (i = 0; i < epoll_capacity; i++) epoll_instances[i].graph_depth = -1;
    for (i = 0; i < epoll_capacity; i++) {
        if (epoll_instances[i].refs && epoll_graph_depth(i, source, target) < 0)
            return -ELOOP;
    }
    return 0;
}

static int sys_epoll_ctl(int epfd, const char *op_ptr, int fd) {
    int op;
    int locked;
    int result;
    int copied;
    epoll_instance_t *ep;
    task_fd_t *descriptor;
    uint64_t identity;
    int found;
    int i;
    int new_cap;
    int nested;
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
    mutex_lock(&epoll_lock);
    result = -EBADF;
    ep = get_epoll(task_fd_get(current_task, epfd));
    if (!ep) goto out;
    descriptor = task_fd_get(current_task, fd);
    nested = descriptor && descriptor->type == FD_TYPE_EPOLL ?
             (int)(uintptr_t)descriptor->private_data : -1;
    if (nested >= 0 && ep == &epoll_instances[nested]) {
        result = -EINVAL;
        goto out;
    }
    if (descriptor && descriptor->type == FD_TYPE_PATH) goto out;
    if (!descriptor && event_descriptor_poll(fd) < 0) goto out;
    if (!copied) {
        result = -EFAULT;
        goto out;
    }
    if (op == EPOLL_CTL_ADD && descriptor && descriptor->type == FD_TYPE_FILE &&
        descriptor->node &&
        (VFS_GET_TYPE(((vfs_node_t *)descriptor->node)->flags) == VFS_FILE ||
         VFS_GET_TYPE(((vfs_node_t *)descriptor->node)->flags) == VFS_DIRECTORY)) {
        result = -EPERM;
        goto out;
    }
    identity = descriptor ? descriptor->identity : 0;
    found = -1;
    for (i = 0; i < ep->fd_count;) {
        if (ep->fds[i].fd == fd) {
            if (ep->fds[i].identity == identity &&
                (identity || ep->fds[i].special_owner == current_task->pid)) {
                found = i;
                break;
            }
            if (!ep->inherited && epoll_watch_fd(&ep->fds[i]) < 0) {
                epoll_delete_watch(ep, i);
                continue;
            }
        }
        i++;
    }

    if (op == EPOLL_CTL_ADD) {
        result = -EEXIST;
        if (found >= 0) goto trim_watches;
        if (nested >= 0) {
            result = epoll_validate_link(ep, nested);
            if (result < 0) goto trim_watches;
        }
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
        watch->special_owner = current_task->pid;
        watch->events = requested_event.events;
        watch->event = requested_event;
        watch->active = 1;
        if (nested >= 0) {
            watch->nested_index = nested;
            watch->nested_generation = epoll_instances[nested].generation;
        }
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

    descriptor = task_fd_get(current_task, fd);
    if (descriptor && descriptor->type == FD_TYPE_SOCKET)
        return socket_poll_key(fd);
    if (descriptor && FD_TYPE_IS_PIPE(descriptor->type))
        return (uint64_t)(uintptr_t)descriptor->private_data;
    if (descriptor && FD_TYPE_IS_PTY(descriptor->type))
        return pty_poll_key((int)(uintptr_t)descriptor->private_data);
    if (event_descriptor_is_entry(descriptor) &&
        descriptor->type != FD_TYPE_EPOLL && descriptor->type != FD_TYPE_SIGNAL)
        return (uint64_t)(uintptr_t)descriptor->private_data;
    return 0;
}

static void epoll_poll_sequence(const task_fd_t *descriptor,
                                uint64_t *input, uint64_t *output) {
    pipe_t *pipe;
    vfs_node_t *node;
    uint64_t flags;
    event_descriptor_t *event;

    *input = 0;
    *output = 0;
    if (descriptor && descriptor->type == FD_TYPE_SOCKET) {
        socket_poll_sequence_entry(descriptor, input, output);
        return;
    }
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
        if (evdev_is_node(node)) {
            *input = evdev_node_sequence(node);
            return;
        }
    }
    if (descriptor && descriptor->type == FD_TYPE_INOTIFY) {
        *input = inotify_poll_sequence(descriptor);
        return;
    }
    if (descriptor && descriptor->type == FD_TYPE_SIGNAL) {
        *input = signal_pending_sequence(current_task);
        return;
    }
    if (!event_descriptor_is_entry(descriptor) || descriptor->type == FD_TYPE_EPOLL ||
        descriptor->type == FD_TYPE_PIDFD) return;
    event = descriptor->private_data;
    mutex_lock(&eventfd_lock);
    if (descriptor->type == FD_TYPE_EVENT) {
        *input = event->event.read_sequence;
        *output = event->event.write_sequence;
    } else {
        *input = timerfd_canceled(event) ? timekeeping_realtime_generation() :
                 event->timer.deadline +
                 timerfd_expirations(event, timerfd_now(event), 0);
    }
    mutex_unlock(&eventfd_lock);
}

static uint32_t epoll_watch_events(epoll_fd_entry_t *watch,
                                   const task_fd_t *descriptor, uint64_t *deadline,
                                   uint32_t *ready,
                                   uint64_t *input, uint64_t *output) {
    uint32_t wanted;
    uint32_t edges;
    int events;

    wanted = watch->events;
    events = event_descriptor_poll_entry(descriptor,
        wanted & (EPOLLIN | EPOLLRDNORM) ? deadline : NULL);
    if (events < 0)
        events = descriptor ? EPOLLIN | EPOLLOUT : EPOLLERR | EPOLLHUP;
    if (events & EPOLLIN) events |= EPOLLRDNORM;
    if (events & EPOLLOUT) events |= EPOLLWRNORM;
    *ready = (uint32_t)events & (wanted | EPOLLERR | EPOLLHUP);
    if (!(wanted & EPOLLET)) return *ready;
    epoll_poll_sequence(descriptor, input, output);
    edges = *ready & ~watch->last_ready;
    if (*input != watch->last_input)
        edges |= *ready & (EPOLLIN | EPOLLPRI | EPOLLRDNORM | EPOLLRDHUP);
    if (*output != watch->last_output)
        edges |= *ready & (EPOLLOUT | EPOLLWRNORM);
    return edges;
}

static int epoll_poll_events(const task_fd_t *entry, uint64_t *deadline) {
    epoll_instance_t *ep;
    epoll_fd_entry_t *watch;
    task_fd_t foreign;
    const task_fd_t *descriptor;
    uint64_t input;
    uint64_t output;
    uint32_t ready;
    int events;
    int target;
    int locked;
    int i;

    locked = task_fd_lock_foreign(current_task);
    mutex_lock(&epoll_lock);
    ep = get_epoll(entry);
    events = ep ? 0 : -EBADF;
    for (i = 0; ep && i < ep->fd_count; i++) {
        watch = &ep->fds[i];
        if (!watch->active || watch->delivery) continue;
        target = epoll_watch_fd(watch);
        descriptor = task_fd_get(current_task, target);
        if (target < 0) {
            if (!ep->inherited || !task_fd_lookup_identity(watch->identity, watch->special_owner,
                                        watch->fd, &foreign))
                continue;
            descriptor = &foreign;
        }
        if (watch->pending_events ||
            epoll_watch_events(watch, descriptor, deadline,
                               &ready, &input, &output)) {
            events = EPOLLIN;
            break;
        }
    }
    mutex_unlock(&epoll_lock);
    task_fd_unlock(locked);
    return events;
}

static int sys_epoll_wait(int epfd, const char *events_ptr, int maxevents) {
    epoll_instance_t *ep;
    epoll_event_t *events;
    epoll_fd_entry_t *watch;
    task_fd_t foreign;
    const task_fd_t *descriptor;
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
    uint32_t revents;
    int fd;
    uint64_t wanted;
    int timeout;
    uint64_t timeout_ticks;
    uint64_t start_tick;
    uint64_t ready_generation;
    uint64_t elapsed_ticks;
    uint64_t wait_ticks;
    uint64_t timer_deadline;
    uint64_t *keys;
    uint64_t single_key;
    int key_count;
    uint64_t input_sequence;
    uint64_t output_sequence;
    uint32_t ready;
    epoll_event_t *out;
    int cap;
    epoll_event_t inline_events[16];
    int inline_deliveries[16];
    uint64_t inline_keys[16];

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

    for (;;) {
        ready_generation = descriptor_ready_generation();
        locked = task_fd_lock_foreign(current_task);
        mutex_lock(&epoll_lock);
        ep = get_epoll(task_fd_get(current_task, epfd));
        if (!ep || (generation && ep->generation != generation)) {
            mutex_unlock(&epoll_lock);
            task_fd_unlock(locked);
            return -EBADF;
        }
        generation = ep->generation;
        index = (int)(ep - epoll_instances);
        count = 0;
        timer_deadline = UINT64_MAX;
        cap = maxevents < ep->fd_count ? maxevents : ep->fd_count;
        out = cap <= (int)(sizeof(inline_events) / sizeof(*inline_events)) ?
              inline_events : NULL;
        deliveries = out ? inline_deliveries : NULL;
        removed = 0;
        for (remaining = ep->fd_count; remaining && count < cap; remaining--) {
            i = ep->next_ready;
            ep->next_ready = i + 1 == ep->fd_count ? 0 : i + 1;
            watch = &ep->fds[i];
            fd = epoll_watch_fd(watch);
            descriptor = task_fd_get(current_task, fd);
            if (fd < 0) {
                if (!ep->inherited || !task_fd_lookup_identity(watch->identity, watch->special_owner,
                                        watch->fd, &foreign)) {
                    watch->poll_fd = -1;
                    removed = 1;
                    continue;
                }
                descriptor = &foreign;
            }
            if (!watch->active) continue;
            if (watch->delivery) {
                ep->delivery_waiting = 1;
                continue;
            }

            wanted = watch->events;
            revents = epoll_watch_events(watch, descriptor, &timer_deadline, &ready,
                                         &input_sequence, &output_sequence);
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
                if (!deliveries) deliveries = (int *)(out + cap);
                deliveries[count] = i;
                out[count].events = watch->pending_events;
                out[count].data = watch->event.data;
                watch->delivery = &deliveries[count];
                count++;
            }
        }
        if (removed) epoll_compact_watches(ep, 0, -1);
        keys = NULL;
        single_key = 0;
        key_count = 0;
        if (!count && timeout != 0) {
            keys = inline_keys;
            for (i = 0; i < ep->fd_count; i++) {
                if (!ep->fds[i].active) continue;
                fd = epoll_watch_fd(&ep->fds[i]);
                single_key = fd < 0 ? 0 : epoll_target_key(fd);
                if (!single_key) break;
                if (keys == inline_keys &&
                    key_count == (int)(sizeof(inline_keys) / sizeof(*inline_keys))) {
                    keys = kmalloc((size_t)ep->fd_count * sizeof(*keys));
                    if (!keys) break;
                    memcpy(keys, inline_keys, sizeof(inline_keys));
                }
                keys[key_count++] = single_key;
            }
            if (i != ep->fd_count) {
                if (keys != inline_keys) kfree(keys);
                keys = NULL;
                key_count = 0;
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
            if (out != inline_events) kfree(out);
            if (wake) descriptor_ready_notify();
            return count;
        }
        if (timeout == 0) return 0;
        if (timeout > 0 && tick_count - start_tick >= timeout_ticks) {
            if (keys != inline_keys) kfree(keys);
            return 0;
        }
        if (task_has_pending_signals()) {
            if (keys != inline_keys) kfree(keys);
            return -EINTR;
        }
        wait_ticks = UINT64_MAX;
        if (timeout > 0) {
            elapsed_ticks = tick_count - start_tick;
            if (elapsed_ticks >= timeout_ticks) {
                if (keys != inline_keys) kfree(keys);
                return 0;
            }
            wait_ticks = timeout_ticks - elapsed_ticks;
        }
        wait_ticks = event_descriptor_wait_timeout(wait_ticks, timer_deadline);
        if (keys == inline_keys)
            descriptor_ready_wait_borrowed_keys(ready_generation, wait_ticks, keys, key_count);
        else
            descriptor_ready_wait_owned_keys(ready_generation, wait_ticks, keys, key_count);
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
    if (sigset_size != sizeof(mask)) return -EINVAL;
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

static int futex_read_timeout(const event_timespec_t *user_timeout,
                              int absolute, uint64_t *value) {
    event_timespec_t timeout;

    if (!user_timeout) {
        *value = UINT64_MAX;
        return 0;
    }
    if (copy_from_user(&timeout, user_timeout, sizeof(timeout)) < 0)
        return -EFAULT;
    if (!absolute) {
        *value = timespec_to_ticks(&timeout);
        return *value == UINT64_MAX ? -EINVAL : 0;
    }
    if (timeout.tv_sec < 0 || timeout.tv_nsec < 0 ||
        timeout.tv_nsec >= 1000000000LL ||
        (uint64_t)timeout.tv_sec >
            (UINT64_MAX - (uint64_t)timeout.tv_nsec) / 1000000000ULL)
        return -EINVAL;
    *value = (uint64_t)timeout.tv_sec * 1000000000ULL + timeout.tv_nsec;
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
            ret = futex_read_timeout(timeout, 0, &timeout_ticks);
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
            ret = futex_read_timeout(timeout, 1, &timeout_ticks);
            if (ret < 0) return ret;
            if (!timeout) return task_futex_wait(key, uaddr, val, UINT64_MAX, val3);
            return task_futex_wait_absolute(key, uaddr, val, timeout_ticks,
                                            val3, realtime);

        case FUTEX_WAKE_BITSET:
            if (realtime) return -EINVAL;
            if (val3 == 0) return -EINVAL;
            return task_futex_wake_bitset(key, val, val3);

        default:
            return -ENOSYS;
    }
}

static int event_descriptor_create(int type, int flags, uint64_t value,
                                   int clock_id) {
    event_descriptor_t *descriptor;
    task_fd_t *entry;
    int fd;
    int locked;

    descriptor = kcalloc(1, sizeof(*descriptor));
    if (!descriptor) return -ENOMEM;
    descriptor->refs = 1;
    descriptor->flags = flags & ~EFD_CLOEXEC;
    if (type == FD_TYPE_TIMER) descriptor->flags |= EVENT_TIMER;
    if (type == FD_TYPE_EVENT) descriptor->event.counter = value;
    else if (type == FD_TYPE_SIGNAL) {
        descriptor->flags |= EVENT_SIGNAL;
        descriptor->signal_mask = value;
    }
    else descriptor->timer.clock_id = clock_id;
    locked = task_fd_lock(current_task);
    fd = task_fd_alloc(current_task, 0);
    if (fd < 0) {
        task_fd_unlock(locked);
        kfree(descriptor);
        return -EMFILE;
    }
    entry = task_fd_get(current_task, fd);
    entry->flags = flags & EFD_CLOEXEC ? VFS_O_CLOEXEC : 0;
    entry->private_data = descriptor;
    entry->type = type;
    task_fd_unlock(locked);
    return fd;
}

static int sys_eventfd(unsigned int initval, const char *flags_ptr, int unused) {
    (void)flags_ptr;
    (void)unused;
    return event_descriptor_create(FD_TYPE_EVENT, 0, initval, 0);
}

static int sys_eventfd2(unsigned int initval, const char *flags_ptr, int unused) {
    int flags;

    (void)unused;
    flags = (int)(uintptr_t)flags_ptr;
    if (flags & ~(EFD_SEMAPHORE | EFD_CLOEXEC | EFD_NONBLOCK)) return -EINVAL;
    return event_descriptor_create(FD_TYPE_EVENT, flags, initval, 0);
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

static void robust_mark_owner_dead(task_t *task, void *entry, long offset,
                                   pid_t pid) {
    uint64_t address;
    int *futex_word;
    int value;
    int replacement;
    int result;

    if (!entry || ((uintptr_t)entry & 1)) return;
    address = (uint64_t)(uintptr_t)entry + (uint64_t)offset;
    futex_word = (int *)(uintptr_t)address;
    if ((address & (sizeof(int) - 1)) ||
        robust_task_read(task, futex_word, &value, sizeof(value)) < 0) return;
    if (task == current_task) {
        if (!user_access_ok(futex_word, sizeof(value), UACCESS_WRITE)) return;
        user_access_end();
    }
    while (((uint32_t)value & FUTEX_TID_MASK) == ((uint32_t)pid & FUTEX_TID_MASK)) {
        replacement = (int)(((uint32_t)value & FUTEX_WAITERS) | FUTEX_OWNER_DIED);
        result = vmm_cmpxchg_user_int(task->pml4_phys, address, &value, replacement);
        if (result < 0) return;
        if (result) {
            if (value & FUTEX_WAITERS) task_futex_wake_in(task, futex_word, 1);
            return;
        }
    }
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
        if (robust_task_read(task, (void *)((uintptr_t)entry & ~(uintptr_t)1),
                             &next, sizeof(next)) < 0) break;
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

    (void)unused;
    flags = (int)(uintptr_t)flags_ptr;
    if (clockid != TIMEKEEPING_CLOCK_REALTIME &&
        clockid != TIMEKEEPING_CLOCK_MONOTONIC &&
        clockid != TIMEKEEPING_CLOCK_BOOTTIME) return -EINVAL;
    if (flags & ~(EFD_CLOEXEC | EFD_NONBLOCK)) return -EINVAL;
    return event_descriptor_create(FD_TYPE_TIMER, flags, 0, clockid);
}

static int sys_timerfd_settime(int fd, const char *flags_ptr,
                               const event_itimerspec_t *new_value) {
    event_descriptor_t *descriptor;
    event_itimerspec_t requested;
    event_itimerspec_t previous;
    event_itimerspec_t *old_value;
    uint64_t initial;
    uint64_t interval;
    uint64_t now;
    int flags;

    flags = (int)(uintptr_t)flags_ptr;
    if (flags & ~(TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET)) return -EINVAL;
    if (copy_from_user(&requested, new_value, sizeof(requested)) < 0)
        return -EFAULT;
    initial = timespec_to_ticks(&requested.it_value);
    interval = timespec_to_ticks(&requested.it_interval);
    if (initial == UINT64_MAX || interval == UINT64_MAX) return -EINVAL;
    old_value = current_task && current_task->syscall_frame ?
        (event_itimerspec_t *)(uintptr_t)current_task->syscall_frame->rsi : NULL;
    if (old_value) {
        if (!user_access_ok(old_value, sizeof(previous), UACCESS_WRITE))
            return -EFAULT;
        user_access_end();
    }
    descriptor = event_descriptor_get(fd, FD_TYPE_TIMER);
    if (!descriptor) return -EBADF;
    mutex_lock(&eventfd_lock);
    now = tick_count;
    if (!(flags & TFD_TIMER_ABSTIME) && initial && initial >= UINT64_MAX - now) {
        mutex_unlock(&eventfd_lock);
        event_descriptor_put(descriptor);
        return -EINVAL;
    }
    memset(&previous, 0, sizeof(previous));
    ticks_to_timespec(timerfd_remaining(descriptor, timerfd_now(descriptor)),
                      &previous.it_value);
    ticks_to_timespec(descriptor->timer.interval, &previous.it_interval);
    descriptor->timer.absolute = flags & TFD_TIMER_ABSTIME;
    descriptor->timer.cancel_on_set = initial && descriptor->timer.absolute &&
        descriptor->timer.clock_id == TIMEKEEPING_CLOCK_REALTIME &&
        (flags & TFD_TIMER_CANCEL_ON_SET);
    descriptor->timer.realtime_generation = timekeeping_realtime_generation();
    descriptor->timer.interval = interval;
    descriptor->timer.deadline = initial && !(flags & TFD_TIMER_ABSTIME) ? now + initial : initial;
    mutex_unlock(&eventfd_lock);
    descriptor_ready_notify_key((uint64_t)(uintptr_t)descriptor);
    event_descriptor_put(descriptor);
    if (old_value && copy_to_user(old_value, &previous, sizeof(previous)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_timerfd_gettime(int fd, const char *curr_value_ptr, int unused) {
    event_descriptor_t *descriptor;
    event_itimerspec_t value;

    (void)unused;
    descriptor = event_descriptor_get(fd, FD_TYPE_TIMER);
    if (!descriptor) return -EBADF;
    mutex_lock(&eventfd_lock);
    memset(&value, 0, sizeof(value));
    ticks_to_timespec(timerfd_remaining(descriptor, timerfd_now(descriptor)),
                      &value.it_value);
    ticks_to_timespec(descriptor->timer.interval, &value.it_interval);
    mutex_unlock(&eventfd_lock);
    event_descriptor_put(descriptor);
    if (copy_to_user((void *)curr_value_ptr, &value, sizeof(value)) < 0)
        return -EFAULT;
    return 0;
}

static int signalfd_configure(int fd, const char *mask_ptr, int flags) {
    event_descriptor_t *descriptor;
    uint64_t mask;

    if (flags & ~(EFD_CLOEXEC | EFD_NONBLOCK)) return -EINVAL;
    if (copy_from_user(&mask, mask_ptr, sizeof(mask)) < 0) return -EFAULT;
    mask &= ~((1ULL << 8) | (1ULL << 18));
    if (fd == -1) return event_descriptor_create(FD_TYPE_SIGNAL, flags, mask, 0);
    descriptor = event_descriptor_get(fd, FD_TYPE_SIGNAL);
    if (!descriptor) return -EBADF;
    mutex_lock(&eventfd_lock);
    descriptor->signal_mask = mask;
    mutex_unlock(&eventfd_lock);
    event_descriptor_put(descriptor);
    descriptor_ready_notify();
    return fd;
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

static int event_descriptor_poll_entry(const task_fd_t *descriptor,
                                       uint64_t *deadline) {
    int events;
    uint64_t now;
    uint64_t remaining;
    vfs_node_t *node;
    int pty_endpoint;
    pipe_t *pipe;
    uint64_t pipe_flags;
    event_descriptor_t *event;

    if (descriptor && descriptor->type == FD_TYPE_SOCKET)
        return socket_poll_events_entry(descriptor);
    if (descriptor && FD_TYPE_IS_PIPE(descriptor->type)) {
        pipe = descriptor->private_data;
        if (!pipe) return EPOLLERR;
        pipe_flags = pipe_lock_irqsave(pipe);
        events = 0;
        if (descriptor->type != FD_TYPE_PIPE_W) {
            if (pipe->count && !pipe->read_reserved) events |= EPOLLIN;
            if (pipe_has_hangup(pipe, descriptor->offset)) events |= EPOLLHUP;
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
        if (evdev_is_node(node))
            return evdev_fd_has_data((task_fd_t *)descriptor) ? EPOLLIN : 0;
    }
    if (descriptor && descriptor->type == FD_TYPE_EPOLL)
        return epoll_poll_events(descriptor, deadline);
    if (descriptor && descriptor->type == FD_TYPE_PIDFD)
        return pidfd_poll_events(descriptor);
    if (descriptor && descriptor->type == FD_TYPE_INOTIFY)
        return inotify_poll(descriptor) ? EPOLLIN : 0;
    if (event_descriptor_is_entry(descriptor)) {
        event = descriptor->private_data;
        mutex_lock(&eventfd_lock);
        if (descriptor->type == FD_TYPE_EVENT) {
            events = event->event.counter ? EPOLLIN : 0;
            if (event->event.counter < UINT64_MAX - 1) events |= EPOLLOUT;
        } else if (descriptor->type == FD_TYPE_SIGNAL) {
            events = signal_pending_mask(current_task) & event->signal_mask ? EPOLLIN : 0;
        } else {
            now = timerfd_now(event);
            events = timerfd_canceled(event) ||
                timerfd_expirations(event, now, 0) ? EPOLLIN : 0;
            remaining = timerfd_remaining(event, now);
            now = tick_count;
            if (deadline && remaining && remaining < UINT64_MAX - now &&
                now + remaining < *deadline)
                *deadline = now + remaining;
        }
        mutex_unlock(&eventfd_lock);
        return events;
    }
    return -EBADF;
}

int event_descriptor_poll_deadline(int fd, uint64_t *deadline) {
    return event_descriptor_poll_entry(task_fd_get(current_task, fd), deadline);
}

int event_descriptor_poll(int fd) {
    return event_descriptor_poll_deadline(fd, NULL);
}

static int signalfd_read(event_descriptor_t *descriptor, void *buffer, int length) {
    event_signalfd_info_t signal_info;
    uint8_t info[128];
    uint64_t generation;
    int count;
    int signal_number;
    int nonblocking;
    size_t size = sizeof(signal_info);

    if (length < (int)size) return -EINVAL;
    count = 0;
    while ((size_t)(length - count) >= size) {
        if (!user_access_ok((uint8_t *)buffer + count, size, UACCESS_WRITE))
            return count ? count : -EFAULT;
        user_access_end();
        generation = descriptor_ready_generation();
        mutex_lock(&eventfd_lock);
        signal_number = signal_take_pending_info(current_task, descriptor->signal_mask, info);
        nonblocking = descriptor->flags & EFD_NONBLOCK;
        mutex_unlock(&eventfd_lock);
        if (!signal_number) {
            if (count) break;
            if (nonblocking) return -EAGAIN;
            if (task_has_pending_signals()) return -EINTR;
            descriptor_ready_wait_borrowed_keys(generation, UINT64_MAX, NULL, 0);
            continue;
        }
        memset(&signal_info, 0, sizeof(signal_info));
        signal_info.ssi_signo = (uint32_t)signal_number;
        memcpy(&signal_info.ssi_errno, info + 4, sizeof(signal_info.ssi_errno));
        memcpy(&signal_info.ssi_code, info + 8, sizeof(signal_info.ssi_code));
        memcpy(&signal_info.ssi_pid, info + 16, sizeof(signal_info.ssi_pid));
        memcpy(&signal_info.ssi_uid, info + 20, sizeof(signal_info.ssi_uid));
        if (signal_number == 17 && signal_info.ssi_code > 0) {
            memcpy(&signal_info.ssi_status, info + 24, sizeof(signal_info.ssi_status));
            memcpy(&signal_info.ssi_utime, info + 32, sizeof(signal_info.ssi_utime));
            memcpy(&signal_info.ssi_stime, info + 40, sizeof(signal_info.ssi_stime));
        }
        if (signal_info.ssi_code == -2) {
            memcpy(&signal_info.ssi_tid, info + 16, sizeof(signal_info.ssi_tid));
            memcpy(&signal_info.ssi_overrun, info + 20, sizeof(signal_info.ssi_overrun));
        }
        if (signal_info.ssi_code == -1 || signal_info.ssi_code == -2) {
            memcpy(&signal_info.ssi_ptr, info + 24, sizeof(signal_info.ssi_ptr));
            signal_info.ssi_int = (int32_t)signal_info.ssi_ptr;
        }
        if (copy_to_user((uint8_t *)buffer + count, &signal_info, size) < 0)
            return count ? count : -EFAULT;
        count += (int)size;
    }
    return count;
}

int event_descriptor_read(int fd, void *buffer, int length) {
    event_descriptor_t *descriptor;
    uint64_t value;
    uint64_t now;
    uint64_t wait_ticks;
    uint64_t generation;
    int descriptor_flags;
    int result;
    task_fd_t *entry;

    if (!buffer || length < 0) return -EINVAL;
    if (inotify_is_fd(fd)) return inotify_read_fd(fd, buffer, length);
    entry = task_fd_get(current_task, fd);
    if (entry && (entry->type == FD_TYPE_EPOLL || entry->type == FD_TYPE_PIDFD))
        return -EINVAL;
    descriptor = event_descriptor_get(fd, -1);
    if (descriptor) {
        if (__atomic_load_n(&descriptor->flags, __ATOMIC_RELAXED) & EVENT_SIGNAL) {
            result = signalfd_read(descriptor, buffer, length);
            event_descriptor_put(descriptor);
            return result;
        }
        if (length < (int)sizeof(value) ||
            !user_access_ok(buffer, sizeof(value), UACCESS_WRITE)) {
            event_descriptor_put(descriptor);
            return length < (int)sizeof(value) ? -EINVAL : -EFAULT;
        }
        user_access_end();
        for (;;) {
            generation = descriptor_ready_generation();
            wait_ticks = UINT64_MAX;
            mutex_lock(&eventfd_lock);
            descriptor_flags = descriptor->flags;
            if (descriptor_flags & EVENT_TIMER) {
                if (timerfd_canceled(descriptor)) {
                    descriptor->timer.realtime_generation =
                        timekeeping_realtime_generation();
                    mutex_unlock(&eventfd_lock);
                    event_descriptor_put(descriptor);
                    return -ECANCELED;
                }
                now = timerfd_now(descriptor);
                value = timerfd_expirations(descriptor, now, 1);
                if (!value && descriptor->timer.deadline)
                    wait_ticks = timerfd_remaining(descriptor, now);
            } else {
                value = descriptor->event.counter;
                if (value) {
                    if (descriptor_flags & EFD_SEMAPHORE) value = 1;
                    descriptor->event.counter -= value;
                    descriptor->event.write_sequence++;
                }
            }
            mutex_unlock(&eventfd_lock);
            if (value) break;
            if ((descriptor_flags & EFD_NONBLOCK) || task_has_pending_signals()) {
                event_descriptor_put(descriptor);
                return descriptor_flags & EFD_NONBLOCK ? -EAGAIN : -EINTR;
            }
            descriptor_ready_wait_key(generation, wait_ticks,
                                      (uint64_t)(uintptr_t)descriptor);
        }
        if (!(descriptor_flags & EVENT_TIMER))
            descriptor_ready_notify_key((uint64_t)(uintptr_t)descriptor);
        event_descriptor_put(descriptor);
        if (copy_to_user(buffer, &value, sizeof(value)) < 0) return -EFAULT;
        return sizeof(value);
    }
    return -EBADF;
}

int event_descriptor_write(int fd, const void *buffer, int length) {
    event_descriptor_t *descriptor;
    uint64_t value;
    uint64_t generation;
    int nonblock;

    if (!buffer || length < (int)sizeof(value)) return -EINVAL;
    if (copy_from_user(&value, buffer, sizeof(value)) < 0) return -EFAULT;
    if (value == UINT64_MAX) return -EINVAL;
    descriptor = event_descriptor_get(fd, FD_TYPE_EVENT);
    if (!descriptor) return -EBADF;
    for (;;) {
        generation = descriptor_ready_generation();
        mutex_lock(&eventfd_lock);
        if (value <= UINT64_MAX - 1 - descriptor->event.counter) {
            descriptor->event.counter += value;
            descriptor->event.read_sequence++;
            mutex_unlock(&eventfd_lock);
            break;
        }
        nonblock = descriptor->flags & EFD_NONBLOCK;
        mutex_unlock(&eventfd_lock);
        if (nonblock || task_has_pending_signals()) {
            event_descriptor_put(descriptor);
            return nonblock ? -EAGAIN : -EINTR;
        }
        descriptor_ready_wait_key(generation, UINT64_MAX,
                                  (uint64_t)(uintptr_t)descriptor);
    }
    descriptor_ready_notify_key((uint64_t)(uintptr_t)descriptor);
    event_descriptor_put(descriptor);
    return sizeof(value);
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

void event_descriptors_close_task(pid_t pid) {
    epoll_forget_special_fd(pid, -1);
}

void epoll_adopt_exec_pid(pid_t old_tid, pid_t pid) {
    epoll_instance_t *ep;
    int i;
    int j;

    mutex_lock(&epoll_lock);
    for (i = 0; i < epoll_capacity; i++) {
        ep = &epoll_instances[i];
        if (!ep->special_watches) continue;
        for (j = 0; j < ep->fd_count; j++) {
            if (!ep->fds[j].identity && ep->fds[j].special_owner == old_tid)
                ep->fds[j].special_owner = pid;
        }
    }
    mutex_unlock(&epoll_lock);
}

void syscalls_epoll_init(void) {
    mutex_init(&epoll_lock);
    mutex_init(&eventfd_lock);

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
