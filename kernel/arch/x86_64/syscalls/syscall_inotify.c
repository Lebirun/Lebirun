#include "syscall_defs.h"
#include <lebirun/inotify.h>
#include <stddef.h>

#define INOTIFY_NONBLOCK 0x800
#define INOTIFY_CLOEXEC 0x80000
#define INOTIFY_ONLYDIR 0x01000000u
#define INOTIFY_DONT_FOLLOW 0x02000000u
#define INOTIFY_ALL_EVENTS 0x00000fffu
#define INOTIFY_MASK_ADD 0x20000000
#define INOTIFY_MASK_CREATE 0x10000000
#define INOTIFY_UNMOUNT 0x00002000U
#define INOTIFY_IGNORED 0x00008000
#define INOTIFY_MOVED_FROM 0x00000040U
#define INOTIFY_MOVED_TO 0x00000080U
#define INOTIFY_MOVE_SELF 0x00000800U
#define INOTIFY_ISDIR 0x40000000U
#define INOTIFY_ONESHOT 0x80000000U
#define INOTIFY_EXCL_UNLINK 0x04000000U
#define INOTIFY_DELETE_SELF 0x00000400U
typedef struct inotify_watch {
    struct inotify_watch *next;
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

typedef struct inotify_instance {
    struct inotify_instance *next;
    int refs;
    int flags;
    int next_wd;
    inotify_watch_t *watches;
    int watch_count;
    inotify_queued_event_t *head;
    inotify_queued_event_t *tail;
    uint64_t queue_count;
    uint64_t sequence;
    int overflowed;
} inotify_instance_t;

static inotify_instance_t *inotify_instances;
static int inotify_instance_count;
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

static void inotify_put(inotify_instance_t **reference);

static inotify_instance_t *inotify_get(int fd) {
    inotify_instance_t *instance;
    task_fd_t *entry;
    int locked;

    locked = task_fd_lock(current_task);
    entry = task_fd_get(current_task, fd);
    instance = NULL;
    if (entry && entry->type == FD_TYPE_INOTIFY) {
        instance = entry->private_data;
        __atomic_add_fetch(&instance->refs, 1, __ATOMIC_RELAXED);
    }
    task_fd_unlock(locked);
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
    inotify_instance_t *instance;
    task_fd_t *entry;
    int locked;
    int fd;

    if (!current_task) return -ESRCH;
    if (flags & ~(INOTIFY_NONBLOCK | INOTIFY_CLOEXEC)) return -EINVAL;
    instance = kmalloc(sizeof(*instance));
    if (!instance) return -ENOMEM;
    memset(instance, 0, sizeof(*instance));
    locked = task_fd_lock(current_task);
    fd = task_fd_reserve(current_task);
    if (fd < 0) {
        task_fd_unlock(locked);
        kfree(instance);
        return -EMFILE;
    }
    mutex_lock(&inotify_lock);
    if ((uint64_t)inotify_instance_count >= inotify_max_instances) {
        mutex_unlock(&inotify_lock);
        task_fd_free(current_task, fd);
        task_fd_unlock(locked);
        kfree(instance);
        return -EMFILE;
    }
    instance->refs = 1;
    instance->flags = flags & INOTIFY_NONBLOCK;
    instance->next_wd = 1;
    instance->next = inotify_instances;
    inotify_instances = instance;
    __atomic_add_fetch(&inotify_instance_count, 1, __ATOMIC_RELEASE);
    mutex_unlock(&inotify_lock);
    entry = &current_task->fds[fd];
    entry->type = FD_TYPE_INOTIFY;
    entry->private_data = instance;
    entry->flags = flags & INOTIFY_CLOEXEC;
    __atomic_store_n(&entry->in_use, 1, __ATOMIC_RELEASE);
    task_fd_unlock(locked);
    return fd;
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

static int inotify_same_node(vfs_node_t *left, vfs_node_t *right) {
    vfs_mount_t *mount;

    if (left == right) return 1;
    if (!(left->flags & VFS_DYNAMIC) || !(right->flags & VFS_DYNAMIC) ||
        !left->inode || left->inode != right->inode || left->ops != right->ops)
        return 0;
    mount = vfs_get_mount_for_node(left);
    return mount && mount == vfs_get_mount_for_node(right);
}

static int inotify_detach_watch(inotify_instance_t *instance,
                                inotify_watch_t **link, inotify_watch_t **detached) {
    inotify_watch_t *watch;

    watch = *link;
    *link = watch->next;
    watch->next = *detached;
    *detached = watch;
    instance->watch_count--;
    return inotify_queue(instance, watch->wd, INOTIFY_IGNORED, NULL, 0);
}

static void inotify_release_watches(inotify_watch_t *watch) {
    inotify_watch_t *next;

    while (watch) {
        next = watch->next;
        vfs_unpin(watch->node);
        kfree(watch);
        watch = next;
    }
}

static int sys_inotify_add_watch(int fd, const char *pathname, uint64_t mask) {
    inotify_instance_t *instance __attribute__((cleanup(inotify_put))) = NULL;
    inotify_watch_t *watch;
    vfs_node_t *node;
    char *path;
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
    instance = inotify_get(fd);
    mutex_lock(&inotify_lock);
    if (!instance) {
        mutex_unlock(&inotify_lock);
        vfs_release(node);
        return -EBADF;
    }
    for (watch = instance->watches; watch; watch = watch->next) {
        if (!inotify_same_node(watch->node, node)) continue;
        if (mask & INOTIFY_MASK_CREATE) {
            mutex_unlock(&inotify_lock);
            vfs_release(node);
            return -EEXIST;
        }
        if (mask & INOTIFY_MASK_ADD) watch->mask |= (uint32_t)mask;
        else watch->mask = (uint32_t)mask;
        wd = watch->wd;
        mutex_unlock(&inotify_lock);
        vfs_release(node);
        return wd;
    }
    if ((uint64_t)instance->watch_count >= inotify_max_watches ||
        instance->next_wd == INT32_MAX) {
        mutex_unlock(&inotify_lock);
        vfs_release(node);
        return -ENOSPC;
    }
    watch = kmalloc(sizeof(*watch));
    if (!watch) {
        mutex_unlock(&inotify_lock);
        vfs_release(node);
        return -ENOMEM;
    }
    wd = instance->next_wd++;
    watch->wd = wd;
    watch->node = node;
    watch->mask = (uint32_t)mask;
    watch->next = instance->watches;
    instance->watches = watch;
    instance->watch_count++;
    vfs_pin(node);
    mutex_unlock(&inotify_lock);
    return wd;
}

static int sys_inotify_rm_watch(int fd, const char *wd_ptr, int unused) {
    inotify_instance_t *instance __attribute__((cleanup(inotify_put))) = NULL;
    inotify_watch_t **link;
    inotify_watch_t *detached;
    int wd;
    int queued;

    (void)unused;
    wd = (int)(uintptr_t)wd_ptr;
    detached = NULL;
    instance = inotify_get(fd);
    mutex_lock(&inotify_lock);
    if (!instance) {
        mutex_unlock(&inotify_lock);
        return -EBADF;
    }
    for (link = &instance->watches; *link; link = &(*link)->next) {
        if ((*link)->wd != wd) continue;
        queued = inotify_detach_watch(instance, link, &detached);
        mutex_unlock(&inotify_lock);
        if (queued) descriptor_ready_notify();
        inotify_release_watches(detached);
        return 0;
    }
    mutex_unlock(&inotify_lock);
    return -EINVAL;
}

int inotify_is_fd(int fd) {
    task_fd_t *descriptor;

    descriptor = task_fd_get(current_task, fd);
    return descriptor && descriptor->type == FD_TYPE_INOTIFY;
}

uint64_t inotify_poll_sequence(const task_fd_t *descriptor) {
    inotify_instance_t *instance;
    uint64_t sequence;

    instance = descriptor->private_data;
    mutex_lock(&inotify_lock);
    sequence = instance->sequence;
    mutex_unlock(&inotify_lock);
    return sequence;
}

int inotify_poll(const task_fd_t *descriptor) {
    inotify_instance_t *instance;
    int ready;

    instance = descriptor->private_data;
    mutex_lock(&inotify_lock);
    ready = instance->head != NULL;
    mutex_unlock(&inotify_lock);
    return ready;
}

int inotify_read_fd(int fd, void *buffer, int length) {
    inotify_instance_t *instance __attribute__((cleanup(inotify_put))) = NULL;
    inotify_queued_event_t *event;
    uint8_t *out;
    uint64_t generation;
    uint32_t output_size;
    int flags;
    int written;

    if (length < 16) return -EINVAL;
    out = buffer;
    written = 0;
    instance = inotify_get(fd);
    if (!instance) return -EBADF;
    for (;;) {
        generation = descriptor_ready_generation();
        mutex_lock(&inotify_lock);
        event = instance->head;
        if (!event) {
            flags = instance->flags;
            mutex_unlock(&inotify_lock);
            if (written) return written;
            if (flags & INOTIFY_NONBLOCK) return -EAGAIN;
            if (task_has_pending_signals()) return -EINTR;
            descriptor_ready_wait_key(generation, UINT64_MAX,
                                      (uint64_t)(uintptr_t)instance);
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
        user_access_end();
        if (copy_to_user_nofault(out,
                (uint8_t *)event + offsetof(inotify_queued_event_t, wd), output_size) < 0) {
            mutex_unlock(&inotify_lock);
            return written ? written : -EFAULT;
        }
        instance->head = event->next;
        if (!instance->head) instance->tail = NULL;
        if (event->mask == INOTIFY_Q_OVERFLOW) instance->overflowed = 0;
        instance->queue_count--;
        mutex_unlock(&inotify_lock);
        kfree(event);
        written += (int)output_size;
        out += output_size;
        if (length - written < 16) return written;
    }
}

int inotify_pending_bytes(int fd) {
    inotify_instance_t *instance __attribute__((cleanup(inotify_put))) = NULL;
    inotify_queued_event_t *event;
    uint64_t bytes;

    instance = inotify_get(fd);
    mutex_lock(&inotify_lock);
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

static void inotify_put(inotify_instance_t **reference) {
    inotify_instance_t *instance;
    inotify_instance_t **link;
    inotify_queued_event_t *event;
    inotify_queued_event_t *next;

    instance = *reference;
    if (!instance || __atomic_sub_fetch(&instance->refs, 1, __ATOMIC_ACQ_REL))
        return;
    mutex_lock(&inotify_lock);
    link = &inotify_instances;
    while (*link != instance) link = &(*link)->next;
    *link = instance->next;
    __atomic_sub_fetch(&inotify_instance_count, 1, __ATOMIC_RELEASE);
    mutex_unlock(&inotify_lock);
    for (event = instance->head; event; event = next) {
        next = event->next;
        kfree(event);
    }
    inotify_release_watches(instance->watches);
    kfree(instance);
}

void inotify_retain(const task_fd_t *descriptor) {
    inotify_instance_t *instance;

    instance = descriptor->private_data;
    __atomic_add_fetch(&instance->refs, 1, __ATOMIC_RELAXED);
}

void inotify_release(const task_fd_t *descriptor) {
    inotify_instance_t *instance;

    instance = descriptor->private_data;
    inotify_put(&instance);
}

int inotify_status(const task_fd_t *descriptor, int *flags) {
    inotify_instance_t *instance;
    int result;

    instance = descriptor->private_data;
    mutex_lock(&inotify_lock);
    if (flags) instance->flags = *flags & INOTIFY_NONBLOCK;
    result = instance->flags;
    mutex_unlock(&inotify_lock);
    return result;
}

static int inotify_notify_locked(vfs_node_t *node, uint32_t mask,
                                 const char *name, uint32_t cookie,
                                 inotify_watch_t **detached, int unlinked) {
    inotify_instance_t *instance;
    inotify_watch_t **link;
    inotify_watch_t *watch;
    int queued;

    queued = 0;
    for (instance = inotify_instances; instance; instance = instance->next) {
        for (link = &instance->watches; *link; link = &(*link)->next) {
            watch = *link;
            if ((unlinked && (watch->mask & INOTIFY_EXCL_UNLINK)) ||
                !(watch->mask & (mask & ~INOTIFY_ISDIR)) ||
                !inotify_same_node(watch->node, node)) continue;
            queued |= inotify_queue(instance, watch->wd, mask, name, cookie);
            if (watch->mask & INOTIFY_ONESHOT)
                queued |= inotify_detach_watch(instance, link, detached);
            break;
        }
    }
    return queued;
}

void inotify_notify(vfs_node_t *node, uint32_t mask, const char *name) {
    inotify_watch_t *detached;
    int queued;

    if (!node || !__atomic_load_n(&inotify_instance_count, __ATOMIC_ACQUIRE)) return;
    detached = NULL;
    mutex_lock(&inotify_lock);
    queued = inotify_notify_locked(node, mask, name, 0, &detached, 0);
    if (!name && node->parent && node->parent != node && (mask & 0x3bu)) {
        if (VFS_GET_TYPE(node->flags) == VFS_DIRECTORY) mask |= INOTIFY_ISDIR;
        queued |= inotify_notify_locked(node->parent, mask, vfs_node_name(node),
            0, &detached, (__atomic_load_n(&node->flags, __ATOMIC_ACQUIRE) &
                            VFS_UNLINKED) != 0);
    }
    mutex_unlock(&inotify_lock);
    if (queued) descriptor_ready_notify();
    inotify_release_watches(detached);
}

void inotify_rename(vfs_node_t *node, vfs_node_t *old_parent, const char *old_name,
                    vfs_node_t *new_parent, const char *new_name) {
    static uint32_t next_cookie;
    inotify_watch_t *detached;
    uint32_t cookie;
    uint32_t type;
    int queued;

    if (!__atomic_load_n(&inotify_instance_count, __ATOMIC_ACQUIRE)) return;
    type = VFS_GET_TYPE(node->flags) == VFS_DIRECTORY ? INOTIFY_ISDIR : 0;
    detached = NULL;
    mutex_lock(&inotify_lock);
    cookie = ++next_cookie;
    if (!cookie) cookie = ++next_cookie;
    queued = inotify_notify_locked(old_parent, type | INOTIFY_MOVED_FROM,
                                   old_name, cookie, &detached, 0);
    queued |= inotify_notify_locked(new_parent, type | INOTIFY_MOVED_TO,
                                    new_name, cookie, &detached, 0);
    queued |= inotify_notify_locked(node, INOTIFY_MOVE_SELF, NULL, 0, &detached, 0);
    mutex_unlock(&inotify_lock);
    if (queued) descriptor_ready_notify();
    inotify_release_watches(detached);
}

static void inotify_invalidate(vfs_node_t *node, vfs_mount_t *mount) {
    inotify_instance_t *instance;
    inotify_watch_t **link;
    inotify_watch_t *detached;
    int queued;

    if (!__atomic_load_n(&inotify_instance_count, __ATOMIC_ACQUIRE)) return;
    queued = 0;
    detached = NULL;
    mutex_lock(&inotify_lock);
    for (instance = inotify_instances; instance; instance = instance->next) {
        link = &instance->watches;
        while (*link) {
            if (node ? inotify_same_node((*link)->node, node) :
                vfs_get_mount_for_node((*link)->node) == mount) {
                if (node && ((*link)->mask & INOTIFY_DELETE_SELF))
                    queued |= inotify_queue(instance, (*link)->wd,
                                             INOTIFY_DELETE_SELF, NULL, 0);
                if (mount) queued |= inotify_queue(instance, (*link)->wd,
                                                   INOTIFY_UNMOUNT, NULL, 0);
                queued |= inotify_detach_watch(instance, link, &detached);
            } else {
                link = &(*link)->next;
            }
        }
    }
    mutex_unlock(&inotify_lock);
    if (queued) descriptor_ready_notify();
    inotify_release_watches(detached);
}

void inotify_invalidate_node(vfs_node_t *node) {
    if (node) inotify_invalidate(node, NULL);
}

void inotify_invalidate_mount(void *mount) {
    if (mount) inotify_invalidate(NULL, mount);
}

void syscalls_inotify_init(void) {
    inotify_instances = NULL;
    mutex_init(&inotify_lock);
    syscall_table_set(SYSCALL_INOTIFY_INIT, (void *)(sys_inotify_init));
    syscall_table_set(SYSCALL_INOTIFY_INIT1, (void *)(sys_inotify_init1));
    syscall_table_set(SYSCALL_INOTIFY_ADD_WATCH, (void *)(sys_inotify_add_watch));
    syscall_table_set(SYSCALL_INOTIFY_RM_WATCH, (void *)(sys_inotify_rm_watch));
}
