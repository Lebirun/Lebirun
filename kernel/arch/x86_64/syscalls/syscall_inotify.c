#include "syscall_defs.h"
#include <lebirun/inotify.h>
#include <stddef.h>

#define INOTIFY_BASE_FD 0x78000000
#define INOTIFY_NONBLOCK 0x800
#define INOTIFY_CLOEXEC 0x80000
#define INOTIFY_ONLYDIR 0x01000000u
#define INOTIFY_DONT_FOLLOW 0x02000000u
#define INOTIFY_ALL_EVENTS 0x00000fffu
#define INOTIFY_MASK_ADD 0x20000000
#define INOTIFY_MASK_CREATE 0x10000000
#define INOTIFY_IGNORED 0x00008000
#define INOTIFY_MOVED_FROM 0x00000040U
#define INOTIFY_MOVED_TO 0x00000080U
#define INOTIFY_MOVE_SELF 0x00000800U
#define INOTIFY_ISDIR 0x40000000U
typedef struct {
    vfs_node_t *node;
    int wd;
    uint32_t mask;
} inotify_watch_t;

typedef struct inotify_queued_event {
    struct inotify_queued_event *next;
    int wd;
    uint32_t mask;
    uint32_t cookie;
    uint32_t name_length;
    char name[];
} inotify_queued_event_t;

_Static_assert(offsetof(inotify_queued_event_t, name) -
               offsetof(inotify_queued_event_t, wd) == 16, "inotify event ABI");

typedef struct {
    int in_use;
    pid_t owner_pid;
    int flags;
    int next_wd;
    inotify_watch_t *watches;
    int watch_count;
    int watch_capacity;
    inotify_queued_event_t *head;
    inotify_queued_event_t *tail;
    uint64_t queue_count;
    uint64_t sequence;
    uint64_t identity;
    int overflowed;
} inotify_instance_t;

static inotify_instance_t *inotify_instances;
static int inotify_capacity;
static int inotify_instance_count;
static uint64_t inotify_instance_identity;
static mutex_t inotify_lock;

static uint64_t inotify_max_instances = 128;
static uint64_t inotify_max_watches = 8192;
static uint64_t inotify_max_queued = 16384;

#define INOTIFY_Q_OVERFLOW 0x00004000u

uint64_t inotify_get_max_instances(void) { return inotify_max_instances; }
uint64_t inotify_get_max_watches(void) { return inotify_max_watches; }
uint64_t inotify_get_max_queued(void) { return inotify_max_queued; }
int inotify_set_max_instances(uint64_t v) {
    if (v == 0 || v > 1048576) return -1;
    inotify_max_instances = v;
    return 0;
}
int inotify_set_max_watches(uint64_t v) {
    if (v == 0 || v > 1048576) return -1;
    inotify_max_watches = v;
    return 0;
}
int inotify_set_max_queued(uint64_t v) {
    if (v == 0 || v > 1048576) return -1;
    inotify_max_queued = v;
    return 0;
}

static int inotify_grow(void) {
    inotify_instance_t *new_instances;
    int new_capacity;

    new_instances = krealloc_grow_array(inotify_instances, inotify_capacity,
                                        &new_capacity, 1,
                                        sizeof(*new_instances));
    if (!new_instances) return -1;
    inotify_instances = new_instances;
    inotify_capacity = new_capacity;
    return 0;
}

static int inotify_allocate(void) {
    int index;

    if (inotify_instance_count < inotify_capacity) {
        for (index = 0; index < inotify_capacity; index++) {
            if (!inotify_instances[index].in_use) return index;
        }
    }
    index = inotify_capacity;
    if (inotify_grow() < 0) return -1;
    return index;
}

static inotify_instance_t *inotify_get(int fd) {
    int index;
    inotify_instance_t *instance;

    if (fd < INOTIFY_BASE_FD) return NULL;
    index = fd - INOTIFY_BASE_FD;
    if (index >= inotify_capacity || !current_task) return NULL;
    instance = &inotify_instances[index];
    if (!instance->in_use || instance->owner_pid != current_task->pid)
        return NULL;
    return instance;
}

