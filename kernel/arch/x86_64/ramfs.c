#include <lebirun/ramfs.h>
#include <lebirun/vfs.h>
#include <lebirun/timekeeping.h>
#include <lebirun/common.h>
#include <lebirun/mem_map.h>
#include <lebirun/idt.h>
#include <lebirun/task.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

extern task_t *current_task;

#define RAMFS_NODE_FILE    0
#define RAMFS_NODE_DIR     1
#define RAMFS_NODE_SYMLINK 2
#define RAMFS_NODE_FIFO    3
#define RAMFS_NODE_SOCKET  4

#define RAMFS_SEAL_SEAL 0x0001u
#define RAMFS_SEAL_SHRINK 0x0002u
#define RAMFS_SEAL_GROW 0x0004u
#define RAMFS_SEAL_WRITE 0x0008u
#define RAMFS_SEAL_FUTURE_WRITE 0x0010u
#define RAMFS_SEAL_ALL 0x001Fu

typedef struct {
    uint64_t index;
    uint64_t phys;
} ramfs_page_t;

typedef struct ramfs_pages {
    size_t count;
    size_t capacity;
    size_t head;
    ramfs_page_t entries[];
} ramfs_pages_t;

static ramfs_node_t *ramfs_root = NULL;
static vfs_node_t *ramfs_vfs_root = NULL;
static dirent_t ramfs_dirent;
static ramfs_node_t *ramfs_dir_cursor_parent;
static ramfs_node_t *ramfs_dir_cursor_child;
static uint64_t ramfs_dir_cursor_index;
static uint64_t ramfs_next_inode = 1;

static ramfs_stats_t ramfs_stats;
static int ramfs_stats_initialized = 0;

static uint64_t ramfs_vfs_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer);
static uint64_t ramfs_vfs_write(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer);
static void ramfs_vfs_open(vfs_node_t *node, uint64_t flags);
static void ramfs_vfs_close(vfs_node_t *node);
static int ramfs_vfs_truncate(vfs_node_t *node, uint64_t length);
static int ramfs_vfs_seek_sparse(vfs_node_t *node, uint64_t *offset, int whence);
static int ramfs_vfs_chmod(vfs_node_t *node, uint64_t mode);
static int ramfs_vfs_chown(vfs_node_t *node, uint64_t uid, uint64_t gid);
static dirent_t *ramfs_vfs_readdir(vfs_node_t *node, uint64_t index);
static vfs_node_t *ramfs_vfs_finddir(vfs_node_t *node, const char *name);
static int ramfs_vfs_create(vfs_node_t *parent, const char *name, uint64_t flags);
static int ramfs_vfs_unlink(vfs_node_t *parent, const char *name);
static int ramfs_vfs_mkdir(vfs_node_t *parent, const char *name, uint64_t perms);
static int ramfs_vfs_rename(vfs_node_t *old_parent, const char *old_name, 
                            vfs_node_t *new_parent, const char *new_name, unsigned int flags);
static void ramfs_setup_vfs_file_callbacks(vfs_node_t *vn);
static void ramfs_setup_vfs_dir_callbacks(vfs_node_t *vn);
static uint64_t tmpfs_bytes;

uint64_t ramfs_tmpfs_bytes(void) {
    return __atomic_load_n(&tmpfs_bytes, __ATOMIC_RELAXED);
}

static int ramfs_limits_fits(ramfs_limits_t *lim, uint64_t bytes,
                             uint64_t inodes);
static void ramfs_limits_add(ramfs_limits_t *lim, uint64_t bytes,
                             uint64_t inodes);
static void ramfs_limits_sub(ramfs_limits_t *lim, uint64_t bytes,
                             uint64_t inodes);
static void ramfs_drop_pages(ramfs_node_t *node, size_t first, size_t end);

static const vfs_node_ops_t ramfs_file_ops = {
    .set_times = ramfs_set_times_node,
    .truncate = ramfs_vfs_truncate,
    .seek_sparse = ramfs_vfs_seek_sparse,
    .chmod = ramfs_vfs_chmod,
    .chown = ramfs_vfs_chown
};

static const vfs_node_ops_t ramfs_dir_ops = {
    .set_times = ramfs_set_times_node,
    .create = ramfs_vfs_create,
    .unlink = ramfs_vfs_unlink,
    .mkdir = ramfs_vfs_mkdir,
    .rename = ramfs_vfs_rename,
    .chmod = ramfs_vfs_chmod,
    .chown = ramfs_vfs_chown
};

static void ramfs_init_stats(void) {
    uint64_t ram_kb;
    if (!ramfs_stats_initialized) {
        ram_kb = (uint64_t)pfa_get_usable_ram_kb();
        ramfs_stats.total_size = ram_kb * 1024;
        ramfs_stats.used_size = 0;
        ramfs_stats.file_count = 0;
        ramfs_stats.dir_count = 0;
        mutex_init(&ramfs_stats.global_lock);
        ramfs_stats_initialized = 1;
    }
}

uint64_t ramfs_get_time(void) {
    return timekeeping_realtime_ns() / 1000000000ULL;
}

static void ramfs_set_now(uint64_t *sec, uint32_t *nsec) {
    uint64_t now;

    now = timekeeping_realtime_ns();
    *sec = now / 1000000000ULL;
    *nsec = now % 1000000000ULL;
}

static inline void ramfs_lock(void) {
    if (!ramfs_stats_initialized) {
        ramfs_init_stats();
    }
    mutex_lock(&ramfs_stats.global_lock);
}

static inline void ramfs_unlock(void) {
    mutex_unlock(&ramfs_stats.global_lock);
}

static inline void ramfs_node_lock(ramfs_node_t *node) {
    if (node) mutex_lock(&node->lock);
}

static inline void ramfs_node_unlock(ramfs_node_t *node) {
    if (node) mutex_unlock(&node->lock);
}

static char *ramfs_strdup_name(const char *name, size_t len) {
    char *copy;

    if (!name || len == SIZE_MAX) return NULL;
    copy = (char *)kmalloc((uint64_t)len + 1);
    if (!copy) return NULL;
    memcpy(copy, name, len + 1);
    return copy;
}

static int ramfs_set_node_name(ramfs_node_t *node, const char *name) {
    char *copy;
    size_t len;

    if (!node || !name) return RAMFS_ERR_INVAL;
    len = strlen(name);
    copy = ramfs_strdup_name(name, len);
    if (!copy) return RAMFS_ERR_NOMEM;
    if (node->name) kfree(node->name);
    node->name = copy;
    node->name_len = len;
    return RAMFS_ERR_OK;
}

static void ramfs_free_node_name(ramfs_node_t *node) {
    if (node && node->name) {
        kfree(node->name);
        node->name = NULL;
        node->name_len = 0;
    }
}

static ramfs_node_t *ramfs_inode(ramfs_node_t *entry) {
    return entry && entry->link_target ? entry->link_target : entry;
}

static void ramfs_sync_inode(ramfs_node_t *inode) {
    ramfs_node_t *entry;
    vfs_node_t *vn;

    inode = ramfs_inode(inode);
    if (!inode) return;
    entry = inode;
    while (entry) {
        entry->length = inode->length;
        entry->permissions = inode->permissions;
        entry->uid = inode->uid;
        entry->gid = inode->gid;
        entry->atime = inode->atime;
        entry->atime_nsec = inode->atime_nsec;
        entry->mtime = inode->mtime;
        entry->mtime_nsec = inode->mtime_nsec;
        entry->ctime = inode->ctime;
        entry->ctime_nsec = inode->ctime_nsec;
        vn = entry->vfs_node;
        if (vn) {
            vn->length = inode->length;
            vn->mask = inode->permissions;
            vn->uid = inode->uid;
            vn->gid = inode->gid;
            vn->atime = inode->atime;
            vn->atime_nsec = inode->atime_nsec;
            vn->mtime = inode->mtime;
            vn->mtime_nsec = inode->mtime_nsec;
            vn->ctime = inode->ctime;
            vn->ctime_nsec = inode->ctime_nsec;
            if (inode->vfs_node) vn->inode = inode->vfs_node->inode;
        }
        entry = entry->hardlinks;
    }
}

static void ramfs_destroy_entry_locked(ramfs_node_t *entry) {
    ramfs_node_t *inode;
    ramfs_node_t **link;
    vfs_node_t *vn;
    vfs_node_t *parent;

    if (ramfs_dir_cursor_parent == entry) ramfs_dir_cursor_parent = NULL;
    inode = entry->link_target;
    if (inode) {
        link = &inode->hardlinks;
        while (*link && *link != entry) link = &(*link)->hardlinks;
        if (*link) *link = entry->hardlinks;
    } else {
        if (entry->hardlinks) return;
        if (entry->pages) ramfs_drop_pages(entry, 0, entry->pages->count);
        if (entry->data_capacity) {
            ramfs_stats.used_size -= entry->data_capacity;
            ramfs_limits_sub(entry->limits, entry->data_capacity, 0);
        }
        kfree(entry->data);
    }
    vn = entry->vfs_node;
    parent = vn && (vn->flags & VFS_LINGER_PARENT) ? vn->parent : NULL;
    if (vn) {
        vn->private_data = NULL;
        vfs_node_release_name(vn);
        kfree(vn);
    }
    ramfs_free_node_name(entry);
    kfree(entry);
    if (inode && !inode->parent && !inode->hardlinks &&
        (!inode->vfs_node || !inode->vfs_node->ref_count))
        ramfs_destroy_entry_locked(inode);
    vfs_unpin(parent);
}

static void ramfs_dispose_removed_node_locked(ramfs_node_t *node) {
    vfs_node_t *vn;
    uint64_t refs;

    if (!node) return;
    vn = node->vfs_node;
    if (node->type == RAMFS_NODE_DIR) ramfs_stats.dir_count--;
    else ramfs_stats.file_count--;
    ramfs_limits_sub(node->limits, 0, 1);
    node->parent = NULL;
    node->next_sibling = NULL;
    refs = vn ? __atomic_load_n(&vn->ref_count, __ATOMIC_ACQUIRE) : 0;
    if (vn) {
        if (refs && vn->parent) {
            vfs_pin(vn->parent);
            __atomic_fetch_or(&vn->flags, VFS_EMBEDDED | VFS_UNLINKED | VFS_LINGER_PARENT,
                              __ATOMIC_RELEASE);
        } else {
            vn->parent = NULL;
            __atomic_fetch_or(&vn->flags, VFS_EMBEDDED | VFS_UNLINKED,
                              __ATOMIC_RELEASE);
        }
    }
    if (!refs) ramfs_destroy_entry_locked(node);
}

uint64_t ramfs_node_link_count(vfs_node_t *node) {
    ramfs_node_t *entry;
    uint64_t count;

    if (!node || node->read != ramfs_vfs_read) return 1;
    ramfs_lock();
    entry = ramfs_inode((ramfs_node_t *)node->private_data);
    count = 0;
    while (entry) {
        if (entry->parent) count++;
        entry = entry->hardlinks;
    }
    ramfs_unlock();
    return count;
}

static ramfs_node_t *ramfs_alloc_node(void) {
    ramfs_node_t *node;
    uint64_t now;
    uint32_t now_nsec;

    node = (ramfs_node_t *)kmalloc(sizeof(ramfs_node_t));
    if (!node) return NULL;
    memset(node, 0, sizeof(ramfs_node_t));
    mutex_init(&node->lock);
    
    ramfs_set_now(&now, &now_nsec);
    node->atime = now;
    node->atime_nsec = now_nsec;
    node->mtime = now;
    node->mtime_nsec = now_nsec;
    node->ctime = now;
    node->ctime_nsec = now_nsec;
    
    return node;
}

