#include "task_priv.h"

typedef struct fd_table_head {
    int refs;
    int capacity;
    struct fd_table_head *retired;
    uint64_t retire_epoch;
    uint64_t oldest_reader;
} fd_table_head_t;

typedef struct {
    int id;
    uint32_t status;
    uint64_t offset;
    size_t refs;
} fd_pos_t;

spinlock_t task_fd_array_lock = {0};
static spinlock_t fd_pos_lock = {0};
static mutex_t fd_shared_lock;
static mutex_t fd_io_locks[32];
static task_fd_io_link_t *fd_io_active[32];
static fd_pos_t *fd_pos;
static int fd_pos_count;
static int fd_pos_capacity;
static int fd_pos_seq = 1;
static uint64_t fd_identity;
static uint64_t fd_epoch = 1;

static fd_table_head_t *fd_head(task_fd_t *fds) {
    return (fd_table_head_t *)fds - 1;
}

static task_fd_t *fd_table_alloc(int cap) {
    fd_table_head_t *head;

    head = (fd_table_head_t *)kmalloc(sizeof(*head) +
                                      (uint64_t)cap * sizeof(task_fd_t));
    if (!head) return NULL;
    head->refs = 1;
    head->capacity = cap;
    head->retired = NULL;
    head->retire_epoch = 0;
    head->oldest_reader = 0;
    memset(head + 1, 0, (uint64_t)cap * sizeof(task_fd_t));
    return (task_fd_t *)(head + 1);
}

static void fd_table_free(task_fd_t *fds) {
    fd_table_head_t *head;
    fd_table_head_t *next;

    for (head = fd_head(fds); head; head = next) {
        next = head->retired;
        kfree(head);
    }
}

void task_fd_read_enter(task_t *task) {
    uint64_t epoch;

    if (!task->fd_epoch_tracking) return;
    epoch = __atomic_load_n(&fd_epoch, __ATOMIC_ACQUIRE);
    __atomic_store_n(&task->fd_reader_epoch, epoch, __ATOMIC_SEQ_CST);
}

void task_fd_read_leave(task_t *task) {
    task_fd_t *fds;
    task_t *peer;
    fd_table_head_t **link;
    fd_table_head_t *retired;
    uint64_t oldest;
    uint64_t epoch;
    uint64_t leaving;

    if (!task->fd_epoch_tracking) return;
    fds = __atomic_load_n(&task->fds, __ATOMIC_ACQUIRE);
    leaving = __atomic_load_n(&task->fd_reader_epoch, __ATOMIC_RELAXED);
    if (!fds || !__atomic_load_n(&fd_head(fds)->retired, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&task->fd_reader_epoch, 0, __ATOMIC_RELEASE);
        return;
    }
    oldest = __atomic_load_n(&fd_head(fds)->oldest_reader, __ATOMIC_ACQUIRE);
    if (oldest && leaving > oldest) {
        __atomic_store_n(&task->fd_reader_epoch, 0, __ATOMIC_RELEASE);
        return;
    }
    retired = NULL;
    spin_lock(&task_fd_array_lock);
    lock_scheduler();
    __atomic_store_n(&task->fd_reader_epoch, 0, __ATOMIC_RELEASE);
    fds = task->fds;
    if (fds && fd_head(fds)->retired) {
        oldest = UINT64_MAX;
        for (peer = all_tasks_head; peer && task_ptr_valid(peer);
             peer = peer->all_next) {
            if (peer->fds != fds) continue;
            epoch = __atomic_load_n(&peer->fd_reader_epoch, __ATOMIC_ACQUIRE);
            if (epoch && epoch < oldest) oldest = epoch;
        }
        link = &fd_head(fds)->retired;
        while (*link && (*link)->retire_epoch > oldest) link = &(*link)->retired;
        retired = *link;
        __atomic_store_n(link, NULL, __ATOMIC_RELEASE);
        __atomic_store_n(&fd_head(fds)->oldest_reader,
                         fd_head(fds)->retired ? oldest : 0, __ATOMIC_RELEASE);
    }
    unlock_scheduler();
    spin_unlock(&task_fd_array_lock);
    if (retired) fd_table_free((task_fd_t *)(retired + 1));
}

static void fd_table_replace_locked(task_t *task, task_fd_t *old_fds,
                                    task_fd_t *new_fds, int cap) {
    task_t *t;

    if (fd_head(old_fds)->refs <= 1) {
        task->fds = new_fds;
        task->fds_capacity = cap;
        return;
    }
    lock_scheduler();
    for (t = all_tasks_head; t && task_ptr_valid(t); t = t->all_next) {
        if (t->fds != old_fds) continue;
        t->fds = new_fds;
        t->fds_capacity = cap;
    }
    unlock_scheduler();
}