static int inotify_queue(inotify_instance_t *instance, int wd, uint32_t mask,
                          const char *name, uint32_t cookie) {
    inotify_queued_event_t *event;
    size_t length;
    size_t padded_length;
    size_t allocation_size;

    if (instance->overflowed && instance->queue_count >= inotify_max_queued) return 0;
    length = name ? strlen(name) : 0;
    if (length > UINT32_MAX - 4) return 0;
    padded_length = name ? (length + 1 + 3) & ~(size_t)3 : 0;
    event = instance->tail;
    if (event && event->wd == wd && event->mask == mask && event->cookie == cookie &&
        event->name_length == padded_length &&
        (!name || strcmp(event->name, name) == 0)) return 0;
    if (instance->queue_count >= inotify_max_queued) {
        mask = INOTIFY_Q_OVERFLOW;
        cookie = 0;
        wd = -1;
        name = NULL;
        length = 0;
        padded_length = 0;
    }
    if (padded_length > SIZE_MAX - sizeof(inotify_queued_event_t)) return 0;
    allocation_size = sizeof(inotify_queued_event_t) + padded_length;
    event = (inotify_queued_event_t *)kmalloc(allocation_size);
    if (!event) return 0;
    event->next = NULL;
    event->cookie = cookie;
    event->name_length = (uint32_t)padded_length;
    event->wd = wd;
    event->mask = mask;
    if (name) {
        memcpy(event->name, name, length);
        memset(event->name + length, 0, padded_length - length);
    }
    if (instance->tail) {
        instance->tail->next = event;
    } else {
        instance->head = event;
    }
    instance->tail = event;
    instance->queue_count++;
    instance->sequence++;
    if (mask == INOTIFY_Q_OVERFLOW) instance->overflowed = 1;
    return 1;
}

static int inotify_create(int flags) {
    int index;

    if (flags & ~(INOTIFY_NONBLOCK | INOTIFY_CLOEXEC)) return -EINVAL;
    mutex_lock(&inotify_lock);
    if ((uint64_t)inotify_instance_count >= inotify_max_instances) {
        mutex_unlock(&inotify_lock);
        return -EMFILE;
    }
    index = inotify_allocate();
    if (index < 0) {
        mutex_unlock(&inotify_lock);
        return -EMFILE;
    }
    inotify_instances[index].in_use = 1;
    inotify_instances[index].owner_pid = current_task ? current_task->pid : 0;
    inotify_instances[index].flags = flags;
    inotify_instances[index].identity = ++inotify_instance_identity;
    inotify_instances[index].next_wd = 1;
    __atomic_add_fetch(&inotify_instance_count, 1, __ATOMIC_RELEASE);
    mutex_unlock(&inotify_lock);
    return INOTIFY_BASE_FD + index;
}

static int sys_inotify_init(int unused, const char *unused2, int unused3) {
    (void)unused;
    (void)unused2;
    (void)unused3;
    return inotify_create(0);
}

static int sys_inotify_init1(int flags, const char *unused, int unused2) {
    (void)unused;
    (void)unused2;
    return inotify_create(flags);
}