static vfs_node_t *ramfs_get_vfs_node(ramfs_node_t *rn, vfs_node_t *parent_vn) {
    vfs_node_t *vn;

    if (!rn) return NULL;
    if (rn->vfs_node) {
        rn->vfs_node->length = rn->length;
        rn->vfs_node->atime = rn->atime;
        rn->vfs_node->atime_nsec = rn->atime_nsec;
        rn->vfs_node->mtime = rn->mtime;
        rn->vfs_node->mtime_nsec = rn->mtime_nsec;
        rn->vfs_node->ctime = rn->ctime;
        rn->vfs_node->ctime_nsec = rn->ctime_nsec;
        if (parent_vn) rn->vfs_node->parent = parent_vn;
        return rn->vfs_node;
    }

    vn = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
    if (!vn) return NULL;
    memset(vn, 0, sizeof(vfs_node_t));

    if (rn->type == RAMFS_NODE_DIR) {
        vn->flags = VFS_DIRECTORY;
    } else if (rn->type == RAMFS_NODE_SYMLINK) {
        vn->flags = VFS_SYMLINK;
    } else if (rn->type == RAMFS_NODE_FIFO) {
        vn->flags = VFS_PIPE;
    } else if (rn->type == RAMFS_NODE_SOCKET) {
        vn->flags = VFS_SOCKET;
    } else {
        vn->flags = VFS_FILE;
    }
    if (vfs_node_set_name_n(vn, rn->name, rn->name_len) != 0) {
        kfree(vn);
        return NULL;
    }
    vn->inode = ramfs_next_inode++;
    vn->length = rn->length;
    vn->mask = rn->permissions;
    vn->uid = rn->uid;
    vn->gid = rn->gid;
    vn->atime = rn->atime;
    vn->atime_nsec = rn->atime_nsec;
    vn->mtime = rn->mtime;
    vn->mtime_nsec = rn->mtime_nsec;
    vn->ctime = rn->ctime;
    vn->ctime_nsec = rn->ctime_nsec;
    if (parent_vn) {
        vn->parent = parent_vn;
    } else if (rn->parent) {
        vn->parent = rn->parent->vfs_node;
    }
    vn->private_data = rn;

    if (rn->type == RAMFS_NODE_DIR) {
        ramfs_setup_vfs_dir_callbacks(vn);
    } else if (rn->type == RAMFS_NODE_SYMLINK) {
        vn->read = ramfs_vfs_read;
        vn->open = ramfs_vfs_open;
        vn->close = ramfs_vfs_close;
        vn->ops = &ramfs_file_ops;
    } else if (rn->type == RAMFS_NODE_FILE) {
        ramfs_setup_vfs_file_callbacks(vn);
    }

    rn->vfs_node = vn;
    ramfs_sync_inode(rn);
    return vn;
}

void ramfs_init(void) {
    ramfs_init_stats();
    
    ramfs_root = ramfs_alloc_node();
    if (!ramfs_root) {
        return;
    }
    
    if (ramfs_set_node_name(ramfs_root, "/") != RAMFS_ERR_OK) {
        kfree(ramfs_root);
        ramfs_root = NULL;
        return;
    }
    ramfs_root->type = 1;
    ramfs_root->permissions = 0755;
    ramfs_root->uid = 0;
    ramfs_root->gid = 0;
    ramfs_root->parent = NULL;
    ramfs_root->children = NULL;
    ramfs_root->next_sibling = NULL;
    
    ramfs_stats.dir_count = 1;
}

static ramfs_node_t *ramfs_find_child_length(ramfs_node_t *parent,
                                              const char *name,
                                              size_t length);

static ramfs_node_t *ramfs_find_child(ramfs_node_t *parent, const char *name) {
    if (!parent || !name) return NULL;
    return ramfs_find_child_length(parent, name, strlen(name));
}

static ramfs_node_t *ramfs_find_child_length(ramfs_node_t *parent,
                                              const char *name,
                                              size_t length) {
    ramfs_node_t *child;

    if (!parent || !name) return NULL;
    child = parent->children;
    while (child) {
        if (child->name && child->name_len == length &&
            memcmp(child->name, name, length) == 0)
            return child;
        child = child->next_sibling;
    }
    return NULL;
}

ramfs_node_t *ramfs_find_node(const char *path) {
    ramfs_node_t *current;
    ramfs_node_t *child;
    size_t length;

    if (!path || !ramfs_root) return NULL;
    
    while (*path == '/') path++;
    if (*path == '\0') return ramfs_root;
    
    current = ramfs_root;
    
    while (*path) {
        while (*path == '/') path++;
        if (*path == '\0') break;
        
        length = 0;
        while (path[length] && path[length] != '/') length++;
        
        if (length == 1 && path[0] == '.') {
            path += length;
            continue;
        }
        if (length == 2 && path[0] == '.' && path[1] == '.') {
            if (current->parent) current = current->parent;
            path += length;
            continue;
        }
        
        child = ramfs_find_child_length(current, path, length);
        if (!child) return NULL;
        current = child;
        path += length;
    }
    
    return current;
}

static ramfs_node_t *ramfs_find_parent(const char *path, char **storage,
                                        char **out_name) {
    size_t length;
    char *copy;
    char *last_slash;
    ramfs_node_t *parent;

    if (!path || !storage || !out_name) return NULL;
    *storage = NULL;
    *out_name = NULL;
    while (*path == '/') path++;
    if (*path == '\0') return NULL;
    length = strlen(path);
    copy = (char *)kmalloc(length + 1);
    if (!copy) return NULL;
    memcpy(copy, path, length + 1);
    last_slash = strrchr(copy, '/');
    if (!last_slash) {
        parent = ramfs_root;
        *out_name = copy;
    } else {
        *last_slash = '\0';
        *out_name = last_slash + 1;
        parent = copy[0] ? ramfs_find_node(copy) : ramfs_root;
    }
    if (!(*out_name)[0]) {
        kfree(copy);
        *out_name = NULL;
        return NULL;
    }
    *storage = copy;
    return parent;
}

static int ramfs_check_space(uint64_t size) {
    if (ramfs_stats.used_size > ramfs_stats.total_size) return 0;
    return size <= ramfs_stats.total_size - ramfs_stats.used_size;
}

static int ramfs_limits_fits(ramfs_limits_t *lim, uint64_t bytes,
                             uint64_t inodes) {
    if (!lim) return 1;
    if (inodes) {
        if (lim->used_inodes >= lim->max_inodes) return 0;
        if (lim->max_inodes - lim->used_inodes < inodes) return 0;
    }
    if (bytes) {
        if (lim->used_bytes > lim->max_bytes) return 0;
        if (bytes > lim->max_bytes - lim->used_bytes) return 0;
    }
    return 1;
}

static void ramfs_limits_add(ramfs_limits_t *lim, uint64_t bytes,
                             uint64_t inodes) {
    if (!lim) return;
    if (bytes > lim->max_bytes - lim->used_bytes) bytes = lim->max_bytes - lim->used_bytes;
    lim->used_bytes += bytes;
    __atomic_add_fetch(&tmpfs_bytes, bytes, __ATOMIC_RELAXED);
    lim->used_inodes += inodes;
    if (lim->used_inodes > lim->max_inodes) lim->used_inodes = lim->max_inodes;
}

static void ramfs_limits_sub(ramfs_limits_t *lim, uint64_t bytes,
                             uint64_t inodes) {
    if (!lim) return;
    if (bytes > lim->used_bytes) bytes = lim->used_bytes;
    lim->used_bytes -= bytes;
    __atomic_sub_fetch(&tmpfs_bytes, bytes, __ATOMIC_RELAXED);
    if (inodes >= lim->used_inodes) lim->used_inodes = 0;
    else lim->used_inodes -= inodes;
}

static uint64_t ramfs_parse_scaled(const char *s, uint64_t *value) {
    uint64_t v = 0;
    uint64_t consumed = 0;
    while (s[consumed] >= '0' && s[consumed] <= '9') {
        if (v > UINT64_MAX / 10) return 0;
        v = v * 10 + (uint64_t)(s[consumed] - '0');
        consumed++;
    }
    if (consumed == 0) return 0;
    if (s[consumed] == 'k' || s[consumed] == 'K') {
        if (v > UINT64_MAX / 1024) return 0;
        v *= 1024;
        consumed++;
    } else if (s[consumed] == 'm' || s[consumed] == 'M') {
        if (v > UINT64_MAX / (1024 * 1024)) return 0;
        v *= 1024 * 1024;
        consumed++;
    } else if (s[consumed] == 'g' || s[consumed] == 'G') {
        if (v > UINT64_MAX / (1024 * 1024 * 1024)) return 0;
        v *= 1024 * 1024 * 1024;
        consumed++;
    }
    *value = v;
    return consumed;
}

static void ramfs_parse_mount_options(const char *device, ramfs_limits_t *lim) {
    const char *p;
    uint64_t v;
    uint64_t n;
    if (!device || !lim) return;
    p = device;
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == '/') p++;
        if (strncmp(p, "size=", 5) == 0) {
            n = ramfs_parse_scaled(p + 5, &v);
            if (n) lim->max_bytes = v;
            p += 5 + n;
        } else if (strncmp(p, "nr_inodes=", 10) == 0) {
            n = ramfs_parse_scaled(p + 10, &v);
            if (n) lim->max_inodes = v;
            p += 10 + n;
        } else {
            while (*p && *p != ',' && *p != ' ' && *p != '/') p++;
        }
    }
}

static ramfs_limits_t *ramfs_limits_for_mount(const char *device) {
    ramfs_limits_t *lim;
    uint64_t ram_bytes;
    lim = (ramfs_limits_t *)kmalloc(sizeof(ramfs_limits_t));
    if (!lim) return NULL;
    ram_bytes = (uint64_t)pfa_get_usable_ram_kb() * 1024;
    lim->max_bytes = ram_bytes / 2;
    lim->max_inodes = lim->max_bytes >> 12;
    if (lim->max_inodes == 0) lim->max_inodes = 1;
    lim->used_bytes = 0;
    lim->used_inodes = 1;
    if (device) ramfs_parse_mount_options(device, lim);
    return lim;
}

static size_t ramfs_page_position(const ramfs_pages_t *pages, size_t slot) {
    slot += pages->head;
    return slot < pages->capacity ? slot : slot - pages->capacity;
}

static ramfs_pages_t *ramfs_resize_page_index(ramfs_pages_t *pages,
                                              size_t capacity) {
    ramfs_pages_t *next;
    size_t bytes;
    size_t first;

    bytes = sizeof(*pages) + capacity * sizeof(*pages->entries);
    if (!pages || !pages->head) {
        next = krealloc(pages, bytes);
        if (!next) return NULL;
        if (!pages) next->count = 0;
    } else {
        next = kmalloc(bytes);
        if (!next) return NULL;
        next->count = pages->count;
        first = pages->capacity - pages->head;
        if (first > pages->count) first = pages->count;
        memcpy(next->entries, pages->entries + pages->head, first * sizeof(*pages->entries));
        if (first < pages->count)
            memcpy(next->entries + first, pages->entries,
                   (pages->count - first) * sizeof(*pages->entries));
        kfree(pages);
    }
    next->head = 0;
    next->capacity = capacity;
    return next;
}