void task_init_fds(task_t *task) {
    uint64_t identity;

    if (!task) return;
    task->fds = fd_table_alloc(TASK_INIT_FDS);
    if (!task->fds) {
        task->fds_capacity = 0;
        return;
    }
    task->fds_capacity = TASK_INIT_FDS;
    identity = __atomic_fetch_add(&fd_identity, 3, __ATOMIC_RELAXED);
    task->fds[0].identity = identity + 1;
    task->fds[0].in_use = 1;
    task->fds[0].type = FD_TYPE_STDIN;
    task->fds[0].ref_count = 1;
    task->fds[1].identity = identity + 2;
    task->fds[1].in_use = 1;
    task->fds[1].type = FD_TYPE_STDOUT;
    task->fds[1].ref_count = 1;
    task->fds[1].flags = VFS_O_WRONLY;
    task->fds[2].identity = identity + 3;
    task->fds[2].in_use = 1;
    task->fds[2].type = FD_TYPE_STDERR;
    task->fds[2].ref_count = 1;
    task->fds[2].flags = VFS_O_WRONLY;
}

int task_fd_lock(task_t *task) {
    task_fd_t *fds;

    if (!task) return 0;
    fds = __atomic_load_n(&task->fds, __ATOMIC_ACQUIRE);
    if (!fds || __atomic_load_n(&fd_head(fds)->refs, __ATOMIC_RELAXED) <= 1)
        return 0;
    mutex_lock(&fd_shared_lock);
    return 1;
}

int task_fd_lock_foreign(task_t *task) {
    if (!epoll_has_inherited_instances()) return task_fd_lock(task);
    mutex_lock(&fd_shared_lock);
    return 1;
}

void task_fd_unlock(int locked) {
    if (locked) mutex_unlock(&fd_shared_lock);
}

static task_fd_t *fd_table_dup(task_t *parent, int *cap_out) {
    task_fd_t *fds;
    task_fd_t *src;
    int locked;
    int cap;
    int count;
    int i;

    locked = task_fd_lock(parent);
    cap = parent->fds_capacity;
    if (cap < TASK_INIT_FDS) cap = TASK_INIT_FDS;
    fds = fd_table_alloc(cap);
    if (!fds) {
        task_fd_unlock(locked);
        return NULL;
    }
    spin_lock(&task_fd_array_lock);
    src = parent->fds;
    count = src ? parent->fds_capacity : 0;
    if (count > cap) count = cap;
    if (count) memcpy(fds, src, (uint64_t)count * sizeof(task_fd_t));
    spin_unlock(&task_fd_array_lock);
    for (i = 0; i < count; i++) {
        if (!fds[i].in_use) {
            memset(&fds[i], 0, sizeof(fds[i]));
            continue;
        }
        if (task_fd_position_share(&src[i], &fds[i]) < 0) {
            while (i > 0) {
                i--;
                if (fds[i].in_use) task_fd_position_release(&fds[i]);
            }
            fd_table_free(fds);
            task_fd_unlock(locked);
            return NULL;
        }
    }
    for (i = 0; i < count; i++) {
        if (!fds[i].in_use) continue;
        if (fds[i].type == FD_TYPE_FILE && fds[i].node)
            vfs_open((vfs_node_t *)fds[i].node, 0);
        if (fds[i].type == FD_TYPE_PATH) vfs_pin(fds[i].node);
        if (FD_TYPE_IS_PTY(fds[i].type))
            pty_retain_endpoint((int)(uintptr_t)fds[i].private_data);
        if (FD_TYPE_IS_PIPE(fds[i].type) && fds[i].private_data)
            pipe_retain_reference((pipe_t *)fds[i].private_data, fds[i].type);
        if (fds[i].type == FD_TYPE_SOCKET) socket_retain_task_fd(&fds[i]);
        if (event_descriptor_is_entry(&fds[i])) event_descriptor_retain(&fds[i], 1);
    }
    task_fd_unlock(locked);
    *cap_out = cap;
    return fds;
}

int task_fd_copy(task_t *child, task_t *parent) {
    child->fds = fd_table_dup(parent, &child->fds_capacity);
    return child->fds ? 0 : -1;
}