static int sys_inotify_add_watch(int fd, const char *pathname, uint64_t mask) {
    inotify_instance_t *instance;
    inotify_watch_t *new_watches;
    vfs_node_t *node;
    char *path;
    int new_capacity;
    int i;
    int wd;
    int error;

    if (!(mask & INOTIFY_ALL_EVENTS) ||
        ((mask & INOTIFY_MASK_ADD) && (mask & INOTIFY_MASK_CREATE)))
        return -EINVAL;
    path = copy_string_from_user_alloc(pathname);
    if (!path) return -EFAULT;
    node = vfs_namei_error(path, !(mask & INOTIFY_DONT_FOLLOW), &error);
    kfree(path);
    if (!node) return error;
    if ((mask & INOTIFY_ONLYDIR) && VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) {
        vfs_release(node);
        return -ENOTDIR;
    }
    error = vfs_check_perm(node, VFS_PERM_READ);
    if (error < 0) {
        vfs_release(node);
        return error;
    }
    mutex_lock(&inotify_lock);
    instance = inotify_get(fd);
    if (!instance) {
        mutex_unlock(&inotify_lock);
        vfs_release(node);
        return -EBADF;
    }
    for (i = 0; i < instance->watch_count; i++) {
        if (instance->watches[i].node != node) continue;
        if (mask & INOTIFY_MASK_CREATE) {
            mutex_unlock(&inotify_lock);
            vfs_release(node);
            return -EEXIST;
        }
        if (mask & INOTIFY_MASK_ADD) {
            instance->watches[i].mask |= (uint32_t)mask;
        } else {
            instance->watches[i].mask = (uint32_t)mask;
        }
        wd = instance->watches[i].wd;
        mutex_unlock(&inotify_lock);
        vfs_release(node);
        return wd;
    }
    if ((uint64_t)instance->watch_count >= inotify_max_watches) {
        mutex_unlock(&inotify_lock);
        vfs_release(node);
        return -ENOSPC;
    }
    if (instance->watch_count == instance->watch_capacity) {
        if (instance->watch_capacity > INT32_MAX / 2) {
            mutex_unlock(&inotify_lock);
            vfs_release(node);
            return -ENOMEM;
        }
        new_capacity = instance->watch_capacity ?
                       instance->watch_capacity * 2 : 1;
        if ((uint64_t)new_capacity > SIZE_MAX / sizeof(inotify_watch_t)) {
            mutex_unlock(&inotify_lock);
            vfs_release(node);
            return -ENOMEM;
        }
        new_watches = (inotify_watch_t *)krealloc(
            instance->watches,
            (uint64_t)new_capacity * sizeof(inotify_watch_t));
        if (!new_watches) {
            mutex_unlock(&inotify_lock);
            vfs_release(node);
            return -ENOMEM;
        }
        instance->watches = new_watches;
        instance->watch_capacity = new_capacity;
    }
    wd = instance->next_wd++;
    instance->watches[instance->watch_count].wd = wd;
    instance->watches[instance->watch_count].node = node;
    instance->watches[instance->watch_count].mask = (uint32_t)mask;
    instance->watch_count++;
    vfs_open(node, 0);
    mutex_unlock(&inotify_lock);
    vfs_release(node);
    return wd;
}

static int sys_inotify_rm_watch(int fd, const char *wd_ptr, int unused) {
    inotify_instance_t *instance;
    vfs_node_t *node;
    int wd;
    int i;
    int queued;

    (void)unused;
    wd = (int)(uintptr_t)wd_ptr;
    mutex_lock(&inotify_lock);
    instance = inotify_get(fd);
    if (!instance) {
        mutex_unlock(&inotify_lock);
        return -EBADF;
    }
    for (i = 0; i < instance->watch_count; i++) {
        if (instance->watches[i].wd != wd) continue;
        node = instance->watches[i].node;
        queued = inotify_queue(instance, wd, INOTIFY_IGNORED, NULL, 0);
        if (i + 1 < instance->watch_count) {
            memmove(&instance->watches[i], &instance->watches[i + 1],
                    (instance->watch_count - i - 1) * sizeof(inotify_watch_t));
        }
        instance->watch_count--;
        if (instance->watch_count == 0) {
            kfree(instance->watches);
            instance->watches = NULL;
            instance->watch_capacity = 0;
        }
        mutex_unlock(&inotify_lock);
        if (queued) descriptor_ready_notify();
        vfs_close(node);
        return 0;
    }
    mutex_unlock(&inotify_lock);
    return -EINVAL;
}

int inotify_is_fd(int fd) {
    int index;
    int result;

    if (fd < INOTIFY_BASE_FD) return 0;
    index = fd - INOTIFY_BASE_FD;
    result = 0;
    mutex_lock(&inotify_lock);
    if (index >= 0 && index < inotify_capacity && inotify_instances &&
        inotify_instances[index].in_use && current_task &&
        inotify_instances[index].owner_pid == current_task->pid) {
        result = 1;
    }
    mutex_unlock(&inotify_lock);
    return result;
}

uint64_t inotify_poll_sequence(int fd) {
    inotify_instance_t *instance;
    uint64_t sequence;

    mutex_lock(&inotify_lock);
    instance = inotify_get(fd);
    sequence = instance ? instance->sequence : 0;
    mutex_unlock(&inotify_lock);
    return sequence;
}