static size_t ramfs_page_slot(const ramfs_pages_t *pages, uint64_t index) {
    size_t lo;
    size_t hi;
    size_t mid;
    uint64_t first;
    uint64_t last;

    if (!pages || !pages->count) return 0;
    first = pages->entries[pages->head].index;
    if (index <= first) return 0;
    hi = pages->count - 1;
    last = pages->entries[ramfs_page_position(pages, hi)].index;
    if (index > last) return pages->count;
    if (last - first == hi) return index - first;
    lo = 1;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (pages->entries[ramfs_page_position(pages, mid)].index < index) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static void ramfs_zero_page_range(uint64_t phys, uint64_t offset, uint64_t size) {
    uint8_t *page;
    uint64_t flags;

    page = pmm_map_page(phys, &flags);
    memset(page + offset, 0, size);
    pmm_unmap_page(page, flags);
}

static void ramfs_drop_pages(ramfs_node_t *node, size_t first, size_t end) {
    ramfs_pages_t *pages;
    ramfs_pages_t *smaller;
    uint64_t bytes;
    size_t removed;
    size_t i;

    if (first == end) return;
    pages = node->pages;
    for (i = first; i < end; i++)
        pfa_free(pages->entries[ramfs_page_position(pages, i)].phys);
    removed = end - first;
    bytes = removed * PAGE_SIZE;
    ramfs_stats.used_size -= bytes;
    ramfs_limits_sub(node->limits, bytes, 0);
    if (removed == pages->count) {
        kfree(pages);
        node->pages = NULL;
        return;
    }
    if (first < pages->count - end) {
        for (i = first; i > 0; i--)
            pages->entries[ramfs_page_position(pages, i - 1 + removed)] =
                pages->entries[ramfs_page_position(pages, i - 1)];
        pages->head = ramfs_page_position(pages, removed);
    } else {
        for (i = end; i < pages->count; i++)
            pages->entries[ramfs_page_position(pages, i - removed)] =
                pages->entries[ramfs_page_position(pages, i)];
    }
    pages->count -= removed;
    if (pages->count <= pages->capacity / 4) {
        smaller = ramfs_resize_page_index(pages, pages->count);
        if (smaller) node->pages = smaller;
    }
}

static void ramfs_trim_dense(ramfs_node_t *node, uint64_t length) {
    uint64_t released;
    uint8_t *new_data;

    if (length >= node->data_capacity) return;
    released = node->data_capacity - length;
    if (length) memset(node->data + length, 0, released);
    new_data = krealloc(node->data, length);
    if (!new_data && length) return;
    node->data = new_data;
    node->data_capacity = length;
    ramfs_stats.used_size -= released;
    ramfs_limits_sub(node->limits, released, 0);
}

static void ramfs_resize_locked(ramfs_node_t *node, uint64_t length) {
    ramfs_pages_t *pages;
    uint64_t offset;
    size_t slot;

    if (!length || length < node->length) {
        if (node->backing_length > length) node->backing_length = length;
        if (!node->backing_length) node->backing_data = NULL;
        ramfs_trim_dense(node, length);
        pages = node->pages;
        if (pages) {
            offset = length % PAGE_SIZE;
            slot = ramfs_page_slot(pages, length / PAGE_SIZE);
            if (offset && slot < pages->count &&
                pages->entries[ramfs_page_position(pages, slot)].index == length / PAGE_SIZE) {
                ramfs_zero_page_range(pages->entries[ramfs_page_position(pages, slot)].phys, offset,
                                      PAGE_SIZE - offset);
                slot++;
            }
            ramfs_drop_pages(node, slot, pages->count);
        }
    }
    node->length = length;
}

int ramfs_get_stats(ramfs_stats_t *stats) {
    if (!stats) return RAMFS_ERR_INVAL;
    
    ramfs_lock();
    stats->total_size = ramfs_stats.total_size;
    stats->used_size = ramfs_stats.used_size;
    stats->file_count = ramfs_stats.file_count;
    stats->dir_count = ramfs_stats.dir_count;
    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

int ramfs_create_file(const char *path, uint16_t permissions) {
    char *storage;
    char *name;
    ramfs_node_t *parent;
    ramfs_node_t *node;

    if (!path) return RAMFS_ERR_INVAL;
    
    ramfs_lock();
    parent = ramfs_find_parent(path, &storage, &name);
    if (!parent || parent->type != RAMFS_NODE_DIR) {
        if (storage) kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_NOENT;
    }
    
    ramfs_node_lock(parent);
    
    if (ramfs_find_child(parent, name)) {
        ramfs_node_unlock(parent);
        kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_EXIST;
    }
    
    node = ramfs_alloc_node();
    if (!node) {
        ramfs_node_unlock(parent);
        kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }
    
    if (ramfs_set_node_name(node, name) != RAMFS_ERR_OK) {
        kfree(node);
        ramfs_node_unlock(parent);
        kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }
    node->type = RAMFS_NODE_FILE;
    node->permissions = permissions;
    node->uid = current_task ? current_task->euid : 0;
    node->gid = current_task ? current_task->egid : 0;
    node->parent = parent;
    node->data = NULL;
    node->data_capacity = 0;
    node->length = 0;
    
    node->next_sibling = parent->children;
    ramfs_dir_cursor_parent = NULL;
    parent->children = node;
    ramfs_set_now(&parent->mtime, &parent->mtime_nsec);
    
    ramfs_stats.file_count++;
    
    ramfs_node_unlock(parent);
    kfree(storage);
    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

int ramfs_create_symlink(const char *path, const char *target) {
    char *storage;
    char *name;
    ramfs_node_t *parent;
    ramfs_node_t *node;
    size_t target_length;

    if (!path || !target) return RAMFS_ERR_INVAL;
    target_length = strlen(target);
    if (target_length == 0) return RAMFS_ERR_INVAL;

    ramfs_lock();
    parent = ramfs_find_parent(path, &storage, &name);
    if (!parent || parent->type != RAMFS_NODE_DIR) {
        if (storage) kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_NOENT;
    }

    ramfs_node_lock(parent);

    if (ramfs_find_child(parent, name)) {
        ramfs_node_unlock(parent);
        kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_EXIST;
    }

    if (!ramfs_check_space((uint64_t)target_length + 1)) {
        ramfs_node_unlock(parent);
        kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_NOSPC;
    }

    node = ramfs_alloc_node();
    if (!node) {
        ramfs_node_unlock(parent);
        kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }

    if (ramfs_set_node_name(node, name) != RAMFS_ERR_OK) {
        kfree(node);
        ramfs_node_unlock(parent);
        kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }

    node->data = (uint8_t *)kmalloc((uint64_t)target_length + 1);
    if (!node->data) {
        ramfs_free_node_name(node);
        kfree(node);
        ramfs_node_unlock(parent);
        kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }
    memcpy(node->data, target, target_length + 1);
    node->type = RAMFS_NODE_SYMLINK;
    node->permissions = 0777;
    node->uid = current_task ? current_task->euid : 0;
    node->gid = current_task ? current_task->egid : 0;
    node->parent = parent;
    node->data_capacity = (uint64_t)target_length + 1;
    node->length = (uint64_t)target_length;
    node->next_sibling = parent->children;
    ramfs_dir_cursor_parent = NULL;
    parent->children = node;
    ramfs_set_now(&parent->mtime, &parent->mtime_nsec);
    ramfs_stats.used_size += node->data_capacity;
    ramfs_stats.file_count++;

    ramfs_node_unlock(parent);
    kfree(storage);
    ramfs_unlock();

    return RAMFS_ERR_OK;
}

int ramfs_create_socket(const char *path, uint16_t permissions) {
    ramfs_node_t *node;
    int result;

    result = ramfs_create_file(path, permissions);
    if (result != RAMFS_ERR_OK) return result;
    ramfs_lock();
    node = ramfs_find_node(path);
    if (node) {
        node->type = RAMFS_NODE_SOCKET;
        if (node->vfs_node) node->vfs_node->flags = VFS_SOCKET;
    }
    ramfs_unlock();
    return node ? RAMFS_ERR_OK : RAMFS_ERR_NOENT;
}

int ramfs_create_symlink_node(vfs_node_t *parent, const char *name,
                              const char *target, uint16_t permissions) {
    ramfs_node_t *prn;
    ramfs_node_t *node;
    size_t target_length;

    if (!parent || !name || !target ||
        !parent->ops || parent->ops->create != ramfs_vfs_create)
        return RAMFS_ERR_INVAL;
    prn = (ramfs_node_t *)parent->private_data;
    if (!prn || prn->type != RAMFS_NODE_DIR) return RAMFS_ERR_NOTDIR;
    target_length = strlen(target);
    ramfs_lock();
    if (ramfs_find_child(prn, name)) {
        ramfs_unlock();
        return RAMFS_ERR_EXIST;
    }
    if (!ramfs_check_space((uint64_t)target_length)) {
        ramfs_unlock();
        return RAMFS_ERR_NOSPC;
    }
    if (!ramfs_limits_fits(prn->limits, (uint64_t)target_length, 1)) {
        ramfs_unlock();
        return RAMFS_ERR_NOSPC;
    }
    node = ramfs_alloc_node();
    if (!node) {
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }
    if (ramfs_set_node_name(node, name) != RAMFS_ERR_OK) {
        kfree(node);
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }
    node->data = (uint8_t *)kmalloc((uint64_t)target_length + 1);
    if (!node->data) {
        ramfs_free_node_name(node);
        kfree(node);
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }
    memcpy(node->data, target, target_length + 1);
    node->type = RAMFS_NODE_SYMLINK;
    node->permissions = permissions ? permissions : 0777;
    node->uid = current_task ? current_task->euid : 0;
    node->gid = current_task ? current_task->egid : 0;
    node->parent = prn;
    node->limits = prn->limits;
    node->data_capacity = (uint64_t)target_length + 1;
    node->length = (uint64_t)target_length;
    node->next_sibling = prn->children;
    ramfs_dir_cursor_parent = NULL;
    prn->children = node;
    ramfs_set_now(&prn->mtime, &prn->mtime_nsec);
    ramfs_stats.used_size += node->data_capacity;
    ramfs_limits_add(prn->limits, node->data_capacity, 1);
    ramfs_stats.file_count++;
    ramfs_unlock();
    return RAMFS_ERR_OK;
}

int ramfs_link_node(vfs_node_t *source, vfs_node_t *parent,
                    const char *name) {
    ramfs_node_t *inode;
    ramfs_node_t *directory;
    ramfs_node_t *entry;

    if (!source || !parent || !name || source->read != ramfs_vfs_read ||
        !parent->ops || parent->ops->create != ramfs_vfs_create)
        return RAMFS_ERR_INVAL;
    ramfs_lock();
    inode = ramfs_inode((ramfs_node_t *)source->private_data);
    directory = (ramfs_node_t *)parent->private_data;
    if (!inode || !directory ||
        (inode->type != RAMFS_NODE_FILE && inode->type != RAMFS_NODE_SYMLINK) ||
        directory->type != RAMFS_NODE_DIR) {
        ramfs_unlock();
        return RAMFS_ERR_INVAL;
    }
    if (inode->limits != directory->limits) {
        ramfs_unlock();
        return -18;
    }
    if (ramfs_find_child(directory, name)) {
        ramfs_unlock();
        return RAMFS_ERR_EXIST;
    }
    if (!ramfs_limits_fits(directory->limits, 0, 1)) {
        ramfs_unlock();
        return RAMFS_ERR_NOSPC;
    }
    entry = ramfs_alloc_node();
    if (!entry || ramfs_set_node_name(entry, name) != RAMFS_ERR_OK) {
        if (entry) kfree(entry);
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }
    entry->type = inode->type;
    entry->link_target = inode;
    entry->hardlinks = inode->hardlinks;
    inode->hardlinks = entry;
    entry->parent = directory;
    entry->limits = directory->limits;
    entry->next_sibling = directory->children;
    ramfs_dir_cursor_parent = NULL;
    directory->children = entry;
    ramfs_set_now(&inode->ctime, &inode->ctime_nsec);
    directory->mtime = inode->ctime;
    directory->mtime_nsec = inode->ctime_nsec;
    ramfs_sync_inode(inode);
    ramfs_limits_add(directory->limits, 0, 1);
    ramfs_stats.file_count++;
    ramfs_unlock();
    return RAMFS_ERR_OK;
}

int ramfs_create_dir(const char *path, uint16_t permissions) {
    char *storage;
    char *name;
    ramfs_node_t *parent;
    ramfs_node_t *node;

    if (!path) return RAMFS_ERR_INVAL;
    
    ramfs_lock();
    parent = ramfs_find_parent(path, &storage, &name);
    if (!parent || parent->type != RAMFS_NODE_DIR) {
        if (storage) kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_NOENT;
    }
    
    ramfs_node_lock(parent);
    
    if (ramfs_find_child(parent, name)) {
        ramfs_node_unlock(parent);
        kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_EXIST;
    }
    
    node = ramfs_alloc_node();
    if (!node) {
        ramfs_node_unlock(parent);
        kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }
    
    if (ramfs_set_node_name(node, name) != RAMFS_ERR_OK) {
        kfree(node);
        ramfs_node_unlock(parent);
        kfree(storage);
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }
    node->type = RAMFS_NODE_DIR;
    node->permissions = permissions;
    node->uid = current_task ? current_task->euid : 0;
    node->gid = current_task ? current_task->egid : 0;
    node->parent = parent;
    node->children = NULL;
    
    node->next_sibling = parent->children;
    ramfs_dir_cursor_parent = NULL;
    parent->children = node;
    ramfs_set_now(&parent->mtime, &parent->mtime_nsec);
    
    ramfs_stats.dir_count++;
    
    ramfs_node_unlock(parent);
    kfree(storage);
    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

int ramfs_unlink(const char *path) {
    ramfs_node_t *node;
    ramfs_node_t *parent;
    ramfs_node_t **pp;

    if (!path) return RAMFS_ERR_INVAL;
    
    ramfs_lock();
    node = ramfs_find_node(path);
    if (!node || node == ramfs_root) {
        ramfs_unlock();
        return RAMFS_ERR_NOENT;
    }
    
    ramfs_node_lock(node);
    
    if (node->type == RAMFS_NODE_DIR && node->children) {
        ramfs_node_unlock(node);
        ramfs_unlock();
        return RAMFS_ERR_NOTEMPTY;
    }
    
    parent = node->parent;
    if (!parent) {
        ramfs_node_unlock(node);
        ramfs_unlock();
        return RAMFS_ERR_INVAL;
    }
    
    ramfs_node_lock(parent);
    
    pp = &parent->children;
    while (*pp) {
        if (*pp == node) {
            ramfs_dir_cursor_parent = NULL;
            *pp = node->next_sibling;
            break;
        }
        pp = &(*pp)->next_sibling;
    }
    ramfs_set_now(&parent->mtime, &parent->mtime_nsec);
    
    ramfs_node_unlock(parent);
    ramfs_node_unlock(node);
    ramfs_dispose_removed_node_locked(node);

    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

int ramfs_truncate(const char *path, uint64_t length) {
    ramfs_node_t *node;

    if (!path) return RAMFS_ERR_INVAL;
    
    ramfs_lock();
    node = ramfs_inode(ramfs_find_node(path));
    if (!node) {
        ramfs_unlock();
        return RAMFS_ERR_NOENT;
    }
    
    if (node->type != 0) {
        ramfs_unlock();
        return RAMFS_ERR_ISDIR;
    }
    
    ramfs_node_lock(node);
    ramfs_resize_locked(node, length);

    ramfs_set_now(&node->mtime, &node->mtime_nsec);
    node->ctime = node->mtime;
    node->ctime_nsec = node->mtime_nsec;
    
    if (node->vfs_node) {
        node->vfs_node->length = node->length;
        node->vfs_node->mtime = node->mtime;
        node->vfs_node->mtime_nsec = node->mtime_nsec;
        node->vfs_node->ctime = node->ctime;
        node->vfs_node->ctime_nsec = node->ctime_nsec;
    }
    
    ramfs_sync_inode(node);
    ramfs_node_unlock(node);
    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

static int ramfs_rename_locked(ramfs_node_t *old_parent, const char *old_name,
                               ramfs_node_t *new_parent, const char *new_name,
                               vfs_node_t *new_parent_vfs, unsigned int flags) {
    ramfs_node_t *node;
    ramfs_node_t *existing;
    ramfs_node_t *ancestor;
    ramfs_node_t **link;
    char *new_name_copy;
    size_t new_len;
    uint64_t now;
    uint32_t now_nsec;

    if (!old_parent || !new_parent) return RAMFS_ERR_NOENT;
    if (old_parent->type != RAMFS_NODE_DIR ||
        new_parent->type != RAMFS_NODE_DIR) return RAMFS_ERR_NOTDIR;
    if (old_parent->limits != new_parent->limits) return -18;

    node = ramfs_find_child(old_parent, old_name);
    if (!node) return RAMFS_ERR_NOENT;
    new_len = strlen(new_name);
    existing = ramfs_find_child_length(new_parent, new_name, new_len);
    if (existing && (flags & VFS_RENAME_NOREPLACE)) return RAMFS_ERR_EXIST;
    if (ramfs_inode(existing) == ramfs_inode(node)) return RAMFS_ERR_OK;
    if (node->type == RAMFS_NODE_DIR) {
        for (ancestor = new_parent; ancestor; ancestor = ancestor->parent) {
            if (ancestor == node) return RAMFS_ERR_INVAL;
        }
        if (existing && existing->type != RAMFS_NODE_DIR)
            return RAMFS_ERR_NOTDIR;
    } else if (existing && existing->type == RAMFS_NODE_DIR) {
        return RAMFS_ERR_ISDIR;
    }
    if (existing && existing->children) return RAMFS_ERR_NOTEMPTY;

    new_name_copy = ramfs_strdup_name(new_name, new_len);
    if (!new_name_copy) return RAMFS_ERR_NOMEM;

    ramfs_dir_cursor_parent = NULL;
    if (existing) {
        link = &new_parent->children;
        while (*link != existing) link = &(*link)->next_sibling;
        *link = existing->next_sibling;
        ramfs_dispose_removed_node_locked(existing);
    }

    link = &old_parent->children;
    while (*link != node) link = &(*link)->next_sibling;
    *link = node->next_sibling;

    kfree(node->name);
    node->name = new_name_copy;
    node->name_len = new_len;
    node->parent = new_parent;
    node->next_sibling = new_parent->children;
    new_parent->children = node;

    ramfs_set_now(&now, &now_nsec);
    old_parent->mtime = now;
    old_parent->mtime_nsec = now_nsec;
    new_parent->mtime = now;
    new_parent->mtime_nsec = now_nsec;
    node->ctime = now;
    node->ctime_nsec = now_nsec;

    if (node->vfs_node) {
        vfs_node_set_name_n(node->vfs_node, node->name, new_len);
        node->vfs_node->parent = new_parent_vfs;
        node->vfs_node->ctime = now;
        node->vfs_node->ctime_nsec = now_nsec;
    }
    return RAMFS_ERR_OK;
}

int ramfs_rename(const char *old_path, const char *new_path, unsigned int flags) {
    char *old_storage;
    char *new_storage;
    char *old_name;
    char *new_name;
    ramfs_node_t *old_parent;
    ramfs_node_t *new_parent;
    int result;

    if (!old_path || !new_path) return RAMFS_ERR_INVAL;

    ramfs_lock();
    old_parent = ramfs_find_parent(old_path, &old_storage, &old_name);
    new_parent = ramfs_find_parent(new_path, &new_storage, &new_name);
    result = ramfs_rename_locked(old_parent, old_name, new_parent, new_name,
                                 new_parent ? new_parent->vfs_node : NULL, flags);
    kfree(old_storage);
    kfree(new_storage);
    ramfs_unlock();
    return result;
}

int ramfs_chmod(const char *path, uint64_t mode) {
    ramfs_node_t *node;

    if (!path) return RAMFS_ERR_INVAL;
    
    ramfs_lock();
    node = ramfs_inode(ramfs_find_node(path));
    if (!node) {
        ramfs_unlock();
        return RAMFS_ERR_NOENT;
    }
    
    ramfs_node_lock(node);
    
    node->permissions = (uint16_t)(mode & 07777);
    ramfs_set_now(&node->ctime, &node->ctime_nsec);
    
    if (node->vfs_node) {
        node->vfs_node->mask = mode & 07777;
        node->vfs_node->ctime = node->ctime;
        node->vfs_node->ctime_nsec = node->ctime_nsec;
    }
    
    ramfs_sync_inode(node);
    ramfs_node_unlock(node);
    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

int ramfs_chown(const char *path, uint64_t uid, uint64_t gid) {
    ramfs_node_t *node;

    if (!path) return RAMFS_ERR_INVAL;
    
    ramfs_lock();
    node = ramfs_inode(ramfs_find_node(path));
    if (!node) {
        ramfs_unlock();
        return RAMFS_ERR_NOENT;
    }
    
    ramfs_node_lock(node);
    
    node->uid = uid;
    node->gid = gid;
    ramfs_set_now(&node->ctime, &node->ctime_nsec);
    
    if (node->vfs_node) {
        node->vfs_node->uid = uid;
        node->vfs_node->gid = gid;
        node->vfs_node->ctime = node->ctime;
        node->vfs_node->ctime_nsec = node->ctime_nsec;
    }
    
    ramfs_sync_inode(node);
    ramfs_node_unlock(node);
    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

int KERNEL_INIT ramfs_set_backing(const char *path, const uint8_t *data,
                                  uint64_t length) {
    ramfs_node_t *node;
    
    if (!path) return RAMFS_ERR_INVAL;
    
    ramfs_lock();
    node = ramfs_find_node(path);
    if (!node || node->type != RAMFS_NODE_FILE) {
        ramfs_unlock();
        return RAMFS_ERR_NOENT;
    }
    
    ramfs_node_lock(node);
    
    node->backing_data = data;
    node->backing_length = length;
    node->length = length;
    
    if (node->vfs_node) {
        node->vfs_node->length = length;
    }
    
    ramfs_node_unlock(node);
    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

static void ramfs_read_backing(const ramfs_node_t *node, uint64_t offset,
                               uint8_t *buffer, uint64_t size) {
    uint64_t stored;

    stored = 0;
    if (node->backing_data && offset < node->backing_length) {
        stored = node->backing_length - offset;
        if (stored > size) stored = size;
        memcpy(buffer, node->backing_data + offset, stored);
    }
    if (size > stored) memset(buffer + stored, 0, size - stored);
}

static int ramfs_prepare_pages(ramfs_node_t *node, uint64_t offset,
                               uint64_t end, uint64_t extra_bytes, int preserve) {
    ramfs_pages_t *pages;
    ramfs_pages_t *grown;
    uint64_t pending;
    uint64_t phys;
    uint64_t flags;
    uint8_t *data;
    uint64_t missing;
    uint64_t index;
    uint64_t bytes;
    uint64_t first;
    uint64_t last;
    uint64_t prefix;
    uint64_t suffix;
    size_t count;
    size_t capacity;
    size_t limit;
    size_t start;
    size_t src;
    size_t dst;
    size_t i;
    ramfs_page_t *entry;

    pages = node->pages;
    first = offset / PAGE_SIZE;
    last = (end - 1) / PAGE_SIZE;
    prefix = offset % PAGE_SIZE;
    suffix = end % PAGE_SIZE;
    start = ramfs_page_slot(pages, first);
    src = ramfs_page_slot(pages, last + 1);
    missing = last - first + 1 - (src - start);
    if (missing > (UINT64_MAX - extra_bytes) / PAGE_SIZE)
        return RAMFS_ERR_NOSPC;
    bytes = missing * PAGE_SIZE;
    if (!ramfs_check_space(bytes + extra_bytes) ||
        !ramfs_limits_fits(node->limits, bytes + extra_bytes, 0))
        return RAMFS_ERR_NOSPC;
    if (!missing) return RAMFS_ERR_OK;

    count = pages ? pages->count : 0;
    limit = (SIZE_MAX - sizeof(*pages)) / sizeof(*pages->entries);
    if (missing > limit - count) return RAMFS_ERR_NOMEM;
    pending = 0;
    for (index = 0; index < missing; index++) {
        phys = pfa_alloc();
        if (!phys) goto failed;
        data = pmm_map_page(phys, &flags);
        *(uint64_t *)data = pending;
        pmm_unmap_page(data, flags);
        pending = phys;
    }

    capacity = pages ? pages->capacity : 0;
    if (count + missing > capacity) {
        capacity += capacity / 2;
        if (capacity > limit || capacity < count + missing)
            capacity = count + missing;
        grown = ramfs_resize_page_index(pages, capacity);
        if (!grown) goto failed;
        pages = grown;
        node->pages = pages;
    }
    dst = src + missing;
    if (src < count - src) {
        pages->head = ramfs_page_position(pages, pages->capacity - missing);
        for (i = 0; i < src; i++)
            pages->entries[ramfs_page_position(pages, i)] =
                pages->entries[ramfs_page_position(pages, i + missing)];
    } else {
        for (i = count; i > src; i--)
            pages->entries[ramfs_page_position(pages, i - 1 + missing)] =
                pages->entries[ramfs_page_position(pages, i - 1)];
    }
    for (index = last;; index--) {
        entry = &pages->entries[ramfs_page_position(pages, --dst)];
        if (src > start &&
            pages->entries[ramfs_page_position(pages, src - 1)].index == index) {
            *entry = pages->entries[ramfs_page_position(pages, --src)];
        } else {
            phys = pending;
            data = pmm_map_page(phys, &flags);
            pending = *(uint64_t *)data;
            if (preserve) {
                ramfs_read_backing(node, index * PAGE_SIZE, data, PAGE_SIZE);
            } else {
                if (index == first && prefix)
                    ramfs_read_backing(node, offset - prefix, data, prefix);
                if (index == last && suffix)
                    ramfs_read_backing(node, end, data + suffix, PAGE_SIZE - suffix);
            }
            pmm_unmap_page(data, flags);
            entry->index = index;
            entry->phys = phys;
        }
        if (index == first) break;
    }
    pages->count = count + missing;
    ramfs_stats.used_size += bytes;
    ramfs_limits_add(node->limits, bytes, 0);
    return RAMFS_ERR_OK;

failed:
    while (pending) {
        phys = pending;
        data = pmm_map_page(phys, &flags);
        pending = *(uint64_t *)data;
        pmm_unmap_page(data, flags);
        pfa_free(phys);
    }
    return RAMFS_ERR_NOMEM;
}

static void ramfs_read_data_locked(const ramfs_node_t *node, uint64_t offset,
                                   uint8_t *buffer, uint64_t size) {
    const ramfs_pages_t *pages;
    const ramfs_page_t *page;
    uint8_t *mapped;
    uint64_t flags;
    uint64_t chunk;
    uint64_t in_page;
    uint64_t distance;
    size_t slot;

    if (offset < node->data_capacity) {
        chunk = node->data_capacity - offset;
        if (chunk > size) chunk = size;
        memcpy(buffer, node->data + offset, chunk);
        offset += chunk;
        buffer += chunk;
        size -= chunk;
    }
    if (!size) return;
    pages = node->pages;
    slot = ramfs_page_slot(pages, offset / PAGE_SIZE);
    while (size && pages && slot < pages->count) {
        page = &pages->entries[ramfs_page_position(pages, slot)];
        if (page->index == offset / PAGE_SIZE) {
            in_page = offset % PAGE_SIZE;
            chunk = PAGE_SIZE - in_page;
            if (chunk > size) chunk = size;
            mapped = pmm_map_page(page->phys, &flags);
            memcpy(buffer, mapped + in_page, chunk);
            pmm_unmap_page(mapped, flags);
            slot++;
        } else {
            distance = page->index * PAGE_SIZE - offset;
            chunk = distance < size ? distance : size;
            ramfs_read_backing(node, offset, buffer, chunk);
        }
        offset += chunk;
        buffer += chunk;
        size -= chunk;
    }
    if (size) ramfs_read_backing(node, offset, buffer, size);
}

static int ramfs_write_data_locked(ramfs_node_t *node, uint64_t offset,
                                    const uint8_t *data, uint64_t size) {
    uint64_t needed;
    uint64_t dense_end;
    uint64_t new_cap;
    uint64_t extra;
    uint64_t in_page;
    uint64_t chunk;
    uint64_t flags;
    uint8_t *grown;
    uint8_t *mapped;
    size_t slot;
    int result;

    needed = offset + size;
    if (node->is_memfd &&
        ((node->seals & RAMFS_SEAL_WRITE) ||
         (needed > node->length && (node->seals & RAMFS_SEAL_GROW))))
        return RAMFS_ERR_PERM;

    dense_end = offset;
    if (offset < PAGE_SIZE && (node->data ||
        (needed < PAGE_SIZE && !node->backing_data &&
         (!node->pages || node->pages->entries[node->pages->head].index != 0)))) {
        dense_end = needed < PAGE_SIZE ? needed : PAGE_SIZE;
    }
    grown = NULL;
    extra = 0;
    new_cap = node->data_capacity;
    if (dense_end > offset && dense_end > new_cap) {
        new_cap = dense_end;
        if (dense_end == needed &&
            node->data_capacity / 2 > new_cap - node->data_capacity) {
            new_cap = node->data_capacity + node->data_capacity / 2;
            if (new_cap > PAGE_SIZE) new_cap = PAGE_SIZE;
            extra = new_cap - node->data_capacity;
            if (!ramfs_check_space(extra) ||
                !ramfs_limits_fits(node->limits, extra, 0))
                new_cap = dense_end;
        }
        extra = new_cap - node->data_capacity;
        if (!ramfs_check_space(extra) || !ramfs_limits_fits(node->limits, extra, 0))
            return RAMFS_ERR_NOSPC;
        if (dense_end == needed) {
            grown = krealloc(node->data, new_cap);
        } else {
            grown = kmalloc(new_cap);
            if (grown && node->data_capacity)
                memcpy(grown, node->data, node->data_capacity);
        }
        if (!grown) return RAMFS_ERR_NOMEM;
        if (offset > node->data_capacity)
            ramfs_read_backing(node, node->data_capacity,
                               grown + node->data_capacity, offset - node->data_capacity);
        if (new_cap > dense_end)
            ramfs_read_backing(node, dense_end, grown + dense_end, new_cap - dense_end);
    }
    if (dense_end < needed) {
        result = ramfs_prepare_pages(node, dense_end, needed, extra, 0);
        if (result != RAMFS_ERR_OK) {
            kfree(grown);
            return result;
        }
    }
    if (grown) {
        if (dense_end < needed) kfree(node->data);
        node->data = grown;
        node->data_capacity = new_cap;
        ramfs_stats.used_size += extra;
        ramfs_limits_add(node->limits, extra, 0);
    }
    if (dense_end > offset) {
        memcpy(node->data + offset, data, dense_end - offset);
        data += dense_end - offset;
        offset = dense_end;
    }
    slot = offset < needed ? ramfs_page_slot(node->pages, offset / PAGE_SIZE) : 0;
    while (offset < needed) {
        in_page = offset % PAGE_SIZE;
        chunk = PAGE_SIZE - in_page;
        if (chunk > needed - offset) chunk = needed - offset;
        mapped = pmm_map_page(node->pages->entries[
            ramfs_page_position(node->pages, slot++)].phys, &flags);
        memcpy(mapped + in_page, data, chunk);
        pmm_unmap_page(mapped, flags);
        data += chunk;
        offset += chunk;
    }
    if (needed > node->length) node->length = needed;
    ramfs_set_now(&node->mtime, &node->mtime_nsec);
    return RAMFS_ERR_OK;
}

int ramfs_copy_file(const char *path, vfs_node_t *source, vfs_node_t **upper) {
    ramfs_node_t *node;
    ramfs_node_t *parent;
    ramfs_node_t *existing;
    vfs_node_t *vn;
    char *storage;
    char *name;
    uint8_t *buffer;
    uint64_t size;
    uint64_t offset;
    uint64_t chunk;
    uint64_t count;
    uint64_t bytes;
    int result;

    if (!path || !source || !upper) return -EINVAL;
    size = source->length;
    buffer = size ? kmalloc(size < PAGE_SIZE ? size : PAGE_SIZE) : NULL;
    if (size && !buffer) return -ENOMEM;
    node = ramfs_alloc_node();
    if (!node) {
        kfree(buffer);
        return -ENOMEM;
    }
    node->type = RAMFS_NODE_FILE;
    node->permissions = source->mask ? source->mask : 0644;
    node->uid = current_task ? current_task->euid : 0;
    node->gid = current_task ? current_task->egid : 0;
    result = 0;
    for (offset = 0; offset < size; offset += count) {
        chunk = size - offset < PAGE_SIZE ? size - offset : PAGE_SIZE;
        count = vfs_read(source, offset, chunk, buffer);
        if (count == 0 || count > chunk) {
            result = (int64_t)count < 0 ? (int)count : -EIO;
            break;
        }
        ramfs_lock();
        result = ramfs_err_to_errno(ramfs_write_data_locked(node, offset, buffer, count));
        ramfs_unlock();
        if (result) break;
    }
    kfree(buffer);

    ramfs_lock();
    if (result) goto out;
    parent = ramfs_find_parent(path, &storage, &name);
    if (!parent || parent->type != RAMFS_NODE_DIR) {
        result = -ENOENT;
        kfree(storage);
        goto out;
    }
    ramfs_node_lock(parent);
    existing = ramfs_find_child(parent, name);
    bytes = node->data_capacity + (node->pages ? node->pages->count * PAGE_SIZE : 0);
    if (existing) {
        vn = existing->type == RAMFS_NODE_FILE ?
             ramfs_get_vfs_node(existing, parent->vfs_node) : NULL;
        if (existing->type != RAMFS_NODE_FILE) result = -EEXIST;
    } else if (!ramfs_limits_fits(parent->limits, bytes, 1)) {
        result = -ENOSPC;
        vn = NULL;
    } else if (ramfs_set_node_name(node, name) != RAMFS_ERR_OK) {
        vn = NULL;
    } else {
        vn = ramfs_get_vfs_node(node, parent->vfs_node);
        if (vn) {
            node->parent = parent;
            node->limits = parent->limits;
            node->next_sibling = parent->children;
            ramfs_dir_cursor_parent = NULL;
            parent->children = node;
            ramfs_set_now(&parent->mtime, &parent->mtime_nsec);
            ramfs_limits_add(node->limits, bytes, 1);
            ramfs_stats.file_count++;
            node = NULL;
        }
    }
    if (vn) {
        __atomic_add_fetch(&vn->ref_count, 1, __ATOMIC_ACQ_REL);
        *upper = vn;
    } else if (!result) {
        result = -ENOMEM;
    }
    ramfs_node_unlock(parent);
    kfree(storage);
out:
    if (node) ramfs_destroy_entry_locked(node);
    ramfs_unlock();
    return result;
}

int ramfs_write(const char *path, uint64_t offset, const uint8_t *data, uint64_t size) {
    ramfs_node_t *node;
    int result;

    if (!path || !data || size == 0) return RAMFS_ERR_INVAL;
    if (size > UINT64_MAX - offset) return RAMFS_ERR_INVAL;
    ramfs_lock();
    node = ramfs_inode(ramfs_find_node(path));
    if (!node || node->type != RAMFS_NODE_FILE) {
        ramfs_unlock();
        return RAMFS_ERR_NOENT;
    }
    ramfs_node_lock(node);
    result = ramfs_write_data_locked(node, offset, data, size);
    ramfs_sync_inode(node);
    ramfs_node_unlock(node);
    ramfs_unlock();
    return result == RAMFS_ERR_OK ? (int)size : result;
}

int ramfs_read(const char *path, uint64_t offset, uint8_t *buffer, uint64_t size) {
    uint64_t avail;
    uint64_t to_read;
    ramfs_node_t *node;

    if (!path || !buffer || size == 0) return RAMFS_ERR_INVAL;
    
    ramfs_lock();
    node = ramfs_inode(ramfs_find_node(path));
    if (!node || (node->type != RAMFS_NODE_FILE && node->type != RAMFS_NODE_SYMLINK)) {
        ramfs_unlock();
        return RAMFS_ERR_NOENT;
    }
    
    ramfs_node_lock(node);
    
    if (offset >= node->length) {
        ramfs_sync_inode(node);
        ramfs_node_unlock(node);
        ramfs_unlock();
        return 0;
    }
    
    avail = node->length - offset;
    to_read = (size < avail) ? size : avail;
    
    ramfs_read_data_locked(node, offset, buffer, to_read);
    
    ramfs_set_now(&node->atime, &node->atime_nsec);
    if (node->vfs_node) {
        node->vfs_node->atime = node->atime;
        node->vfs_node->atime_nsec = node->atime_nsec;
    }
    
    ramfs_sync_inode(node);
    ramfs_node_unlock(node);
    ramfs_unlock();
    
    return (int)to_read;
}

int ramfs_stat(const char *path, uint64_t *size, uint8_t *type, uint8_t *perms) {
    ramfs_node_t *node;

    ramfs_lock();
    node = ramfs_inode(ramfs_find_node(path));
    if (!node) {
        ramfs_unlock();
        return RAMFS_ERR_NOENT;
    }
    
    if (size) *size = node->length;
    if (type) *type = node->type;
    if (perms) *perms = node->permissions;
    
    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

ramfs_node_t *ramfs_get_root(void) {
    return ramfs_root;
}

static uint64_t ramfs_vfs_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    ramfs_node_t *rn;
    uint64_t actual_len;
    uint64_t avail;
    uint64_t to_read;
    
    if (!node || !buffer) return 0;
    
    rn = ramfs_inode((ramfs_node_t *)node->private_data);
    if (!rn || (rn->type != RAMFS_NODE_FILE && rn->type != RAMFS_NODE_SYMLINK)) return 0;
    
    ramfs_lock();
    ramfs_node_lock(rn);
    
    actual_len = rn->length;
    
    if (offset >= actual_len) {
        ramfs_sync_inode(rn);
        ramfs_node_unlock(rn);
        ramfs_unlock();
        return 0;
    }
    
    avail = actual_len - offset;
    to_read = (size < avail) ? size : avail;
    
    ramfs_read_data_locked(rn, offset, buffer, to_read);
    
    ramfs_set_now(&rn->atime, &rn->atime_nsec);
    node->atime = rn->atime;
    node->atime_nsec = rn->atime_nsec;
    
    ramfs_sync_inode(rn);
    ramfs_node_unlock(rn);
    ramfs_unlock();
    
    return to_read;
}

static uint64_t ramfs_vfs_write(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    ramfs_node_t *rn;
    int result;

    if (!node || !buffer || size == 0) return 0;
    if (size > UINT64_MAX - offset) return 0;
    rn = ramfs_inode((ramfs_node_t *)node->private_data);
    if (!rn || rn->type != RAMFS_NODE_FILE) return 0;
    ramfs_lock();
    ramfs_node_lock(rn);
    result = ramfs_write_data_locked(rn, offset, buffer, size);
    ramfs_sync_inode(rn);
    ramfs_node_unlock(rn);
    ramfs_unlock();
    if (result == RAMFS_ERR_PERM) return (uint64_t)-EPERM;
    return result == RAMFS_ERR_OK ? size : 0;
}

static void ramfs_vfs_open(vfs_node_t *node, uint64_t flags) {
    ramfs_node_t *rn;

    if (!node) return;
    rn = ramfs_inode((ramfs_node_t *)node->private_data);
    if (!rn) return;
    
    if ((flags & VFS_O_TRUNC) && rn->type == RAMFS_NODE_FILE) {
        ramfs_lock();
        ramfs_node_lock(rn);
        
        ramfs_resize_locked(rn, 0);
        node->length = 0;
        
        ramfs_set_now(&rn->mtime, &rn->mtime_nsec);
        node->mtime = rn->mtime;
        node->mtime_nsec = rn->mtime_nsec;
        
        ramfs_sync_inode(rn);
        ramfs_node_unlock(rn);
        ramfs_unlock();
    }
}

static void ramfs_vfs_close(vfs_node_t *node) {
    ramfs_node_t *entry;
    ramfs_node_t *rn;

    if (!node) return;
    ramfs_lock();
    entry = (ramfs_node_t *)node->private_data;
    if (entry && (node->flags & VFS_EMBEDDED) &&
        __atomic_load_n(&node->ref_count, __ATOMIC_ACQUIRE) == 0) {
        ramfs_destroy_entry_locked(entry);
    } else {
        rn = ramfs_inode(entry);
        if (rn && rn->type == RAMFS_NODE_FILE && rn->length < rn->data_capacity) {
            ramfs_node_lock(rn);
            ramfs_trim_dense(rn, rn->length);
            ramfs_node_unlock(rn);
        }
    }
    ramfs_unlock();
}

int ramfs_mount_busy(vfs_node_t *root) {
    ramfs_node_t *first;
    ramfs_node_t *entry;
    vfs_node_t *node;
    int busy;

    ramfs_lock();
    first = root->private_data;
    entry = first;
    busy = 0;
    while (entry) {
        node = entry->vfs_node;
        if (node && (__atomic_load_n(&node->ref_count, __ATOMIC_ACQUIRE) ||
                     vfs_lookup_hazard_contains(node))) {
            busy = 1;
            break;
        }
        if (entry->children) {
            entry = entry->children;
            continue;
        }
        while (entry != first && !entry->next_sibling) entry = entry->parent;
        if (entry == first) break;
        entry = entry->next_sibling;
    }
    ramfs_unlock();
    return busy;
}

static int ramfs_vfs_seek_sparse(vfs_node_t *node, uint64_t *offset, int whence) {
    ramfs_node_t *rn;
    ramfs_pages_t *pages;
    uint64_t position;
    uint64_t dense_end;
    uint64_t page_start;
    size_t slot;
    int result;

    rn = ramfs_inode(node->private_data);
    if (!rn || rn->type != RAMFS_NODE_FILE) return -EINVAL;
    ramfs_node_lock(rn);
    result = -ENXIO;
    position = *offset;
    if (position >= rn->length) goto out;
    dense_end = rn->data_capacity > rn->backing_length ?
                rn->data_capacity : rn->backing_length;
    if (position < dense_end) {
        if (whence == VFS_SEEK_DATA) goto found;
        position = dense_end;
        if (position >= rn->length) goto found;
    }

    pages = rn->pages;
    slot = ramfs_page_slot(pages, position / PAGE_SIZE);
    while (pages && slot < pages->count) {
        page_start = pages->entries[ramfs_page_position(pages, slot++)].index *
                     PAGE_SIZE;
        if (whence == VFS_SEEK_DATA) {
            if (position < page_start) position = page_start;
            goto found;
        }
        if (position < page_start) break;
        if (rn->length - page_start <= PAGE_SIZE) {
            position = rn->length;
            break;
        }
        position = page_start + PAGE_SIZE;
    }
    if (whence == VFS_SEEK_DATA) goto out;
found:
    if (whence == VFS_SEEK_DATA && position >= rn->length) goto out;
    *offset = position < rn->length ? position : rn->length;
    result = 0;
out:
    ramfs_node_unlock(rn);
    return result;
}

static int ramfs_vfs_truncate(vfs_node_t *node, uint64_t length) {
    ramfs_node_t *rn;

    if (!node) return RAMFS_ERR_INVAL;
    
    rn = ramfs_inode((ramfs_node_t *)node->private_data);
    if (!rn || rn->type != RAMFS_NODE_FILE) return RAMFS_ERR_ISDIR;
    
    ramfs_lock();
    ramfs_node_lock(rn);

    if (rn->is_memfd) {
        if (length < rn->length && (rn->seals & RAMFS_SEAL_SHRINK)) {
            ramfs_sync_inode(rn);
            ramfs_node_unlock(rn);
            ramfs_unlock();
            return -1;
        }
        if (length > rn->length && (rn->seals & RAMFS_SEAL_GROW)) {
            ramfs_sync_inode(rn);
            ramfs_node_unlock(rn);
            ramfs_unlock();
            return -1;
        }
    }

    ramfs_resize_locked(rn, length);

    ramfs_set_now(&rn->mtime, &rn->mtime_nsec);
    rn->ctime = rn->mtime;
    rn->ctime_nsec = rn->mtime_nsec;
    node->length = rn->length;
    node->mtime = rn->mtime;
    node->mtime_nsec = rn->mtime_nsec;
    node->ctime = rn->ctime;
    node->ctime_nsec = rn->ctime_nsec;
    
    ramfs_sync_inode(rn);
    ramfs_node_unlock(rn);
    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

static int ramfs_vfs_chmod(vfs_node_t *node, uint64_t mode) {
    ramfs_node_t *rn;

    if (!node) return RAMFS_ERR_INVAL;
    rn = ramfs_inode((ramfs_node_t *)node->private_data);
    if (!rn) return RAMFS_ERR_INVAL;
    
    ramfs_lock();
    ramfs_node_lock(rn);
    
    rn->permissions = (uint16_t)(mode & 07777);
    ramfs_set_now(&rn->ctime, &rn->ctime_nsec);
    node->mask = mode & 07777;
    node->ctime = rn->ctime;
    node->ctime_nsec = rn->ctime_nsec;
    
    ramfs_sync_inode(rn);
    ramfs_node_unlock(rn);
    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

static int ramfs_vfs_chown(vfs_node_t *node, uint64_t uid, uint64_t gid) {
    ramfs_node_t *rn;

    if (!node) return RAMFS_ERR_INVAL;
    rn = ramfs_inode((ramfs_node_t *)node->private_data);
    if (!rn) return RAMFS_ERR_INVAL;
    
    ramfs_lock();
    ramfs_node_lock(rn);
    
    rn->uid = uid;
    rn->gid = gid;
    ramfs_set_now(&rn->ctime, &rn->ctime_nsec);
    node->uid = uid;
    node->gid = gid;
    node->ctime = rn->ctime;
    node->ctime_nsec = rn->ctime_nsec;
    
    ramfs_sync_inode(rn);
    ramfs_node_unlock(rn);
    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

int ramfs_set_times_node(vfs_node_t *node, const vfs_time_t times[3]) {
    ramfs_node_t *rn;

    if (!node) return RAMFS_ERR_INVAL;
    rn = ramfs_inode((ramfs_node_t *)node->private_data);
    if (!rn) return RAMFS_ERR_INVAL;
    ramfs_lock();
    ramfs_node_lock(rn);
    if (times[0].nsec != VFS_TIME_OMIT) {
        rn->atime = times[0].sec;
        rn->atime_nsec = times[0].nsec;
    }
    if (times[1].nsec != VFS_TIME_OMIT) {
        rn->mtime = times[1].sec;
        rn->mtime_nsec = times[1].nsec;
    }
    rn->ctime = times[2].sec;
    rn->ctime_nsec = times[2].nsec;
    ramfs_sync_inode(rn);
    ramfs_node_unlock(rn);
    ramfs_unlock();
    return RAMFS_ERR_OK;
}

int ramfs_mknod_node(vfs_node_t *parent, const char *name, uint64_t mode) {
    ramfs_node_t *prn;
    ramfs_node_t *node;

    if (!parent || !name || VFS_GET_TYPE(parent->flags) != VFS_DIRECTORY)
        return RAMFS_ERR_INVAL;
    prn = (ramfs_node_t *)parent->private_data;
    if (!prn || prn->type != RAMFS_NODE_DIR) return RAMFS_ERR_NOTDIR;
    ramfs_lock();
    if (ramfs_find_child(prn, name)) {
        ramfs_unlock();
        return RAMFS_ERR_EXIST;
    }
    if (!ramfs_limits_fits(prn->limits, 0, 1)) {
        ramfs_unlock();
        return RAMFS_ERR_NOSPC;
    }
    node = ramfs_alloc_node();
    if (!node) {
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }
    if (ramfs_set_node_name(node, name) != RAMFS_ERR_OK) {
        kfree(node);
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }
    if ((mode & 0170000) == 0140000)
        node->type = RAMFS_NODE_SOCKET;
    else
        node->type = RAMFS_NODE_FIFO;
    node->permissions = (uint16_t)(mode & 07777);
    node->uid = current_task ? current_task->euid : 0;
    node->gid = current_task ? current_task->egid : 0;
    node->parent = prn;
    node->limits = prn->limits;
    ramfs_set_now(&node->atime, &node->atime_nsec);
    node->mtime = node->atime;
    node->mtime_nsec = node->atime_nsec;
    node->ctime = node->atime;
    node->ctime_nsec = node->atime_nsec;
    node->next_sibling = prn->children;
    ramfs_dir_cursor_parent = NULL;
    prn->children = node;
    prn->mtime = node->mtime;
    prn->mtime_nsec = node->mtime_nsec;
    ramfs_limits_add(prn->limits, 0, 1);
    ramfs_stats.file_count++;
    ramfs_unlock();
    return RAMFS_ERR_OK;
}

int ramfs_exchange_nodes(vfs_node_t *old_parent, const char *old_name,
                         vfs_node_t *new_parent, const char *new_name) {
    ramfs_node_t *old_prn;
    ramfs_node_t *new_prn;
    ramfs_node_t *old_node;
    ramfs_node_t *new_node;
    ramfs_node_t **old_link;
    ramfs_node_t **new_link;
    char *name;
    size_t name_len;
    uint64_t now;
    uint32_t now_nsec;

    if (!old_parent || !new_parent || !old_name || !new_name)
        return RAMFS_ERR_INVAL;
    old_prn = (ramfs_node_t *)old_parent->private_data;
    new_prn = (ramfs_node_t *)new_parent->private_data;
    if (!old_prn || !new_prn || old_prn->type != RAMFS_NODE_DIR ||
        new_prn->type != RAMFS_NODE_DIR) return RAMFS_ERR_NOTDIR;
    ramfs_lock();
    old_node = ramfs_find_child(old_prn, old_name);
    new_node = ramfs_find_child(new_prn, new_name);
    if (!old_node || !new_node || old_node == new_node) {
        ramfs_unlock();
        return old_node == new_node && old_node ? RAMFS_ERR_OK :
               RAMFS_ERR_NOENT;
    }
    name = old_node->name;
    old_node->name = new_node->name;
    new_node->name = name;
    name_len = old_node->name_len;
    old_node->name_len = new_node->name_len;
    new_node->name_len = name_len;
    if (old_prn != new_prn) {
        old_link = &old_prn->children;
        while (*old_link && *old_link != old_node)
            old_link = &(*old_link)->next_sibling;
        new_link = &new_prn->children;
        while (*new_link && *new_link != new_node)
            new_link = &(*new_link)->next_sibling;
        ramfs_dir_cursor_parent = NULL;
        *old_link = old_node->next_sibling;
        *new_link = new_node->next_sibling;
        old_node->next_sibling = new_prn->children;
        new_prn->children = old_node;
        new_node->next_sibling = old_prn->children;
        old_prn->children = new_node;
        old_node->parent = new_prn;
        new_node->parent = old_prn;
    }
    if (old_node->vfs_node) {
        vfs_node_set_name_n(old_node->vfs_node, old_node->name, old_node->name_len);
        old_node->vfs_node->parent = new_parent;
    }
    if (new_node->vfs_node) {
        vfs_node_set_name_n(new_node->vfs_node, new_node->name, new_node->name_len);
        new_node->vfs_node->parent = old_parent;
    }
    ramfs_set_now(&now, &now_nsec);
    old_prn->mtime = now;
    old_prn->mtime_nsec = now_nsec;
    new_prn->mtime = now;
    new_prn->mtime_nsec = now_nsec;
    old_node->ctime = now;
    old_node->ctime_nsec = now_nsec;
    new_node->ctime = now;
    new_node->ctime_nsec = now_nsec;
    ramfs_unlock();
    return RAMFS_ERR_OK;
}

static dirent_t *ramfs_vfs_readdir(vfs_node_t *node, uint64_t index) {
    ramfs_node_t *directory;
    ramfs_node_t *child;
    uint64_t count;
    dirent_t *entry;

    if (!node || VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) return NULL;
    directory = node->private_data;
    if (!directory || directory->type != RAMFS_NODE_DIR) return NULL;

    ramfs_lock();
    ramfs_node_lock(directory);
    if (ramfs_dir_cursor_parent == directory && index >= ramfs_dir_cursor_index) {
        child = ramfs_dir_cursor_child;
        count = ramfs_dir_cursor_index;
    } else {
        child = directory->children;
        count = 0;
    }
    while (child && count < index) {
        child = child->next_sibling;
        count++;
    }
    entry = NULL;
    if (child && vfs_dirent_set_name_n(&ramfs_dirent, child->name, child->name_len) == 0) {
        entry = &ramfs_dirent;
        entry->inode = (uint64_t)(uintptr_t)child;
        if (child->type == RAMFS_NODE_DIR) entry->type = VFS_DIRECTORY;
        else if (child->type == RAMFS_NODE_SYMLINK) entry->type = VFS_SYMLINK;
        else if (child->type == RAMFS_NODE_FIFO) entry->type = VFS_PIPE;
        else if (child->type == RAMFS_NODE_SOCKET) entry->type = VFS_SOCKET;
        else entry->type = VFS_FILE;
    }
    if (!child || entry) {
        ramfs_dir_cursor_parent = directory;
        ramfs_dir_cursor_child = child ? child->next_sibling : NULL;
        ramfs_dir_cursor_index = count + (child != NULL);
    }
    ramfs_node_unlock(directory);
    ramfs_unlock();
    return entry;
}

static vfs_node_t *ramfs_vfs_finddir(vfs_node_t *node, const char *name) {
    ramfs_node_t *rn;
    ramfs_node_t *child;
    vfs_node_t *result;

    if (!node || !name || VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) {
        return NULL;
    }
    
    rn = (ramfs_node_t *)node->private_data;
    if (!rn || rn->type != 1) {
        return NULL;
    }
    
    ramfs_lock();
    ramfs_node_lock(rn);
    
    child = ramfs_find_child(rn, name);
    result = child ? ramfs_get_vfs_node(child, node) : NULL;
    if (result) {
        result->length = child->length;
        result->atime = child->atime;
        result->atime_nsec = child->atime_nsec;
        result->mtime = child->mtime;
        result->mtime_nsec = child->mtime_nsec;
        result->ctime = child->ctime;
        result->ctime_nsec = child->ctime_nsec;
    }
    ramfs_node_unlock(rn);
    ramfs_unlock();
    return result;
}

static void ramfs_setup_vfs_file_callbacks(vfs_node_t *vn) {
    vn->read = ramfs_vfs_read;
    vn->write = ramfs_vfs_write;
    vn->open = ramfs_vfs_open;
    vn->close = ramfs_vfs_close;
    vn->ops = &ramfs_file_ops;
}

static void ramfs_setup_vfs_dir_callbacks(vfs_node_t *vn);

static int ramfs_vfs_create(vfs_node_t *parent, const char *name, uint64_t flags) {
    ramfs_node_t *prn;
    ramfs_node_t *existing;
    ramfs_node_t *node;

    if (!parent || !name || VFS_GET_TYPE(parent->flags) != VFS_DIRECTORY) return RAMFS_ERR_INVAL;
    
    prn = (ramfs_node_t *)parent->private_data;
    if (!prn || prn->type != RAMFS_NODE_DIR) return RAMFS_ERR_NOTDIR;
    
    ramfs_lock();
    ramfs_node_lock(prn);
    
    existing = ramfs_find_child(prn, name);
    
    if (existing && (flags & VFS_CREATE_EXCL)) {
        ramfs_node_unlock(prn);
        ramfs_unlock();
        return RAMFS_ERR_EXIST;
    }
    
    if (existing) {
        ramfs_node_unlock(prn);
        ramfs_unlock();
        return RAMFS_ERR_OK;
    }

    if (!ramfs_limits_fits(prn->limits, 0, 1)) {
        ramfs_node_unlock(prn);
        ramfs_unlock();
        return RAMFS_ERR_NOSPC;
    }
    
    node = ramfs_alloc_node();
    if (!node) {
        ramfs_node_unlock(prn);
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }
    
    if (ramfs_set_node_name(node, name) != RAMFS_ERR_OK) {
        kfree(node);
        ramfs_node_unlock(prn);
        ramfs_unlock();
        return RAMFS_ERR_NOMEM;
    }
    if (flags & VFS_CREATE_SOCKET)
        node->type = RAMFS_NODE_SOCKET;
    else
        node->type = RAMFS_NODE_FILE;
    node->permissions = (uint16_t)(flags & 07777);
    node->uid = current_task ? current_task->euid : 0;
    node->gid = current_task ? current_task->egid : 0;
    node->parent = prn;
    node->limits = prn->limits;
    node->data = NULL;
    node->data_capacity = 0;
    node->length = 0;
    
    node->next_sibling = prn->children;
    ramfs_dir_cursor_parent = NULL;
    prn->children = node;
    ramfs_set_now(&prn->mtime, &prn->mtime_nsec);
    ramfs_limits_add(prn->limits, 0, 1);
    
    ramfs_stats.file_count++;
    
    ramfs_node_unlock(prn);
    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

vfs_node_t *ramfs_create_memfd(const char *name, int allow_sealing) {
    ramfs_node_t *node;
    vfs_node_t *vn;
    size_t len;
    size_t i;

    if (!name) return NULL;
    len = strlen(name);
    if (len == 0 || len == SIZE_MAX) return NULL;
    for (i = 0; i < len; i++) {
        if (name[i] == '/') return NULL;
    }
    node = ramfs_alloc_node();
    if (!node) return NULL;
    if (ramfs_set_node_name(node, name) != RAMFS_ERR_OK) {
        kfree(node);
        return NULL;
    }
    node->type = RAMFS_NODE_FILE;
    node->permissions = 0700;
    node->uid = current_task ? current_task->euid : 0;
    node->gid = current_task ? current_task->egid : 0;
    node->is_memfd = 1;
    node->seals = allow_sealing ? 0 : RAMFS_SEAL_SEAL;
    ramfs_lock();
    ramfs_stats.file_count++;
    ramfs_unlock();
    vn = ramfs_get_vfs_node(node, NULL);
    if (!vn) {
        ramfs_lock();
        ramfs_stats.file_count--;
        ramfs_unlock();
        ramfs_free_node_name(node);
        kfree(node);
        return NULL;
    }
    vn->flags |= VFS_EMBEDDED;
    vn->mask = node->permissions;
    vn->uid = node->uid;
    vn->gid = node->gid;
    return vn;
}

int ramfs_node_get_seals(vfs_node_t *node, uint32_t *out) {
    ramfs_node_t *rn;

    if (!node || node->ops != &ramfs_file_ops || !out) return -EINVAL;
    rn = (ramfs_node_t *)node->private_data;
    if (!rn || rn->type != RAMFS_NODE_FILE || !rn->is_memfd)
        return -22;
    ramfs_node_lock(rn);
    *out = rn->seals;
    ramfs_node_unlock(rn);
    return 0;
}

int ramfs_node_has_seal(vfs_node_t *node, uint32_t seal) {
    ramfs_node_t *rn;
    uint32_t seals;

    if (!node || node->ops != &ramfs_file_ops) return 0;
    rn = (ramfs_node_t *)node->private_data;
    if (!rn || rn->type != RAMFS_NODE_FILE || !rn->is_memfd) return 0;
    ramfs_node_lock(rn);
    seals = rn->seals;
    ramfs_node_unlock(rn);
    return (seals & seal) != 0;
}

static int ramfs_memfd_mapped_writable(vfs_node_t *node) {
    task_t *t;
    uint64_t address;
    int i;

    lock_scheduler();
    t = all_tasks_head;
    while (t) {
        address = (uint64_t)t;
        if (address < KERNEL_VMA) break;
        if ((address & 0xFFFF0000u) == 0xFEFE0000u) break;
        for (i = 0; i < t->vm->file_map_count; i++) {
            if (t->vm->file_maps[i].node == (struct vfs_node *)node &&
                (t->vm->file_maps[i].map_flags & TASK_VMA_SHARED) &&
                (t->vm->file_maps[i].flags & VMM_PTE_WRITE)) {
                unlock_scheduler();
                return 1;
            }
        }
        t = t->all_next;
    }
    unlock_scheduler();
    return 0;
}

int ramfs_node_add_seals(vfs_node_t *node, uint32_t seals) {
    ramfs_node_t *rn;

    if (!node || node->ops != &ramfs_file_ops) return -EINVAL;
    if (seals & ~RAMFS_SEAL_ALL) return -22;
    rn = (ramfs_node_t *)node->private_data;
    if (!rn || rn->type != RAMFS_NODE_FILE || !rn->is_memfd)
        return -22;
    ramfs_node_lock(rn);
    if (rn->seals & RAMFS_SEAL_SEAL) {
        ramfs_node_unlock(rn);
        return -1;
    }
    if ((seals & RAMFS_SEAL_WRITE) &&
        !(rn->seals & RAMFS_SEAL_WRITE)) {
        ramfs_node_unlock(rn);
        if (ramfs_memfd_mapped_writable(node)) return -16;
        ramfs_node_lock(rn);
        if (rn->seals & RAMFS_SEAL_SEAL) {
            ramfs_node_unlock(rn);
            return -1;
        }
    }
    rn->seals |= seals;
    ramfs_node_unlock(rn);
    return 0;
}

int ramfs_allocate_range(vfs_node_t *node, uint64_t offset, uint64_t end,
                         int keep_size) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    task_fd_io_t access __attribute__((cleanup(task_fd_io_end))) = {0};
    ramfs_node_t *inode;
    uint8_t *page;
    uint64_t flags;
    int result;

    if (!node || node->ops != &ramfs_file_ops) return -EOPNOTSUPP;
    task_fd_io_begin_node(&io, node);
    task_fd_io_begin_node_access(&access, node);
    inode = ramfs_inode(node->private_data);
    if (!inode || inode->type != RAMFS_NODE_FILE) return -EINVAL;
    ramfs_lock();
    ramfs_node_lock(inode);
    result = 0;
    if (inode->is_memfd &&
        ((inode->seals & (RAMFS_SEAL_WRITE | RAMFS_SEAL_FUTURE_WRITE)) ||
         (!keep_size && end > inode->length && (inode->seals & RAMFS_SEAL_GROW)))) {
        result = -EPERM;
    } else if (end > inode->data_capacity || end > inode->length) {
        result = ramfs_prepare_pages(inode, offset, end, 0, 1);
        if (result != RAMFS_ERR_OK) {
            result = -ENOSPC;
        } else if (offset < PAGE_SIZE && inode->data_capacity) {
            page = pmm_map_page(inode->pages->entries[inode->pages->head].phys, &flags);
            memcpy(page, inode->data, inode->data_capacity);
            pmm_unmap_page(page, flags);
            ramfs_trim_dense(inode, 0);
        }
    }
    if (!result && !keep_size && end > inode->length) {
        inode->length = end;
        ramfs_set_now(&inode->mtime, &inode->mtime_nsec);
        node->length = end;
        node->mtime = inode->mtime;
        node->mtime_nsec = inode->mtime_nsec;
        ramfs_sync_inode(inode);
    }
    ramfs_node_unlock(inode);
    ramfs_unlock();
    return result;
}

int ramfs_zero_range(vfs_node_t *node, uint64_t offset, uint64_t length) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    task_fd_io_t access __attribute__((cleanup(task_fd_io_end))) = {0};
    ramfs_node_t *rn;
    ramfs_pages_t *pages;
    uint64_t end;
    uint64_t backed_end;
    uint64_t hole_start;
    uint64_t start;
    uint64_t from;
    uint64_t to;
    size_t slot;
    int result;

    if (!node || length == 0) return RAMFS_ERR_INVAL;
    if (offset > UINT64_MAX - length) return RAMFS_ERR_INVAL;
    if (node->ops != &ramfs_file_ops) return -95;
    task_fd_io_begin_node(&io, node);
    task_fd_io_begin_node_access(&access, node);
    rn = ramfs_inode((ramfs_node_t *)node->private_data);
    if (!rn || rn->type != RAMFS_NODE_FILE) return RAMFS_ERR_ISDIR;
    ramfs_lock();
    ramfs_node_lock(rn);
    if (rn->is_memfd && (rn->seals & RAMFS_SEAL_WRITE)) {
        ramfs_sync_inode(rn);
        ramfs_node_unlock(rn);
        ramfs_unlock();
        return -1;
    }
    if (offset >= rn->length) {
        ramfs_sync_inode(rn);
        ramfs_node_unlock(rn);
        ramfs_unlock();
        return RAMFS_ERR_OK;
    }
    end = offset + length;
    if (end > rn->length) end = rn->length;
    backed_end = end < rn->backing_length ? end : rn->backing_length;
    if (offset < backed_end) {
        result = ramfs_prepare_pages(rn, offset, backed_end, 0, 0);
        if (result != RAMFS_ERR_OK) {
            ramfs_node_unlock(rn);
            ramfs_unlock();
            return RAMFS_ERR_NOSPC;
        }
    }
    if (offset < rn->data_capacity) {
        to = end < rn->data_capacity ? end : rn->data_capacity;
        if (!offset && to == rn->data_capacity && !rn->backing_data) {
            ramfs_trim_dense(rn, 0);
        } else {
            memset(rn->data + offset, 0, to - offset);
        }
    }
    hole_start = offset > rn->backing_length ? offset : rn->backing_length;
    start = hole_start / PAGE_SIZE + (hole_start % PAGE_SIZE != 0);
    if (rn->pages && start < end / PAGE_SIZE)
        ramfs_drop_pages(rn, ramfs_page_slot(rn->pages, start),
                         ramfs_page_slot(rn->pages, end / PAGE_SIZE));
    pages = rn->pages;
    slot = ramfs_page_slot(pages, offset / PAGE_SIZE);
    for (; pages && slot < pages->count; slot++) {
        start = pages->entries[ramfs_page_position(pages, slot)].index * PAGE_SIZE;
        if (start >= end) break;
        from = offset > start ? offset - start : 0;
        to = end - start;
        if (to > PAGE_SIZE) to = PAGE_SIZE;
        ramfs_zero_page_range(pages->entries[ramfs_page_position(pages, slot)].phys, from, to - from);
    }
    ramfs_set_now(&rn->mtime, &rn->mtime_nsec);
    node->mtime = rn->mtime;
    node->mtime_nsec = rn->mtime_nsec;
    ramfs_sync_inode(rn);
    ramfs_node_unlock(rn);
    ramfs_unlock();
    pfa_copy_mapped_file(node, offset, end - offset, NULL, 1);
    return RAMFS_ERR_OK;
}

int ramfs_unlink_vfs_node(vfs_node_t *parent, const char *name,
                          const char *hidden_prefix) {
    ramfs_node_t *prn;
    ramfs_node_t *node;
    ramfs_node_t *child;
    size_t prefix_len;
    ramfs_node_t **pp;

    if (!parent || !name || VFS_GET_TYPE(parent->flags) != VFS_DIRECTORY) return -22;
    prn = (ramfs_node_t *)parent->private_data;
    if (!prn || prn->type != 1) return -20;

    ramfs_lock();
    ramfs_node_lock(prn);

    node = ramfs_find_child(prn, name);
    if (!node) {
        ramfs_node_unlock(prn);
        ramfs_unlock();
        return -2;
    }

    ramfs_node_lock(node);

    prefix_len = hidden_prefix ? strlen(hidden_prefix) : 0;
    for (child = node->children; child; child = child->next_sibling) {
        if (!prefix_len || child->type != RAMFS_NODE_FILE ||
            child->length || strncmp(child->name, hidden_prefix, prefix_len)) {
            ramfs_node_unlock(node);
            ramfs_node_unlock(prn);
            ramfs_unlock();
            return -39;
        }
    }
    while ((child = node->children) != NULL) {
        node->children = child->next_sibling;
        ramfs_dispose_removed_node_locked(child);
    }

    pp = &prn->children;
    while (*pp) {
        if (*pp == node) {
            ramfs_dir_cursor_parent = NULL;
            *pp = node->next_sibling;
            break;
        }
        pp = &(*pp)->next_sibling;
    }
    ramfs_set_now(&prn->mtime, &prn->mtime_nsec);

    ramfs_node_unlock(node);
    ramfs_node_unlock(prn);
    ramfs_dispose_removed_node_locked(node);
    ramfs_unlock();

    return 0;
}

static int ramfs_vfs_unlink(vfs_node_t *parent, const char *name) {
    return ramfs_unlink_vfs_node(parent, name, NULL);
}

static int ramfs_vfs_mkdir(vfs_node_t *parent, const char *name, uint64_t perms) {
    ramfs_node_t *prn;
    ramfs_node_t *node;

    if (!parent || !name || VFS_GET_TYPE(parent->flags) != VFS_DIRECTORY) return -22;
    prn = (ramfs_node_t *)parent->private_data;
    if (!prn || prn->type != 1) return -20;
    
    ramfs_lock();
    ramfs_node_lock(prn);
    
    if (ramfs_find_child(prn, name)) {
        ramfs_node_unlock(prn);
        ramfs_unlock();
        return -17;
    }

    if (!ramfs_limits_fits(prn->limits, 0, 1)) {
        ramfs_node_unlock(prn);
        ramfs_unlock();
        return RAMFS_ERR_NOSPC;
    }
    
    node = ramfs_alloc_node();
    if (!node) {
        ramfs_node_unlock(prn);
        ramfs_unlock();
        return -12;
    }
    
    if (ramfs_set_node_name(node, name) != RAMFS_ERR_OK) {
        kfree(node);
        ramfs_node_unlock(prn);
        ramfs_unlock();
        return -12;
    }
    node->type = 1;
    node->permissions = (uint16_t)(perms & 07777);
    node->uid = current_task ? current_task->euid : 0;
    node->gid = current_task ? current_task->egid : 0;
    node->parent = prn;
    node->limits = prn->limits;
    node->children = NULL;
    
    node->next_sibling = prn->children;
    ramfs_dir_cursor_parent = NULL;
    prn->children = node;
    ramfs_set_now(&prn->mtime, &prn->mtime_nsec);
    ramfs_limits_add(prn->limits, 0, 1);
    
    ramfs_stats.dir_count++;
    
    ramfs_node_unlock(prn);
    ramfs_unlock();
    
    return RAMFS_ERR_OK;
}

static int ramfs_vfs_rename(vfs_node_t *old_parent, const char *old_name,
                            vfs_node_t *new_parent, const char *new_name, unsigned int flags) {
    int result;

    if (!old_parent || !old_name || !new_parent || !new_name)
        return ramfs_err_to_errno(RAMFS_ERR_INVAL);
    if (new_parent->ops != &ramfs_dir_ops) return -18;

    ramfs_lock();
    result = ramfs_rename_locked(old_parent->private_data, old_name,
                                 new_parent->private_data, new_name,
                                 new_parent, flags);
    ramfs_unlock();
    return ramfs_err_to_errno(result);
}

static void ramfs_setup_vfs_dir_callbacks(vfs_node_t *vn) {
    vn->readdir = ramfs_vfs_readdir;
    vn->finddir = ramfs_vfs_finddir;
    vn->open = ramfs_vfs_open;
    vn->close = ramfs_vfs_close;
    vn->ops = &ramfs_dir_ops;
}

static vfs_node_t *ramfs_vfs_do_mount(const char *device, const char *mountpoint) {
    (void)device;
    (void)mountpoint;
    
    if (!ramfs_root) {
        ramfs_init();
    }
    
    if (!ramfs_root) {
        return NULL;
    }
    
    ramfs_vfs_root = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
    if (!ramfs_vfs_root) {
        return NULL;
    }
    
    memset(ramfs_vfs_root, 0, sizeof(vfs_node_t));
    
    ramfs_vfs_root->flags = VFS_DIRECTORY;
    vfs_node_set_name(ramfs_vfs_root, "/");
    ramfs_vfs_root->inode = ramfs_next_inode++;
    ramfs_vfs_root->length = 0;
    ramfs_vfs_root->mask = 0755;
    ramfs_vfs_root->uid = 0;
    ramfs_vfs_root->gid = 0;
    ramfs_vfs_root->atime = ramfs_root->atime;
    ramfs_vfs_root->atime_nsec = ramfs_root->atime_nsec;
    ramfs_vfs_root->mtime = ramfs_root->mtime;
    ramfs_vfs_root->mtime_nsec = ramfs_root->mtime_nsec;
    ramfs_vfs_root->ctime = ramfs_root->ctime;
    ramfs_vfs_root->ctime_nsec = ramfs_root->ctime_nsec;
    
    ramfs_setup_vfs_dir_callbacks(ramfs_vfs_root);
    ramfs_vfs_root->parent = NULL;
    ramfs_vfs_root->private_data = ramfs_root;
    
    ramfs_root->vfs_node = ramfs_vfs_root;
    
    return ramfs_vfs_root;
}

static vfs_fs_type_t ramfs_fs_type;

void KERNEL_INIT ramfs_vfs_register(void) {
    ramfs_fs_type.name = "ramfs";
    ramfs_fs_type.mount = ramfs_vfs_do_mount;
    ramfs_fs_type.unmount = NULL;
    ramfs_fs_type.next = NULL;

    vfs_register_fs(&ramfs_fs_type);
}

static vfs_node_t *tmpfs_vfs_do_mount(const char *device, const char *mountpoint) {
    ramfs_node_t *rn;
    vfs_node_t *vn;

    (void)mountpoint;

    rn = ramfs_alloc_node();
    if (!rn) return NULL;

    rn->limits = ramfs_limits_for_mount(device);
    if (!rn->limits) {
        kfree(rn);
        return NULL;
    }

    if (ramfs_set_node_name(rn, "tmpfs") != RAMFS_ERR_OK) {
        kfree(rn->limits);
        kfree(rn);
        return NULL;
    }
    rn->type = RAMFS_NODE_DIR;
    rn->permissions = 0777;
    rn->uid = 0;
    rn->gid = 0;
    rn->parent = NULL;
    rn->children = NULL;
    rn->next_sibling = NULL;

    vn = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
    if (!vn) {
        ramfs_free_node_name(rn);
        kfree(rn->limits);
        kfree(rn);
        return NULL;
    }
    memset(vn, 0, sizeof(vfs_node_t));

    vn->flags = VFS_DIRECTORY;
    vfs_node_set_name(vn, "tmp");
    vn->inode = ramfs_next_inode++;
    vn->length = 0;
    vn->mask = 0777;
    vn->uid = 0;
    vn->gid = 0;
    vn->atime = rn->atime;
    vn->atime_nsec = rn->atime_nsec;
    vn->mtime = rn->mtime;
    vn->mtime_nsec = rn->mtime_nsec;
    vn->ctime = rn->ctime;
    vn->ctime_nsec = rn->ctime_nsec;

    ramfs_setup_vfs_dir_callbacks(vn);
    vn->parent = NULL;
    vn->private_data = rn;

    rn->vfs_node = vn;

    ramfs_lock();
    ramfs_stats.dir_count++;
    ramfs_unlock();

    return vn;
}

static vfs_node_t *tmpfs_vfs_mount_data(const char *device, const char *mountpoint,
                                        const char *options) {
    return tmpfs_vfs_do_mount(options ? options : device, mountpoint);
}

static int tmpfs_vfs_statfs(vfs_node_t *root, vfs_statfs_t *st) {
    ramfs_node_t *node;
    ramfs_limits_t *limits;

    node = root ? root->private_data : NULL;
    if (!node || !node->limits) return -EINVAL;
    ramfs_lock();
    limits = node->limits;
    st->type = 0x01021994;
    st->bsize = PAGE_SIZE;
    st->blocks = limits->max_bytes / PAGE_SIZE;
    st->bfree = limits->used_bytes < limits->max_bytes ?
                (limits->max_bytes - limits->used_bytes) / PAGE_SIZE : 0;
    st->reserved = 0;
    st->files = limits->max_inodes;
    st->ffree = limits->used_inodes < limits->max_inodes ?
                limits->max_inodes - limits->used_inodes : 0;
    ramfs_unlock();
    return 0;
}

static vfs_fs_type_t tmpfs_fs_type;

void KERNEL_INIT tmpfs_vfs_register(void) {
    tmpfs_fs_type.name = "tmpfs";
    tmpfs_fs_type.mount = tmpfs_vfs_do_mount;
    tmpfs_fs_type.mount_data = tmpfs_vfs_mount_data;
    tmpfs_fs_type.statfs = tmpfs_vfs_statfs;
    tmpfs_fs_type.unmount = NULL;
    tmpfs_fs_type.next = NULL;

    vfs_register_fs(&tmpfs_fs_type);
}

static vfs_fs_type_t devpts_fs_type;

void KERNEL_INIT devpts_vfs_register(void) {
    devpts_fs_type.name = "devpts";
    devpts_fs_type.mount = tmpfs_vfs_do_mount;
    devpts_fs_type.unmount = NULL;
    devpts_fs_type.next = NULL;

    vfs_register_fs(&devpts_fs_type);
}