int task_fd_unshare(task_t *task) {
    task_fd_t *fds;
    task_fd_t *old;
    int old_cap;
    int refs;
    int cap;

    spin_lock(&task_fd_array_lock);
    old = task->fds;
    if (old && fd_head(old)->refs > 1) fd_head(old)->refs++;
    else old = NULL;
    spin_unlock(&task_fd_array_lock);
    if (!old) return 0;
    fds = fd_table_dup(task, &cap);
    spin_lock(&task_fd_array_lock);
    old = task->fds;
    old_cap = task->fds_capacity;
    refs = fd_head(old)->refs -= fds ? 2 : 1;
    if (fds) {
        __atomic_store_n(&fd_head(old)->oldest_reader, 0, __ATOMIC_RELEASE);
        task->fds = fds;
        task->fds_capacity = cap;
    }
    spin_unlock(&task_fd_array_lock);
    if (!fds) return -1;
    if (refs) return 0;
    fd_head(old)->refs = 1;
    task->fds = old;
    task->fds_capacity = old_cap;
    socket_close_task(task);
    task_fd_close_all(task);
    spin_lock(&task_fd_array_lock);
    task->fds = fds;
    task->fds_capacity = cap;
    spin_unlock(&task_fd_array_lock);
    fd_table_free(old);
    return 0;
}

void task_fd_share(task_t *child, task_t *parent) {
    child->fds = parent->fds;
    child->fds_capacity = parent->fds_capacity;
    if (child->fds) {
        if (!parent->fd_epoch_tracking) {
            parent->fd_epoch_tracking = 1;
            if (parent->syscall_frame) task_fd_read_enter(parent);
        }
        child->fd_epoch_tracking = 1;
        fd_head(child->fds)->refs++;
    }
}

void task_fd_detach(task_t *task) {
    if (!task) return;
    spin_lock(&task_fd_array_lock);
    if (task->fds && fd_head(task->fds)->refs > 1) {
        fd_head(task->fds)->refs--;
        __atomic_store_n(&fd_head(task->fds)->oldest_reader, 0, __ATOMIC_RELEASE);
        task->fds = NULL;
        task->fds_capacity = 0;
    }
    spin_unlock(&task_fd_array_lock);
}

void task_fd_free_table(task_t *task) {
    task_fd_t *fds;

    if (!task) return;
    spin_lock(&task_fd_array_lock);
    fds = task->fds;
    task->fds = NULL;
    task->fds_capacity = 0;
    spin_unlock(&task_fd_array_lock);
    if (fds) fd_table_free(fds);
}

static int task_fd_allocate(task_t *task, int start, int publish) {
    int i;
    unsigned long limit;

    if (!task || start < 0) return -1;
    limit = task_rlimit_get(task, 7, 0);
    if ((unsigned long)start >= limit) return -1;
    for (;;) {
        spin_lock(&task_fd_array_lock);
        for (i = start; task->fds && i < task->fds_capacity &&
             (unsigned long)i < limit; i++) {
            if (task->fds[i].identity || task->fds[i].in_use) continue;
            memset(&task->fds[i], 0, sizeof(task_fd_t));
            task->fds[i].identity = __atomic_add_fetch(&fd_identity, 1,
                                                       __ATOMIC_RELAXED);
            task->fds[i].in_use = publish;
            task->fds[i].ref_count = 1;
            spin_unlock(&task_fd_array_lock);
            return i;
        }
        i = task->fds_capacity;
        spin_unlock(&task_fd_array_lock);
        if ((unsigned long)i >= limit ||
            task_fd_ensure_capacity(task, start > i ? start : i) != 0)
            return -1;
    }
}

int task_fd_alloc(task_t *task, int start) {
    return task_fd_allocate(task, start, 1);
}

int task_fd_reserve(task_t *task) {
    return task_fd_allocate(task, 0, 0);
}

void task_fd_install_file(task_t *task, int fd, void *node, uint64_t flags,
                          uint64_t offset) {
    task_fd_t *entry;

    spin_lock(&task_fd_array_lock);
    entry = &task->fds[fd];
    entry->type = flags & VFS_O_PATH ? FD_TYPE_PATH : FD_TYPE_FILE;
    entry->node = node;
    entry->flags = flags;
    entry->offset = offset;
    __atomic_store_n(&entry->in_use, 1, __ATOMIC_RELEASE);
    spin_unlock(&task_fd_array_lock);
}