int inotify_poll_fd(int fd) {
    inotify_instance_t *instance;
    int ready;

    if (fd < INOTIFY_BASE_FD) return -EBADF;
    mutex_lock(&inotify_lock);
    instance = inotify_get(fd);
    ready = instance && instance->head ? 1 : 0;
    mutex_unlock(&inotify_lock);
    return instance ? ready : -EBADF;
}

int inotify_read_fd(int fd, void *buffer, int length) {
    inotify_instance_t *instance;
    inotify_queued_event_t *event;
    uint8_t *out;
    uint64_t generation;
    uint64_t identity;
    uint32_t output_size;
    int flags;
    int written;

    if (length < 16) return -EINVAL;
    out = buffer;
    written = 0;
    identity = 0;
    for (;;) {
        generation = descriptor_ready_generation();
        mutex_lock(&inotify_lock);
        instance = inotify_get(fd);
        if (!instance || (identity && identity != instance->identity)) {
            mutex_unlock(&inotify_lock);
            return written ? written : -EBADF;
        }
        identity = instance->identity;
        event = instance->head;
        if (!event) {
            flags = instance->flags;
            mutex_unlock(&inotify_lock);
            if (written) return written;
            if (flags & INOTIFY_NONBLOCK) return -EAGAIN;
            if (task_has_pending_signals()) return -EINTR;
            descriptor_ready_wait_borrowed_keys(generation, UINT64_MAX, NULL, 0);
            continue;
        }
        output_size = 16 + event->name_length;
        if (length - written < (int)output_size) {
            mutex_unlock(&inotify_lock);
            return written ? written : -EINVAL;
        }
        if (!user_access_ok(out, output_size, UACCESS_WRITE)) {
            mutex_unlock(&inotify_lock);
            return written ? written : -EFAULT;
        }
        instance->head = event->next;
        if (!instance->head) instance->tail = NULL;
        if (event->mask == INOTIFY_Q_OVERFLOW) instance->overflowed = 0;
        instance->queue_count--;
        mutex_unlock(&inotify_lock);
        if (copy_to_user(out, (uint8_t *)event + offsetof(inotify_queued_event_t, wd),
                         output_size) < 0) {
            kfree(event);
            return written ? written : -EFAULT;
        }
        kfree(event);
        written += (int)output_size;
        out += output_size;
        if (length - written < 16) return written;
    }
}

int inotify_pending_bytes(int fd) {
    inotify_instance_t *instance;
    inotify_queued_event_t *event;
    uint64_t bytes;

    mutex_lock(&inotify_lock);
    instance = inotify_get(fd);
    if (!instance) {
        mutex_unlock(&inotify_lock);
        return -EBADF;
    }
    bytes = 0;
    for (event = instance->head; event; event = event->next) {
        bytes += 16 + (uint64_t)event->name_length;
        if (bytes >= INT32_MAX) break;
    }
    mutex_unlock(&inotify_lock);
    return bytes > INT32_MAX ? INT32_MAX : (int)bytes;
}

static void inotify_close_locked(inotify_instance_t *instance, int fd) {
    inotify_queued_event_t *event;
    inotify_queued_event_t *next;
    inotify_watch_t *watches;
    pid_t pid;
    int watch_count;
    int i;

    pid = instance->owner_pid;
    watches = instance->watches;
    watch_count = instance->watch_count;
    event = instance->head;
    memset(instance, 0, sizeof(*instance));
    if (!__atomic_sub_fetch(&inotify_instance_count, 1, __ATOMIC_RELEASE)) {
        kfree(inotify_instances);
        inotify_instances = NULL;
        inotify_capacity = 0;
    }
    mutex_unlock(&inotify_lock);
    if (fd >= 0) epoll_forget_special_fd(pid, fd);
    descriptor_ready_notify();
    while (event) {
        next = event->next;
        kfree(event);
        event = next;
    }
    for (i = 0; i < watch_count; i++) vfs_close(watches[i].node);
    kfree(watches);
}

int inotify_close_fd(int fd) {
    inotify_instance_t *instance;

    mutex_lock(&inotify_lock);
    instance = inotify_get(fd);
    if (!instance) {
        mutex_unlock(&inotify_lock);
        return -EBADF;
    }
    inotify_close_locked(instance, fd);
    return 0;
}

