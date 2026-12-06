#include "syscall_defs.h"
#include <lebirun/inotify.h>

#define INOTIFY_BASE_FD 0x78000000
#define INOTIFY_NONBLOCK 0x800
#define INOTIFY_CLOEXEC 0x80000
#define INOTIFY_MASK_ADD 0x20000000
#define INOTIFY_MASK_CREATE 0x10000000
#define INOTIFY_IGNORED 0x00008000
typedef struct {
    int wd;
    vfs_node_t *node;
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
    int overflowed;
} inotify_instance_t;

static inotify_instance_t *inotify_instances;
static int inotify_capacity;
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

    for (index = 0; index < inotify_capacity; index++) {
        if (!inotify_instances[index].in_use) return index;
    }
    if (inotify_grow() < 0) return -1;
    return inotify_capacity / 2;
}

static inotify_instance_t *inotify_get(int fd) {
    int index;
    inotify_instance_t *instance;

    index = fd - INOTIFY_BASE_FD;
    if (index < 0 || index >= inotify_capacity || !current_task) return NULL;
    instance = &inotify_instances[index];
    if (!instance->in_use || instance->owner_pid != current_task->pid)
        return NULL;
    return instance;
}

static void inotify_queue(inotify_instance_t *instance, int wd, uint32_t mask,
                          const char *name) {
    inotify_queued_event_t *event;
    size_t length;
    size_t padded_length;
    size_t allocation_size;

    if (!instance) return;
    length = name ? strlen(name) : 0;
    if (length > UINT32_MAX - 4) return;
    padded_length = name ? (length + 1 + 3) & ~(size_t)3 : 0;
    event = instance->tail;
    if (event && event->wd == wd && event->mask == mask &&
        event->name_length == padded_length &&
        (!name || strcmp(event->name, name) == 0)) return;
    if (instance->queue_count >= inotify_max_queued) {
        if (instance->overflowed) return;
        mask = INOTIFY_Q_OVERFLOW;
        wd = -1;
        name = NULL;
        length = 0;
        padded_length = 0;
    }
    if (padded_length > SIZE_MAX - sizeof(inotify_queued_event_t)) return;
    allocation_size = sizeof(inotify_queued_event_t) + padded_length;
    event = (inotify_queued_event_t *)kmalloc(allocation_size);
    if (!event) return;
    memset(event, 0, allocation_size);
    event->wd = wd;
    event->mask = mask;
    if (name) {
        memcpy(event->name, name, length);
        event->name_length = (uint32_t)padded_length;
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
}

static int inotify_create(int flags) {
    int index;
    int count;

    if (flags & ~(INOTIFY_NONBLOCK | INOTIFY_CLOEXEC)) return -EINVAL;
    mutex_lock(&inotify_lock);
    count = 0;
    for (index = 0; index < inotify_capacity; index++) {
        if (inotify_instances[index].in_use) count++;
    }
    if ((uint64_t)count >= inotify_max_instances) {
        mutex_unlock(&inotify_lock);
        return -EMFILE;
    }
    index = inotify_allocate();
    if (index < 0) {
        mutex_unlock(&inotify_lock);
        return -EMFILE;
    }
    memset(&inotify_instances[index], 0, sizeof(inotify_instance_t));
    inotify_instances[index].in_use = 1;
    inotify_instances[index].owner_pid = current_task ? current_task->pid : 0;
    inotify_instances[index].flags = flags;
    inotify_instances[index].next_wd = 1;
    inotify_instance_count++;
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

    path = copy_string_from_user_alloc(pathname);
    if (!path) return -EFAULT;
    node = vfs_lookup(path);
    kfree(path);
    if (!node) return -ENOENT;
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
        inotify_queue(instance, wd, INOTIFY_IGNORED, NULL);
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
    uint8_t output[16];
    uint32_t output_size;
    int flags;

retry_read:
    mutex_lock(&inotify_lock);
    instance = inotify_get(fd);
    if (!instance) {
        mutex_unlock(&inotify_lock);
        return -EBADF;
    }
    event = instance->head;
    if (!event) {
        flags = instance->flags;
        mutex_unlock(&inotify_lock);
        if (flags & INOTIFY_NONBLOCK) return -EAGAIN;
        if (signal_pending_mask(current_task)) return -EINTR;
        sleep_ticks(1);
        goto retry_read;
    }
    output_size = 16 + event->name_length;
    if (length < (int)output_size) {
        mutex_unlock(&inotify_lock);
        return -EINVAL;
    }
    if (!user_access_ok(buffer, output_size, UACCESS_WRITE)) {
        mutex_unlock(&inotify_lock);
        return -EFAULT;
    }
    memset(output, 0, sizeof(output));
    memcpy(output, &event->wd, sizeof(event->wd));
    memcpy(output + 4, &event->mask, sizeof(event->mask));
    memcpy(output + 8, &event->cookie, sizeof(event->cookie));
    memcpy(output + 12, &event->name_length, sizeof(event->name_length));
    instance->head = event->next;
    if (!instance->head) {
        instance->tail = NULL;
        instance->overflowed = 0;
    }
    instance->queue_count--;
    mutex_unlock(&inotify_lock);
    if (copy_to_user(buffer, output, sizeof(output)) < 0 ||
        (event->name_length &&
         copy_to_user((uint8_t *)buffer + sizeof(output), event->name,
                      event->name_length) < 0)) {
        kfree(event);
        return -EFAULT;
    }
    kfree(event);
    return (int)output_size;
}

int inotify_close_fd(int fd) {
    inotify_instance_t *instance;
    inotify_queued_event_t *event;
    inotify_queued_event_t *next;
    inotify_watch_t *watches;
    int watch_count;
    int i;
    int any_in_use;

    watches = NULL;
    watch_count = 0;
    mutex_lock(&inotify_lock);
    instance = inotify_get(fd);
    if (!instance) {
        mutex_unlock(&inotify_lock);
        return -EBADF;
    }
    watches = instance->watches;
    watch_count = instance->watch_count;
    event = instance->head;
    while (event) {
        next = event->next;
        kfree(event);
        event = next;
    }
    memset(instance, 0, sizeof(inotify_instance_t));
    if (inotify_instance_count > 0) inotify_instance_count--;
    any_in_use = 0;
    for (i = 0; i < inotify_capacity; i++) {
        if (inotify_instances[i].in_use) {
            any_in_use = 1;
            break;
        }
    }
    if (!any_in_use) {
        kfree(inotify_instances);
        inotify_instances = NULL;
        inotify_capacity = 0;
    }
    mutex_unlock(&inotify_lock);
    epoll_forget_special_fd(current_task->pid, fd);
    for (i = 0; i < watch_count; i++) vfs_close(watches[i].node);
    kfree(watches);
    return 0;
}

void inotify_close_range(unsigned int first, unsigned int last, int cloexec) {
    unsigned int fd;
    int capacity;
    int i;

    if (!current_task) return;
    if (cloexec) {
        mutex_lock(&inotify_lock);
        for (i = 0; i < inotify_capacity; i++) {
            fd = (unsigned int)(INOTIFY_BASE_FD + i);
            if (fd < first || fd > last || !inotify_instances[i].in_use ||
                inotify_instances[i].owner_pid != current_task->pid)
                continue;
            inotify_instances[i].flags |= INOTIFY_CLOEXEC;
        }
        mutex_unlock(&inotify_lock);
        return;
    }
    capacity = inotify_capacity;
    for (i = capacity - 1; i >= 0; i--) {
        fd = (unsigned int)(INOTIFY_BASE_FD + i);
        if (fd >= first && fd <= last && inotify_is_fd((int)fd))
            inotify_close_fd((int)fd);
    }
}

void inotify_close_cloexec(pid_t pid) {
    int capacity;
    int fd;
    int i;

    capacity = inotify_capacity;
    for (i = capacity - 1; i >= 0; i--) {
        if (!inotify_instances[i].in_use ||
            inotify_instances[i].owner_pid != pid ||
            !(inotify_instances[i].flags & INOTIFY_CLOEXEC))
            continue;
        fd = INOTIFY_BASE_FD + i;
        inotify_close_fd(fd);
    }
}

void inotify_close_task(pid_t pid) {
    inotify_queued_event_t *event;
    inotify_queued_event_t *next;
    inotify_watch_t *watches;
    int watch_count;
    int index;
    int i;
    int any_in_use;

    for (;;) {
        watches = NULL;
        watch_count = 0;
        event = NULL;
        index = -1;
        mutex_lock(&inotify_lock);
        for (i = 0; i < inotify_capacity; i++) {
            if (inotify_instances[i].in_use &&
                inotify_instances[i].owner_pid == pid) {
                index = i;
                break;
            }
        }
        if (index >= 0) {
            watches = inotify_instances[index].watches;
            watch_count = inotify_instances[index].watch_count;
            event = inotify_instances[index].head;
            memset(&inotify_instances[index], 0,
                   sizeof(inotify_instance_t));
            if (inotify_instance_count > 0) inotify_instance_count--;
        }
        any_in_use = 0;
        for (i = 0; i < inotify_capacity; i++) {
            if (inotify_instances[i].in_use) {
                any_in_use = 1;
                break;
            }
        }
        if (!any_in_use) {
            kfree(inotify_instances);
            inotify_instances = NULL;
            inotify_capacity = 0;
        }
        mutex_unlock(&inotify_lock);
        while (event) {
            next = event->next;
            kfree(event);
            event = next;
        }
        for (i = 0; i < watch_count; i++) vfs_close(watches[i].node);
        kfree(watches);
        if (index < 0) return;
    }
}

void inotify_notify(vfs_node_t *node, uint32_t mask, const char *name) {
    inotify_instance_t *instance;
    inotify_watch_t *watch;
    int i;
    int j;
    int queued;

    if (!node) return;
    queued = 0;
    mutex_lock(&inotify_lock);
    for (i = 0; i < inotify_capacity; i++) {
        instance = &inotify_instances[i];
        if (!instance->in_use) continue;
        for (j = 0; j < instance->watch_count; j++) {
            watch = &instance->watches[j];
            if (watch->node == node && (watch->mask & mask)) {
                inotify_queue(instance, watch->wd, mask, name);
                queued = 1;
            }
        }
    }
    mutex_unlock(&inotify_lock);
    if (queued) descriptor_ready_notify();
}

void inotify_invalidate_node(vfs_node_t *node) {
    inotify_instance_t *instance;
    int i;
    int j;
    vfs_node_t *watched;

    if (!node) return;
    mutex_lock(&inotify_lock);
    for (i = 0; i < inotify_capacity; i++) {
        instance = &inotify_instances[i];
        if (!instance->in_use) continue;
        for (j = 0; j < instance->watch_count; j++) {
            if (instance->watches[j].node != node) continue;
            watched = instance->watches[j].node;
            inotify_queue(instance, instance->watches[j].wd,
                          INOTIFY_IGNORED, NULL);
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

    if (!mount) return;
    m = (vfs_mount_t *)mount;
    mutex_lock(&inotify_lock);
    for (i = 0; i < inotify_capacity; i++) {
        instance = &inotify_instances[i];
        if (!instance->in_use) continue;
        for (j = 0; j < instance->watch_count; j++) {
            watched = instance->watches[j].node;
            if (!watched || vfs_get_mount_for_node(watched) != m) continue;
            inotify_queue(instance, instance->watches[j].wd,
                          INOTIFY_IGNORED, NULL);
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