int task_fd_ensure_capacity(task_t *task, int min_fd) {
    task_fd_t *new_fds;
    task_fd_t *old_fds;
    unsigned long limit;
    int old_cap;
    int new_cap;

    if (!task || !task->fds) return -1;
    if (min_fd < 0) return -1;
    limit = task_rlimit_get(task, 7, 0);
    if (limit > 0x7FFFFFFFUL) limit = 0x7FFFFFFFUL;
    if ((unsigned long)min_fd >= limit) return -1;
    for (;;) {
        old_fds = task->fds;
        old_cap = task->fds_capacity;
        if (!old_fds) return -1;
        if (min_fd < old_cap) return 0;
        new_cap = old_cap;
        if (new_cap < TASK_INIT_FDS) new_cap = TASK_INIT_FDS;
        while (new_cap <= min_fd) {
            if ((unsigned long)new_cap >= limit) return -1;
            if (new_cap > 0x3FFFFFFF)
                new_cap = min_fd + 1;
            else
                new_cap *= 2;
            if ((unsigned long)new_cap > limit) new_cap = (int)limit;
        }
        new_fds = fd_table_alloc(new_cap);
        if (!new_fds) return -1;
        spin_lock(&task_fd_array_lock);
        if (task->fds == old_fds && task->fds_capacity == old_cap) break;
        spin_unlock(&task_fd_array_lock);
        fd_table_free(new_fds);
    }
    memcpy(new_fds, old_fds, (uint64_t)old_cap * sizeof(task_fd_t));
    fd_head(new_fds)->refs = fd_head(old_fds)->refs;
    if (fd_head(old_fds)->refs > 1)
        fd_head(new_fds)->retired = fd_head(old_fds);
    fd_table_replace_locked(task, old_fds, new_fds, new_cap);
    if (fd_head(new_fds)->retired) {
        fd_head(old_fds)->retire_epoch =
            __atomic_add_fetch(&fd_epoch, 1, __ATOMIC_RELEASE);
        old_fds = NULL;
    }
    spin_unlock(&task_fd_array_lock);
    if (old_fds) fd_table_free(old_fds);
    return 0;
}

void task_fd_reclaim_unused(task_t *task) {
    task_fd_t *new_fds;
    task_fd_t *old_fds;
    int new_cap;
    int rounded_cap;
    int i;

    if (!task || !task->fds) return;
    if (fd_head(task->fds)->refs > 1) return;
    if (task->fds_capacity <= TASK_INIT_FDS * 4) return;
    new_cap = TASK_INIT_FDS;
    for (i = task->fds_capacity - 1; i >= TASK_INIT_FDS; i--) {
        if (task->fds[i].in_use || task->fds[i].identity) {
            new_cap = i + 1;
            break;
        }
    }
    if (new_cap >= task->fds_capacity) return;
    if (new_cap > task->fds_capacity / 2) return;
    rounded_cap = TASK_INIT_FDS;
    while (rounded_cap < new_cap) {
        rounded_cap *= 2;
    }
    new_cap = rounded_cap;
    if (new_cap >= task->fds_capacity) return;
    new_fds = fd_table_alloc(new_cap);
    if (!new_fds) return;
    spin_lock(&task_fd_array_lock);
    old_fds = task->fds;
    if (fd_head(old_fds)->refs > 1) {
        spin_unlock(&task_fd_array_lock);
        fd_table_free(new_fds);
        return;
    }
    memcpy(new_fds, old_fds, (uint64_t)new_cap * sizeof(task_fd_t));
    task->fds = new_fds;
    task->fds_capacity = new_cap;
    spin_unlock(&task_fd_array_lock);
    fd_table_free(old_fds);
}

void task_fd_free(task_t *task, int fd) {
    spin_lock(&task_fd_array_lock);
    if (task && task->fds && fd >= 0 && fd < task->fds_capacity)
        memset(&task->fds[fd], 0, sizeof(task_fd_t));
    spin_unlock(&task_fd_array_lock);
    task_fd_reclaim_unused(task);
}

task_fd_t *task_fd_get(task_t *task, int fd) {
    task_fd_t *fds;

    if (!task || fd < 0) return NULL;
    fds = __atomic_load_n(&task->fds, __ATOMIC_ACQUIRE);
    if (!fds || fd >= fd_head(fds)->capacity ||
        !__atomic_load_n(&fds[fd].in_use, __ATOMIC_ACQUIRE)) return NULL;
    return &fds[fd];
}