enum inotify_close_mode {
    INOTIFY_CLOSE_RANGE,
    INOTIFY_MARK_CLOEXEC,
    INOTIFY_CLOSE_EXEC,
    INOTIFY_CLOSE_EXIT
};

static void inotify_close_matching(pid_t pid, unsigned int first, unsigned int last,
                                   enum inotify_close_mode mode) {
    inotify_instance_t *instance;
    int i;
    int start;

    if (last < INOTIFY_BASE_FD || first > INT32_MAX || first > last) return;
    if (!__atomic_load_n(&inotify_instance_count, __ATOMIC_ACQUIRE)) return;
    start = first > INOTIFY_BASE_FD ? first - INOTIFY_BASE_FD : 0;
    mutex_lock(&inotify_lock);
    i = inotify_capacity;
    if (last - INOTIFY_BASE_FD < (unsigned int)i)
        i = last - INOTIFY_BASE_FD + 1;
    while (i > start) {
        instance = &inotify_instances[--i];
        if (!instance->in_use || instance->owner_pid != pid) continue;
        if (mode == INOTIFY_MARK_CLOEXEC) {
            instance->flags |= INOTIFY_CLOEXEC;
            continue;
        }
        if (mode == INOTIFY_CLOSE_EXEC && !(instance->flags & INOTIFY_CLOEXEC)) continue;
        inotify_close_locked(instance, mode == INOTIFY_CLOSE_EXIT ? -1 : INOTIFY_BASE_FD + i);
        mutex_lock(&inotify_lock);
        if (i > inotify_capacity) i = inotify_capacity;
    }
    mutex_unlock(&inotify_lock);
}

void inotify_close_range(unsigned int first, unsigned int last, int cloexec) {
    if (current_task)
        inotify_close_matching(current_task->pid, first, last,
                               cloexec ? INOTIFY_MARK_CLOEXEC : INOTIFY_CLOSE_RANGE);
}

void inotify_close_cloexec(pid_t pid) {
    inotify_close_matching(pid, 0, INT32_MAX, INOTIFY_CLOSE_EXEC);
}

void inotify_close_task(pid_t pid) {
    inotify_close_matching(pid, 0, INT32_MAX, INOTIFY_CLOSE_EXIT);
}

static int inotify_notify_locked(vfs_node_t *node, uint32_t mask,
                                 const char *name, uint32_t cookie) {
    inotify_instance_t *instance;
    inotify_watch_t *watch;
    int i;
    int j;
    int queued;
    vfs_mount_t *mount;
    vfs_node_t *watched;

    queued = 0;
    mount = node->inode && (node->flags & VFS_DYNAMIC) ?
            vfs_get_mount_for_node(node) : NULL;
    for (i = 0; i < inotify_capacity; i++) {
        instance = &inotify_instances[i];
        if (!instance->in_use) continue;
        for (j = 0; j < instance->watch_count; j++) {
            watch = &instance->watches[j];
            watched = watch->node;
            if (watched != node && (!mount || !(watched->flags & VFS_DYNAMIC) ||
                watched->ops != node->ops || watched->inode != node->inode ||
                vfs_get_mount_for_node(watched) != mount)) continue;
            if (watch->mask & (mask & ~INOTIFY_ISDIR))
                queued |= inotify_queue(instance, watch->wd, mask, name, cookie);
            break;
        }
    }
    return queued;
}

void inotify_notify(vfs_node_t *node, uint32_t mask, const char *name) {
    int queued;

    if (!node || !__atomic_load_n(&inotify_instance_count, __ATOMIC_ACQUIRE)) return;
    mutex_lock(&inotify_lock);
    queued = inotify_notify_locked(node, mask, name, 0);
    mutex_unlock(&inotify_lock);
    if (queued) descriptor_ready_notify();
}

void inotify_rename(vfs_node_t *node, vfs_node_t *old_parent, const char *old_name,
                    vfs_node_t *new_parent, const char *new_name) {
    static uint32_t next_cookie;
    uint32_t cookie;
    uint32_t type;
    int queued;

    if (!__atomic_load_n(&inotify_instance_count, __ATOMIC_ACQUIRE)) return;
    type = VFS_GET_TYPE(node->flags) == VFS_DIRECTORY ? INOTIFY_ISDIR : 0;
    mutex_lock(&inotify_lock);
    cookie = ++next_cookie;
    if (!cookie) cookie = ++next_cookie;
    queued = inotify_notify_locked(old_parent, type | INOTIFY_MOVED_FROM, old_name, cookie);
    queued |= inotify_notify_locked(new_parent, type | INOTIFY_MOVED_TO, new_name, cookie);
    queued |= inotify_notify_locked(node, INOTIFY_MOVE_SELF, NULL, 0);
    mutex_unlock(&inotify_lock);
    if (queued) descriptor_ready_notify();
}

void inotify_invalidate_node(vfs_node_t *node) {
    inotify_instance_t *instance;
    int i;
    int j;
    vfs_node_t *watched;

    if (!node || !__atomic_load_n(&inotify_instance_count, __ATOMIC_ACQUIRE)) return;
    mutex_lock(&inotify_lock);
    for (i = 0; i < inotify_capacity; i++) {
        instance = &inotify_instances[i];
        if (!instance->in_use) continue;
        for (j = 0; j < instance->watch_count; j++) {
            if (instance->watches[j].node != node) continue;
            watched = instance->watches[j].node;
            inotify_queue(instance, instance->watches[j].wd,
                          INOTIFY_IGNORED, NULL, 0);
            if (j + 1 < instance->watch_count) {
                memmove(&instance->watches[j], &instance->watches[j + 1],
                        (instance->watch_count - j - 1) *
                            sizeof(inotify_watch_t));
            }
            instance->watch_count--;
            if (instance->watch_count == 0) {
                kfree(instance->watches);
                instance->watches = NULL;
                instance->watch_capacity = 0;
            }
            mutex_unlock(&inotify_lock);
            vfs_close(watched);
            descriptor_ready_notify();
            mutex_lock(&inotify_lock);
            if (i >= inotify_capacity) break;
            instance = &inotify_instances[i];
            if (!instance->in_use) break;
            j = -1;
        }
    }
    mutex_unlock(&inotify_lock);
}

void inotify_invalidate_mount(void *mount) {
    inotify_instance_t *instance;
    vfs_mount_t *m;
    int i;
    int j;
    vfs_node_t *watched;

    if (!mount || !__atomic_load_n(&inotify_instance_count, __ATOMIC_ACQUIRE)) return;
    m = (vfs_mount_t *)mount;
    mutex_lock(&inotify_lock);
    for (i = 0; i < inotify_capacity; i++) {
        instance = &inotify_instances[i];
        if (!instance->in_use) continue;
        for (j = 0; j < instance->watch_count; j++) {
            watched = instance->watches[j].node;
            if (!watched || vfs_get_mount_for_node(watched) != m) continue;
            inotify_queue(instance, instance->watches[j].wd,
                          INOTIFY_IGNORED, NULL, 0);
            if (j + 1 < instance->watch_count) {
                memmove(&instance->watches[j], &instance->watches[j + 1],
                        (instance->watch_count - j - 1) *
                            sizeof(inotify_watch_t));
            }
            instance->watch_count--;
            if (instance->watch_count == 0) {
                kfree(instance->watches);
                instance->watches = NULL;
                instance->watch_capacity = 0;
            }
            mutex_unlock(&inotify_lock);
            vfs_close(watched);
            descriptor_ready_notify();
            mutex_lock(&inotify_lock);
            if (i >= inotify_capacity) break;
            instance = &inotify_instances[i];
            if (!instance->in_use) break;
            j = -1;
        }
    }
    mutex_unlock(&inotify_lock);
}

void syscalls_inotify_init(void) {
    inotify_instances = NULL;
    inotify_capacity = 0;
    mutex_init(&inotify_lock);
    syscall_table_set(SYSCALL_INOTIFY_INIT, (void *)(sys_inotify_init));
    syscall_table_set(SYSCALL_INOTIFY_INIT1, (void *)(sys_inotify_init1));
    syscall_table_set(SYSCALL_INOTIFY_ADD_WATCH, (void *)(sys_inotify_add_watch));
    syscall_table_set(SYSCALL_INOTIFY_RM_WATCH, (void *)(sys_inotify_rm_watch));
}