int task_fd_lookup_identity(uint64_t identity, pid_t owner, int fd,
                            task_fd_t *entry) {
    task_t *peer;
    int i;
    int found;

    found = 0;
    spin_lock(&task_fd_array_lock);
    lock_scheduler();
    peer = task_find(owner);
    if (peer && peer->fds && fd >= 0 && fd < peer->fds_capacity &&
        peer->fds[fd].in_use && peer->fds[fd].identity == identity) {
        *entry = peer->fds[fd];
        found = 1;
    }
    for (peer = all_tasks_head; peer && task_ptr_valid(peer) && !found;
         peer = peer->all_next) {
        if (!peer->fds || peer == current_task) continue;
        for (i = 0; i < peer->fds_capacity; i++) {
            if (!peer->fds[i].in_use || peer->fds[i].identity != identity)
                continue;
            *entry = peer->fds[i];
            found = 1;
            break;
        }
    }
    unlock_scheduler();
    spin_unlock(&task_fd_array_lock);
    return found;
}

static task_fd_t *fd_position_descriptor_locked(task_fd_t *fd) {
    task_fd_t *fds;
    task_fd_t *entry;
    fd_table_head_t *head;
    uintptr_t offset;
    size_t index;

    if (!fd || !current_task || !current_task->fds) return fd;
    fds = current_task->fds;
    head = fd_head(fds);
    if ((uintptr_t)fd - (uintptr_t)fds <
        (size_t)head->capacity * sizeof(*fd)) return fd;
    for (head = head->retired; head; head = head->retired) {
        offset = (uintptr_t)fd - (uintptr_t)(head + 1);
        if (offset >= (size_t)head->capacity * sizeof(*fd)) continue;
        index = offset / sizeof(*fd);
        if (index >= (size_t)fd_head(fds)->capacity) return NULL;
        entry = &fds[index];
        return entry->identity == fd->identity ? entry : NULL;
    }
    return fd;
}

static uint64_t fd_io_identity(const task_fd_t *fd) {
    vfs_node_t *node;
    uint32_t type;

    if (!fd || fd->type != FD_TYPE_FILE || !fd->node) return 0;
    node = fd->node;
    type = VFS_GET_TYPE(node->flags);
    return type == VFS_FILE || type == VFS_DIRECTORY ? fd->identity : 0;
}

static unsigned int fd_io_bucket(uint64_t identity) {
    identity ^= identity >> 21;
    identity ^= identity >> 7;
    return identity % (sizeof(fd_io_locks) / sizeof(*fd_io_locks));
}

static task_fd_io_link_t *fd_io_conflict(unsigned int bucket, uint64_t identity,
                                        task_t *task, const task_fd_io_t *request) {
    task_fd_io_link_t *link;

    for (link = fd_io_active[bucket]; link; link = link->next) {
        if (link->identity == identity && link->io->owner != task &&
            (!request->end || !link->io->end ||
             (request->start < link->io->end && link->io->start < request->end)))
            break;
    }
    return link;
}

static void fd_io_claim(task_fd_io_t *io, uint64_t first, uint64_t second) {
    task_fd_io_link_t *link;
    task_t *task;
    uint64_t swap;
    unsigned int bucket[2];
    int i;

    task = current_task;
    if (!task || (!first && !second)) return;
    if (!first || (second && fd_io_bucket(first) > fd_io_bucket(second))) {
        swap = first;
        first = second;
        second = swap;
    }
    if (second == first) second = 0;
    bucket[0] = fd_io_bucket(first);
    bucket[1] = second ? fd_io_bucket(second) : bucket[0];
    for (;;) {
        mutex_lock(&fd_io_locks[bucket[0]]);
        if (bucket[1] != bucket[0]) mutex_lock(&fd_io_locks[bucket[1]]);
        link = fd_io_conflict(bucket[0], first, task, io);
        if (!link && second) link = fd_io_conflict(bucket[1], second, task, io);
        if (link) {
            lock_scheduler();
            waitq_add(&link->io->waiters, task);
        } else {
            io->owner = task;
            io->links[0].identity = first;
            io->links[1].identity = second;
            for (i = 0; i < 2 && io->links[i].identity; i++) {
                link = &io->links[i];
                link->io = io;
                link->prev = &fd_io_active[bucket[i]];
                link->next = *link->prev;
                if (link->next) link->next->prev = &link->next;
                *link->prev = link;
            }
        }
        if (bucket[1] != bucket[0]) mutex_unlock(&fd_io_locks[bucket[1]]);
        mutex_unlock(&fd_io_locks[bucket[0]]);
        if (io->owner) return;
        unlock_scheduler();
        schedule();
        lock_scheduler();
        task_remove_wait_locked(task);
        unlock_scheduler();
    }
}

void task_fd_io_begin(task_fd_io_t *io, task_fd_t *first, task_fd_t *second) {
    uint64_t a;
    uint64_t b;
    task_t *task;
    int locked;

    task = current_task;
    if (!task || (!first && !second)) return;
    locked = task_fd_lock(task);
    if (task->fd_epoch_tracking) {
        spin_lock(&task_fd_array_lock);
        first = fd_position_descriptor_locked(first);
        second = fd_position_descriptor_locked(second);
    }
    a = fd_io_identity(first);
    b = fd_io_identity(second);
    if (task->fd_epoch_tracking) spin_unlock(&task_fd_array_lock);
    task_fd_unlock(locked);
    fd_io_claim(io, a, b);
}

void task_fd_io_begin_node(task_fd_io_t *io, vfs_node_t *node) {
    if (node && VFS_GET_TYPE(node->flags) == VFS_FILE)
        fd_io_claim(io, (uint64_t)(uintptr_t)node, 0);
}

void task_fd_io_begin_node_access(task_fd_io_t *io, vfs_node_t *node) {
    if (node && VFS_GET_TYPE(node->flags) == VFS_FILE)
        fd_io_claim(io, (uint64_t)(uintptr_t)node | 1, 0);
}

void task_fd_io_begin_node_range(task_fd_io_t *io, vfs_node_t *node,
                                 uint64_t start, uint64_t end) {
    io->start = start;
    io->end = end;
    fd_io_claim(io, (uint64_t)(uintptr_t)node, (uint64_t)(uintptr_t)node | 1);
}

void task_fd_io_end(task_fd_io_t *io) {
    task_fd_io_link_t *link;
    unsigned int first;
    unsigned int second;
    int i;

    if (!io->owner) return;
    first = fd_io_bucket(io->links[0].identity);
    second = io->links[1].identity ? fd_io_bucket(io->links[1].identity) : first;
    mutex_lock(&fd_io_locks[first]);
    if (second != first) mutex_lock(&fd_io_locks[second]);
    for (i = 0; i < 2 && io->links[i].identity; i++) {
        link = &io->links[i];
        *link->prev = link->next;
        if (link->next) link->next->prev = link->prev;
    }
    io->owner = NULL;
    if (io->waiters.head) waitq_wake_all(&io->waiters);
    if (second != first) mutex_unlock(&fd_io_locks[second]);
    mutex_unlock(&fd_io_locks[first]);
}

static int fd_pos_find(int id) {
    int low;
    int high;
    int mid;

    low = 0;
    high = fd_pos_count;
    while (low < high) {
        mid = (low + high) / 2;
        if (fd_pos[mid].id < id) low = mid + 1;
        else high = mid;
    }
    return low;
}

static fd_pos_t *fd_pos_lookup(int id) {
    int i;

    i = fd_pos_find(id);
    return i < fd_pos_count && fd_pos[i].id == id ? &fd_pos[i] : NULL;
}

static int fd_pos_group(task_fd_t *source) {
    fd_pos_t *grown;
    fd_pos_t *old;
    int capacity;
    int id;
    int i;

    for (;;) {
        spin_lock(&fd_pos_lock);
        if (source->ref_count > 1) {
            id = source->ref_count;
            fd_pos[fd_pos_find(id)].refs++;
            spin_unlock(&fd_pos_lock);
            return id;
        }
        if (fd_pos_count < fd_pos_capacity) break;
        capacity = fd_pos_capacity;
        spin_unlock(&fd_pos_lock);
        grown = (fd_pos_t *)kmalloc((uint64_t)(capacity ? capacity * 2 : 4) *
                                    sizeof(fd_pos_t));
        if (!grown) return -KERR_ENOMEM;
        spin_lock(&fd_pos_lock);
        if (fd_pos_capacity == capacity) {
            if (fd_pos_count)
                memcpy(grown, fd_pos, (uint64_t)fd_pos_count * sizeof(fd_pos_t));
            old = fd_pos;
            fd_pos = grown;
            grown = old;
            fd_pos_capacity = capacity ? capacity * 2 : 4;
        }
        spin_unlock(&fd_pos_lock);
        if (grown) kfree(grown);
    }
    do {
        fd_pos_seq = fd_pos_seq < 0x7FFFFFFF ? fd_pos_seq + 1 : 2;
    } while (fd_pos_lookup(fd_pos_seq));
    i = fd_pos_find(fd_pos_seq);
    memmove(&fd_pos[i + 1], &fd_pos[i],
            (uint64_t)(fd_pos_count - i) * sizeof(fd_pos_t));
    fd_pos[i].id = fd_pos_seq;
    fd_pos[i].offset = source->offset;
    fd_pos[i].refs = 2;
    fd_pos[i].status = source->flags & (VFS_O_APPEND | VFS_O_NONBLOCK);
    fd_pos_count++;
    source->ref_count = fd_pos_seq;
    id = fd_pos_seq;
    spin_unlock(&fd_pos_lock);
    return id;
}

uint64_t task_fd_status_flags(task_fd_t *fd) {
    fd_pos_t *entry;
    uint64_t flags;

    if (!fd) return 0;
    flags = fd->flags;
    if (fd->ref_count <= 1) return flags;
    spin_lock(&fd_pos_lock);
    entry = fd_pos_lookup(fd->ref_count);
    if (entry)
        flags = (flags & ~(uint64_t)(VFS_O_APPEND | VFS_O_NONBLOCK)) |
                entry->status;
    spin_unlock(&fd_pos_lock);
    return flags;
}

void task_fd_set_status_flags(task_fd_t *fd, uint64_t flags) {
    fd_pos_t *entry;

    flags &= VFS_O_APPEND | VFS_O_NONBLOCK;
    spin_lock(&fd_pos_lock);
    fd->flags = (fd->flags & ~(uint64_t)(VFS_O_APPEND | VFS_O_NONBLOCK)) | flags;
    if (fd->ref_count > 1) {
        entry = fd_pos_lookup(fd->ref_count);
        if (entry) entry->status = flags;
    }
    spin_unlock(&fd_pos_lock);
}

static uint64_t fd_position_raw(task_fd_t *fd) {
    fd_pos_t *entry;
    task_fd_t *current;
    uint64_t value;
    int group;
    task_fd_t *fds;
    int capacity;

    if (!fd) return 0;
    if (fd->type != FD_TYPE_FILE) return fd->offset;
    fds = current_task ? current_task->fds : NULL;
    capacity = fds ? fd_head(fds)->capacity : 0;
    if ((uintptr_t)fd - (uintptr_t)fds >= (size_t)capacity * sizeof(*fd)) {
        spin_lock(&task_fd_array_lock);
        current = fd_position_descriptor_locked(fd);
        if (current) fd = current;
        spin_unlock(&task_fd_array_lock);
    }
    value = fd->offset;
    group = fd->ref_count;
    if (group <= 1) return value;
    spin_lock(&fd_pos_lock);
    entry = fd_pos_lookup(group);
    if (entry) value = entry->offset;
    spin_unlock(&fd_pos_lock);
    return value;
}

int task_fd_position_share(task_fd_t *source, task_fd_t *copy) {
    int group;

    if (!source || !copy || source->type != copy->type ||
        (source->type != FD_TYPE_FILE && !FD_TYPE_IS_PIPE(source->type) &&
         !FD_TYPE_IS_PTY(source->type))) return 0;
    group = fd_pos_group(source);
    if (group < 0) return group;
    copy->ref_count = group;
    return 0;
}

int task_fd_position_release(task_fd_t *fd) {
    fd_pos_t *entry;
    fd_pos_t *empty;
    size_t index;

    if (fd->ref_count <= 1) return 1;
    empty = NULL;
    spin_lock(&fd_pos_lock);
    entry = fd_pos_lookup(fd->ref_count);
    if (entry && --entry->refs) {
        spin_unlock(&fd_pos_lock);
        return 0;
    }
    if (entry) {
        index = (size_t)(entry - fd_pos);
        fd_pos_count--;
        memmove(entry, entry + 1, (fd_pos_count - index) * sizeof(*entry));
        if (!fd_pos_count) {
            empty = fd_pos;
            fd_pos = NULL;
            fd_pos_capacity = 0;
        }
    }
    spin_unlock(&fd_pos_lock);
    if (empty) kfree(empty);
    return 1;
}

uint64_t task_fd_position_get(task_fd_t *fd) {
    return fd_position_raw(fd) & ~TASK_FD_POSITION_EOF;
}

void task_fd_position_set(task_fd_t *fd, uint64_t value) {
    fd_pos_t *entry;
    task_fd_t *current;
    int group;
    task_fd_t *fds;

    if (!fd) return;
    if (fd->type != FD_TYPE_FILE) {
        fd->offset = value;
        return;
    }
    fds = current_task ? current_task->fds : NULL;
    if (fds && (__atomic_load_n(&fd_head(fds)->refs, __ATOMIC_RELAXED) > 1 ||
                __atomic_load_n(&fd_head(fds)->retired, __ATOMIC_ACQUIRE))) {
        spin_lock(&task_fd_array_lock);
        current = fd_position_descriptor_locked(fd);
        if (current) fd = current;
        fd->offset = value;
        spin_unlock(&task_fd_array_lock);
    } else {
        fd->offset = value;
    }
    group = fd->ref_count;
    if (group <= 1) return;
    spin_lock(&fd_pos_lock);
    entry = fd_pos_lookup(group);
    if (entry) entry->offset = value;
    spin_unlock(&fd_pos_lock);
}

void task_fd_position_add(task_fd_t *fd, uint64_t value) {
    task_fd_position_set(fd, task_fd_position_get(fd) + value);
}

int task_fd_position_is_eof(task_fd_t *fd) {
    return (fd_position_raw(fd) & TASK_FD_POSITION_EOF) != 0;
}

void task_fd_position_mark_eof(task_fd_t *fd) {
    if (!fd) return;
    task_fd_position_set(fd, task_fd_position_get(fd) |
                         TASK_FD_POSITION_EOF);
}

void task_fd_close_all(task_t *task) {
    int i;
    int endpoint;
    int locked;
    int last;
    task_fd_t *tfd;
    pipe_t *p;
    
    if (!task || !task->fds) return;
    locked = task_fd_lock_foreign(task);
    for (i = 0; i < task->fds_capacity; i++) {
        tfd = &task->fds[i];
        if (!tfd->in_use) continue;
        last = task_fd_position_release(tfd);
        if (event_descriptor_is_entry(tfd)) {
            event_descriptor_release(tfd);
        } else if (FD_TYPE_IS_PIPE(tfd->type)) {
            p = (pipe_t *)tfd->private_data;
            pipe_release_reference(p, tfd->type);
        } else if (FD_TYPE_IS_PTY(tfd->type)) {
            endpoint = (int)(uintptr_t)tfd->private_data;
            if (tfd->type == FD_TYPE_PTY_MASTER)
                pty_close_master(endpoint);
            else
                pty_close_slave(endpoint);
        } else if (tfd->type == FD_TYPE_PATH) {
            vfs_unpin(tfd->node);
        } else if (tfd->type == FD_TYPE_FILE && tfd->node) {
            if (last) file_flock_release(tfd->identity, tfd->node);
            vfs_close((vfs_node_t *)tfd->node);
        }
        tfd->in_use = 0;
        tfd->ref_count = 0;
        tfd->node = NULL;
        tfd->offset = 0;
        tfd->flags = 0;
        tfd->private_data = NULL;
    }
    task_fd_unlock(locked);
}

void task_fd_close_cloexec(task_t *task) {
    int i;
    int last;
    task_fd_t *tfd;
    pipe_t *p;
    int endpoint;
    int locked;

    if (!task) return;
    locked = task_fd_lock_foreign(task);
    socket_close_cloexec(task);
    if (!task->fds) {
        task_fd_unlock(locked);
        return;
    }
    for (i = 0; i < task->fds_capacity; i++) {
        tfd = &task->fds[i];
        if (!tfd->in_use) continue;
        if (!(tfd->flags & VFS_O_CLOEXEC)) continue;
        last = task_fd_position_release(tfd);
        if (event_descriptor_is_entry(tfd)) {
            event_descriptor_release(tfd);
        } else if (FD_TYPE_IS_PIPE(tfd->type)) {
            p = (pipe_t *)tfd->private_data;
            pipe_release_reference(p, tfd->type);
        } else if (FD_TYPE_IS_PTY(tfd->type)) {
            endpoint = (int)(uintptr_t)tfd->private_data;
            if (tfd->type == FD_TYPE_PTY_MASTER)
                pty_close_master(endpoint);
            else
                pty_close_slave(endpoint);
        } else if (tfd->type == FD_TYPE_PATH) {
            vfs_unpin(tfd->node);
        } else if (tfd->type == FD_TYPE_FILE && tfd->node) {
            file_locks_release_process_node(task->thread ? task->ppid : task->pid,
                                            tfd->node);
            if (last) file_flock_release(tfd->identity, tfd->node);
            vfs_close((vfs_node_t *)tfd->node);
        }
        tfd->in_use = 0;
        tfd->ref_count = 0;
        tfd->node = NULL;
        tfd->offset = 0;
        tfd->flags = 0;
        tfd->private_data = NULL;
    }
    task_fd_reclaim_unused(task);
    task_fd_unlock(locked);
}
