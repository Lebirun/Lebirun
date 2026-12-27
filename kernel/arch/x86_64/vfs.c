#include <lebirun/vfs.h>
#include <lebirun/common.h>
#include <lebirun/tty.h>
#include <lebirun/mutex.h>
#include <lebirun/task.h>
#include <lebirun/mem_map.h>
#include <lebirun/ramfs.h>
#include <lebirun/blkdev.h>
#include <lebirun/inotify.h>
#include <lebirun/fs/ext4/ext4.h>
#include <lebirun/overlayfs.h>
#include <lebirun/squashfs.h>
#include <string.h>
#include <stddef.h>
#include <errno.h>

extern void overlay_flush_cache(void);
extern void squashfs_flush_cache(void);
extern void squashfs_set_access_blocked(int blocked);
extern void kstack_reclaim_unused(void);
extern void heap_reclaim_unused(void);
extern void pfa_ref_gc(void);
extern void copy_file_range_release_mount(vfs_node_t *root);
extern int vfs_check_perm_ids(vfs_node_t *node, int want, int real_ids);

static uint64_t vfs_next_mount_id = 2;
static vfs_node_t *vfs_root = NULL;
static vfs_fs_type_t *registered_fs = NULL;
static mutex_t vfs_lock;
static mutex_t vfs_mount_lock;
static int squashfs_access_blocked = 0;

static int vfs_mount_set_strings(vfs_mount_t *mount, const char *path,
                                 const char *device);
static void vfs_mount_clear_strings(vfs_mount_t *mount);
static vfs_node_t *vfs_namei_lookup(const char *path, int follow_final,
                                    int real_ids, int mark_used, int *error);

struct vfs_mnt_ns {
    vfs_mount_t *mounts;
    int capacity;
    int refs;
    int is_init;
};

static struct vfs_mnt_ns vfs_init_ns = { NULL, 0, 1, 1 };

vfs_mnt_ns_t *vfs_task_ns(void) {
    task_t *t = current_task;
    if (t && t->mnt_ns) return t->mnt_ns;
    return &vfs_init_ns;
}

int vfs_unshare_ns(task_t *task) {
    vfs_mnt_ns_t *old_ns;
    vfs_mnt_ns_t *ns;
    int i;
    if (!task) return -1;
    old_ns = task->mnt_ns ? task->mnt_ns : &vfs_init_ns;
    ns = (vfs_mnt_ns_t *)kmalloc(sizeof(vfs_mnt_ns_t));
    if (!ns) return -1;
    ns->mounts = NULL;
    ns->capacity = 0;
    ns->refs = 1;
    ns->is_init = 0;
    if (old_ns->capacity > 0) {
        ns->mounts = (vfs_mount_t *)kmalloc((uint64_t)old_ns->capacity *
                                            sizeof(vfs_mount_t));
        if (!ns->mounts) {
            kfree(ns);
            return -1;
        }
        memset(ns->mounts, 0,
               (uint64_t)old_ns->capacity * sizeof(vfs_mount_t));
        ns->capacity = old_ns->capacity;
        for (i = 0; i < old_ns->capacity; i++) {
            if (!old_ns->mounts[i].in_use) continue;
            ns->mounts[i].in_use = 1;
            ns->mounts[i].flags = old_ns->mounts[i].flags;
            ns->mounts[i].device_id = old_ns->mounts[i].device_id;
            ns->mounts[i].root = old_ns->mounts[i].root;
            ns->mounts[i].fs_type = old_ns->mounts[i].fs_type;
            if (vfs_mount_set_strings(&ns->mounts[i],
                                      old_ns->mounts[i].path,
                                      old_ns->mounts[i].device) != 0) {
                ns->mounts[i].in_use = 0;
            }
        }
    }
    task->mnt_ns = ns;
    if (!old_ns->is_init) {
        old_ns->refs--;
        if (old_ns->refs <= 0) {
            for (i = 0; i < old_ns->capacity; i++) {
                if (old_ns->mounts[i].in_use)
                    vfs_mount_clear_strings(&old_ns->mounts[i]);
            }
            kfree(old_ns->mounts);
            kfree(old_ns);
        }
    }
    return 0;
}

int vfs_mnt_ns_fork(task_t *parent, task_t *child) {
    vfs_mnt_ns_t *ns;
    if (!parent || !child) return -1;
    ns = parent->mnt_ns ? parent->mnt_ns : &vfs_init_ns;
    child->mnt_ns = ns;
    if (!ns->is_init) ns->refs++;
    return 0;
}

void vfs_mnt_ns_release(task_t *task) {
    vfs_mnt_ns_t *ns;
    int i;
    if (!task || !task->mnt_ns) return;
    ns = task->mnt_ns;
    task->mnt_ns = NULL;
    if (ns->is_init) return;
    ns->refs--;
    if (ns->refs > 0) return;
    for (i = 0; i < ns->capacity; i++) {
        if (ns->mounts[i].in_use)
            vfs_mount_clear_strings(&ns->mounts[i]);
    }
    kfree(ns->mounts);
    kfree(ns);
}

static vfs_node_t root_node;
static dirent_t root_dirent;

static dirent_t *root_readdir(vfs_node_t *node, uint64_t index);

const char *vfs_node_name(const vfs_node_t *node) {
    if (!node) return "";
    if (node->flags & VFS_NAME_DYNAMIC)
        return node->dynamic_name ? node->dynamic_name : "";
    return node->name;
}

int vfs_node_set_name(vfs_node_t *node, const char *name) {
    if (!node || !name) return -1;
    return vfs_node_set_name_n(node, name, strlen(name));
}

int vfs_node_set_name_n(vfs_node_t *node, const char *name, size_t length) {
    char *copy;

    if (!node || !name) return -1;
    copy = NULL;
    if (length >= VFS_NODE_INLINE_NAME) {
        if (length == SIZE_MAX) return -1;
        copy = (char *)kmalloc(length + 1);
        if (!copy) return -1;
        memcpy(copy, name, length);
        copy[length] = '\0';
    }
    vfs_node_release_name(node);
    if (copy) {
        node->dynamic_name = copy;
        __atomic_fetch_or(&node->flags, VFS_NAME_DYNAMIC, __ATOMIC_RELAXED);
    } else {
        memcpy(node->name, name, length);
        node->name[length] = '\0';
    }
    return 0;
}

void vfs_node_release_name(vfs_node_t *node) {
    if (!node) return;
    if (node->flags & VFS_NAME_DYNAMIC) {
        if (node->dynamic_name) kfree(node->dynamic_name);
        node->dynamic_name = NULL;
        __atomic_fetch_and(&node->flags, ~VFS_NAME_DYNAMIC, __ATOMIC_RELAXED);
    }
    node->name[0] = '\0';
}

const char *vfs_dirent_name(const dirent_t *entry) {
    if (!entry) return "";
    if (entry->name_dynamic)
        return entry->dynamic_name ? entry->dynamic_name : "";
    return entry->name;
}

int vfs_dirent_set_name(dirent_t *entry, const char *name) {
    if (!entry || !name) return -1;
    return vfs_dirent_set_name_n(entry, name, strlen(name));
}

int vfs_dirent_set_name_n(dirent_t *entry, const char *name, size_t length) {
    char *copy;

    if (!entry || !name) return -1;
    copy = NULL;
    if (length >= VFS_MAX_NAME) {
        if (length == SIZE_MAX) return -1;
        copy = (char *)kmalloc(length + 1);
        if (!copy) return -1;
        memcpy(copy, name, length);
        copy[length] = '\0';
    }
    vfs_dirent_release_name(entry);
    if (copy) {
        entry->dynamic_name = copy;
        entry->name_dynamic = 1;
    } else {
        memcpy(entry->name, name, length);
        entry->name[length] = '\0';
    }
    return 0;
}

void vfs_dirent_release_name(dirent_t *entry) {
    if (!entry) return;
    if (entry->name_dynamic && entry->dynamic_name)
        kfree(entry->dynamic_name);
    entry->dynamic_name = NULL;
    entry->name_dynamic = 0;
    entry->name[0] = '\0';
}
static vfs_node_t *root_finddir(vfs_node_t *node, const char *name);
static int root_create(vfs_node_t *parent, const char *name, uint64_t flags);
static int root_unlink(vfs_node_t *parent, const char *name);
static int root_mkdir(vfs_node_t *parent, const char *name, uint64_t perms);
static int root_rename(vfs_node_t *old_parent, const char *old_name, vfs_node_t *new_parent, const char *new_name, unsigned int flags);
static vfs_node_t *root_mount_root(void);

static const vfs_node_ops_t root_ops = {
    .create = root_create,
    .unlink = root_unlink,
    .mkdir = root_mkdir,
    .rename = root_rename
};

static int vfs_grow_mounts(vfs_mnt_ns_t *ns) {
    int new_cap;
    vfs_mount_t *new_mounts;

    if (!ns) return -1;
    if (ns->capacity == INT32_MAX) return -1;
    new_cap = ns->capacity > INT32_MAX - ns->capacity / 2 - 1 ?
              INT32_MAX : ns->capacity + ns->capacity / 2 + 1;
    if (new_cap <= ns->capacity) return -1;
    if ((uint64_t)new_cap > UINT64_MAX / sizeof(vfs_mount_t)) return -1;
    new_mounts = (vfs_mount_t *)krealloc(ns->mounts, new_cap * sizeof(vfs_mount_t));
    if (!new_mounts) return -1;
    memset(new_mounts + ns->capacity, 0,
           (size_t)(new_cap - ns->capacity) * sizeof(*new_mounts));
    ns->mounts = new_mounts;
    ns->capacity = new_cap;
    return 0;
}

void KERNEL_INIT vfs_init(void) {
    mutex_init(&vfs_lock);
    mutex_init(&vfs_mount_lock);

    vfs_init_ns.mounts = NULL;
    vfs_init_ns.capacity = 0;
    
    memset(&root_node, 0, sizeof(vfs_node_t));
    root_node.flags = VFS_DIRECTORY;
    vfs_node_set_name(&root_node, "/");
    root_node.mask = 0755;
    root_node.readdir = root_readdir;
    root_node.finddir = root_finddir;
    root_node.ops = &root_ops;
    root_node.ref_count = 1;
    root_node.parent = NULL;
    
    vfs_root = &root_node;
    
    KERNEL_INIT_LOG("VFS: Virtual Filesystem initialized\n");
}

int KERNEL_INIT vfs_register_fs(vfs_fs_type_t *fs) {
    vfs_fs_type_t *cur;
    
    if (!fs) {
        KERNEL_INIT_LOG("VFS: ERROR: NULL filesystem struct\n");
        return -1;
    }
    
    if (!fs->name) {
        KERNEL_INIT_LOG("VFS: ERROR: Filesystem has NULL name\n");
        return -1;
    }
    
    if ((uintptr_t)fs->name < 0x1000) {
        KERNEL_INIT_LOG("VFS: ERROR: Invalid name pointer: %p\n",
                        (void *)fs->name);
        return -1;
    }
    
    cur = registered_fs;
    while (cur) {
        if (strcmp(cur->name, fs->name) == 0) {
            KERNEL_INIT_LOG("VFS: WARNING: Filesystem '%s' already registered\n",
                            fs->name);
            return -1;
        }
        cur = cur->next;
    }
    
    fs->next = registered_fs;
    registered_fs = fs;
    
    KERNEL_INIT_LOG("VFS: Registered filesystem: %s\n", fs->name);
    return 0;
}

int vfs_unregister_fs(const char *name) {
    if (!name) return -1;
    
    vfs_fs_type_t **pp = &registered_fs;
    while (*pp) {
        if (strcmp((*pp)->name, name) == 0) {
            *pp = (*pp)->next;
            return 0;
        }
        pp = &(*pp)->next;
    }
    return -1;
}

static int vfs_fs_type_valid(vfs_fs_type_t *fs) {
    uintptr_t p;
    uintptr_t n;
    if (!fs) return 0;
    p = (uintptr_t)fs;
    if (p < 0x1000) return 0;
    n = (uintptr_t)fs->name;
    if (n < 0x1000) return 0;
    return 1;
}

static int vfs_mount_set_strings(vfs_mount_t *mount, const char *path, const char *device) {
    size_t path_len;
    size_t device_len;
    char *strings;

    if (!mount || !path) return -1;
    path_len = strlen(path);
    device_len = device ? strlen(device) : 0;
    if (path_len > SIZE_MAX - 2 ||
        device_len > SIZE_MAX - path_len - 2) return -1;
    strings = (char *)kmalloc(path_len + device_len + 2);
    if (!strings) return -1;
    memcpy(strings, path, path_len + 1);
    memcpy(strings + path_len + 1, device ? device : "", device_len + 1);
    if (mount->path) kfree(mount->path);
    mount->path = strings;
    mount->path_length = path_len;
    mount->device = strings + path_len + 1;
    return 0;
}

static void vfs_mount_clear_strings(vfs_mount_t *mount) {
    if (!mount) return;
    if (mount->path) kfree(mount->path);
    mount->path = NULL;
    mount->path_length = 0;
    mount->device = NULL;
}

vfs_fs_type_t *vfs_find_fs(const char *name) {
    vfs_fs_type_t *cur;
    vfs_fs_type_t *slow;
    vfs_fs_type_t *fast;
    int cycle_check_started;

    if (!name) return NULL;
    cur = registered_fs;
    slow = registered_fs;
    fast = registered_fs;
    cycle_check_started = 0;
    while (cur) {
        if (!vfs_fs_type_valid(cur)) {
            printf("VFS: ERROR: Invalid fs_type at %p\n", (void*)cur);
            return NULL;
        }
        if (strcmp(cur->name, name) == 0) {
            return cur;
        }
        if (cycle_check_started && slow && fast && slow == fast) {
            printf("VFS: ERROR: vfs_find_fs loop detected\n");
            return NULL;
        }
        cur = cur->next;
        if (slow) {
            if (!vfs_fs_type_valid(slow)) return NULL;
            slow = slow->next;
        }
        if (fast) {
            if (!vfs_fs_type_valid(fast)) return NULL;
            fast = fast->next;
            if (fast) {
                if (!vfs_fs_type_valid(fast)) return NULL;
                fast = fast->next;
            }
        }
        cycle_check_started = 1;
    }
    return NULL;
}

static const char *vfs_detect_fs(const char *device) {
    uint64_t port_idx;
    uint64_t part_start;
    uint8_t *buf;
    uint16_t ext_magic;
    extern uint64_t devfs_get_partition_start(vfs_node_t *node);
    vfs_node_t *dev_node;
    blkdev_t *dev BLKDEV_REF = NULL;


    if (!device || device[0] == '\0')
        return NULL;

    dev_node = vfs_namei(device);
    if (!dev_node)
        return NULL;
    if ((dev_node->flags & VFS_TYPE_MASK) != VFS_BLOCKDEVICE)
        return NULL;

    port_idx = dev_node->inode;
    part_start = devfs_get_partition_start(dev_node);

    dev = blkdev_get(port_idx);
    if (!dev)
        return NULL;

    buf = (uint8_t *)slab_page_alloc(PAGE_SIZE);
    if (!buf)
        return NULL;

    if (blkdev_read(dev, part_start, 8, buf) != 0) {
        slab_page_free(buf, PAGE_SIZE);
        return NULL;
    }

    ext_magic = *(uint16_t *)(buf + 1024 + 56);
    if (ext_magic == 0xEF53) {
        slab_page_free(buf, PAGE_SIZE);
        return "ext4";
    }
    if (!memcmp(buf + 3, "EXFAT   ", 8)) {
        slab_page_free(buf, PAGE_SIZE);
        return "exfat";
    }

    slab_page_free(buf, PAGE_SIZE);
    return NULL;
}

static int vfs_mount_locked(const char *device, const char *mountpoint,
                             const char *fs_type, uint64_t flags, const char *data) {
    int slot;
    int i;
    const char *end;
    const char *base;
    size_t n;
    char *parent_path;
    const char *detected_fs;
    vfs_node_t *existing;
    vfs_node_t *parent_node;
    vfs_fs_type_t *fs;
    vfs_node_t *root;
    vfs_mnt_ns_t *ns;
    
    
    if (!mountpoint || !fs_type) {
        return -1;
    }

    ns = vfs_task_ns();
    for (i = 0; i < ns->capacity; i++) {
        if (ns->mounts[i].in_use) {
            if (device && device[0] == '/' && strcmp(ns->mounts[i].device, device) == 0) {
                printf("VFS: %s is already mounted on %s\n", device, ns->mounts[i].path);
                return -1;
            }
            if (strcmp(ns->mounts[i].path, mountpoint) == 0) {
                printf("VFS: %s already has a filesystem mounted\n", mountpoint);
                return -1;
            }
        }
    }

    if (strcmp(fs_type, "auto") == 0) {
        detected_fs = vfs_detect_fs(device);
        if (!detected_fs) {
            printf("VFS: Auto-detect: no recognized filesystem on %s\n",
                   device ? device : "(none)");
            return -1;
        }
        printf("VFS: Auto-detect: detected %s on %s\n", detected_fs,
               device ? device : "(none)");
        fs_type = detected_fs;
    }
    
    if (strncmp(fs_type, "fuse.", 5) == 0) fs_type = "fuse";

    fs = vfs_find_fs(fs_type);
    if (!fs || !vfs_fs_type_valid(fs)) {
        return -1;
    }
    
    if (!fs->mount && !fs->mount_data) {
        return -1;
    }
    
    if (fs->mount && (uintptr_t)fs->mount < 0x1000) {
        return -1;
    }
    
    slot = -1;
    for (i = 0; i < ns->capacity; i++) {
        if (!ns->mounts[i].in_use) {
            slot = i;
            break;
        }
    }
    
    if (slot < 0) {
        i = ns->capacity;
        if (vfs_grow_mounts(ns) == 0) slot = i;
    }

    if (slot < 0) {
        printf("VFS: Mount table full\n");
        return -1;
    }

    if (vfs_mount_set_strings(&ns->mounts[slot], mountpoint, device) != 0) {
        return -1;
    }
    
    root = fs->mount_data ? fs->mount_data(device, mountpoint, data) :
                            fs->mount(device, mountpoint);
    if (!root) {
        vfs_mount_clear_strings(&ns->mounts[slot]);
        return -1;
    }
    
    existing = vfs_namei(mountpoint);
    if (existing && existing != vfs_root) {
        existing->flags |= VFS_MOUNTPOINT;
        __atomic_add_fetch(&existing->ref_count, 1, __ATOMIC_ACQ_REL);
        ns->mounts[slot].covered = existing;
    } else if (existing) {
        root->flags |= VFS_MOUNTPOINT;
    }

    ns->mounts[slot].device_id =
        __atomic_fetch_add(&vfs_next_mount_id, 1, __ATOMIC_RELAXED);
    ns->mounts[slot].expiry_marked = 0;
    ns->mounts[slot].in_use = 1;
    ns->mounts[slot].flags = flags | (fs->mount_flags ? fs->mount_flags(root) : 0);
    ns->mounts[slot].root = root;
    ns->mounts[slot].fs_type = fs;
    
    root->parent = vfs_root;
    
    if (mountpoint[0] == '/' && !(mountpoint[0] == '/' && mountpoint[1] == '\0')) {
        end = mountpoint + strlen(mountpoint);
        while (end > mountpoint + 1 && end[-1] == '/') {
            end--;
        }
        base = end;
        while (base > mountpoint && base[-1] != '/') {
            base--;
        }
        if (base < end) {
            n = (size_t)(end - base);
            if (vfs_node_set_name_n(root, base, n) != 0) {
                if (fs->unmount) fs->unmount(root);
                ns->mounts[slot].in_use = 0;
                ns->mounts[slot].root = NULL;
                ns->mounts[slot].fs_type = NULL;
                vfs_mount_clear_strings(&ns->mounts[slot]);
                return -1;
            }
            
            n = (size_t)(base - mountpoint);
            if (n == 0) n = 1;
            parent_path = (char *)kmalloc(n + 1);
            if (!parent_path) {
                if (fs->unmount) fs->unmount(root);
                ns->mounts[slot].in_use = 0;
                ns->mounts[slot].root = NULL;
                ns->mounts[slot].fs_type = NULL;
                vfs_mount_clear_strings(&ns->mounts[slot]);
                return -1;
            }
            memcpy(parent_path, mountpoint, n);
            if (n > 1 && parent_path[n - 1] == '/')
                parent_path[n - 1] = '\0';
            else
                parent_path[n] = '\0';
            parent_node = vfs_namei(parent_path);
            kfree(parent_path);
            if (parent_node)
                root->parent = parent_node;
            
            existing = root_finddir(vfs_root, vfs_node_name(root));
            (void)existing;
        }
    }
    
    printf("VFS: Mounted %s on %s (type: %s)\n", 
           device ? device : "(none)", mountpoint, fs_type);
    
    return 0;
}

int vfs_mount_flags(const char *device, const char *mountpoint, const char *fs_type,
                    uint64_t flags, const char *data) {
    int result;

    mutex_lock(&vfs_mount_lock);
    result = vfs_mount_locked(device, mountpoint, fs_type, flags, data);
    mutex_unlock(&vfs_mount_lock);
    return result;
}

int vfs_mount(const char *device, const char *mountpoint, const char *fs_type) {
    return vfs_mount_flags(device, mountpoint, fs_type, 0, NULL);
}

uint64_t vfs_readonly_mount_flags(vfs_node_t *root) {
    (void)root;
    return VFS_MS_RDONLY;
}

static int vfs_path_within_mount(const char *path, const char *mountpoint,
                                 size_t length) {
    return path && !strncmp(path, mountpoint, length) &&
           (!path[length] || path[length] == '/');
}

static int vfs_mount_has_task_paths(vfs_mnt_ns_t *ns, const char *mountpoint,
                                    size_t length) {
    task_t *task;
    const char *relative;
    size_t root_length;
    int busy;

    busy = 0;
    lock_scheduler();
    for (task = all_tasks_head; task; task = task->all_next) {
        if (task->state == TASK_DEAD ||
            (task->mnt_ns ? task->mnt_ns : &vfs_init_ns) != ns) continue;
        if (vfs_path_within_mount(task->root, mountpoint, length)) {
            busy = 1;
            break;
        }
        relative = mountpoint;
        if (task->root) {
            root_length = strlen(task->root);
            if (!vfs_path_within_mount(mountpoint, task->root, root_length)) continue;
            relative += root_length;
        }
        if (vfs_path_within_mount(task->cwd, relative, strlen(relative))) {
            busy = 1;
            break;
        }
    }
    unlock_scheduler();
    return busy;
}

static int vfs_unmount_locked(const char *mountpoint, vfs_node_t *node,
                               unsigned int flags) {
    vfs_mnt_ns_t *ns;
    vfs_mount_t *mount;
    int i;
    int j;
    int ret;
    
    ns = vfs_task_ns();
    for (i = 0; i < ns->capacity; i++) {
        if (ns->mounts[i].in_use && (node ? ns->mounts[i].root == node :
            !strcmp(ns->mounts[i].path, mountpoint))) {
            mount = &ns->mounts[i];
            mountpoint = mount->path;
            if (flags) {
                if (mount->path_length == 1 && mountpoint[0] == '/') return -EBUSY;
                if (!mount->fs_type || strcmp(mount->fs_type->name, "tmpfs"))
                    return -EOPNOTSUPP;
                for (j = 0; j < ns->capacity; j++) {
                    if (j != i && ns->mounts[j].in_use &&
                        vfs_path_within_mount(ns->mounts[j].path, mountpoint,
                                              mount->path_length))
                        return -EBUSY;
                }
                if (vfs_mount_has_task_paths(ns, mountpoint, mount->path_length))
                    return -EBUSY;
                if (!(flags & VFS_MNT_DETACH) && ramfs_mount_busy(mount->root))
                    return -EBUSY;
                if ((flags & VFS_MNT_EXPIRE) &&
                    !__atomic_exchange_n(&mount->expiry_marked, 1, __ATOMIC_ACQ_REL))
                    return -EAGAIN;
            }
            copy_file_range_release_mount(ns->mounts[i].root);
            overlay_flush_cache();
            squashfs_flush_cache();
            heap_reclaim_unused();
            inotify_invalidate_mount(&ns->mounts[i]);
            if (ns->mounts[i].fs_type && ns->mounts[i].fs_type->unmount) {
                ret = ns->mounts[i].fs_type->unmount(ns->mounts[i].root);
                if (ret != 0) {
                    return ret;
                }
            }
            if (ns->mounts[i].covered) {
                ns->mounts[i].covered->flags &= ~VFS_MOUNTPOINT;
                vfs_close(ns->mounts[i].covered);
                ns->mounts[i].covered = NULL;
            }
            if (flags & VFS_MNT_DETACH)
                __atomic_fetch_or(&mount->root->flags, VFS_DETACHED_ROOT |
                    ((uint32_t)(mount->flags & 15u) << VFS_DETACHED_FLAGS_SHIFT),
                    __ATOMIC_RELEASE);
            
            printf("VFS: Unmounted %s\n", mountpoint);
            ns->mounts[i].in_use = 0;
            vfs_mount_clear_strings(&ns->mounts[i]);
            ns->mounts[i].root = NULL;
            ns->mounts[i].fs_type = NULL;
            
            overlay_flush_cache();
            squashfs_flush_cache();
            kstack_reclaim_unused();
            heap_reclaim_unused();
            pfa_ref_gc();
            return 0;
        }
    }
    
    return -EINVAL;
}

int vfs_unmount(const char *mountpoint) {
    int result;

    if (!mountpoint) return -EINVAL;
    mutex_lock(&vfs_mount_lock);
    result = vfs_unmount_locked(mountpoint, NULL, 0);
    mutex_unlock(&vfs_mount_lock);
    return result;
}

int vfs_unmount_path(const char *path, unsigned int flags) {
    vfs_node_t *node;
    int result;

    mutex_lock(&vfs_mount_lock);
    node = vfs_namei_lookup(path, !(flags & VFS_UMOUNT_NOFOLLOW), 0, 0, &result);
    if (node) {
        result = VFS_GET_TYPE(node->flags) == VFS_SYMLINK ? -EINVAL : 0;
        vfs_release(node);
        if (!result) result = vfs_unmount_locked(NULL, node, flags & ~VFS_UMOUNT_NOFOLLOW);
    }
    mutex_unlock(&vfs_mount_lock);
    return result;
}

int KERNEL_INIT vfs_remove_mount(const char *mountpoint) {
    vfs_mnt_ns_t *ns;
    int i;

    if (!mountpoint) return -1;

    ns = vfs_task_ns();
    for (i = 0; i < ns->capacity; i++) {
        if (ns->mounts[i].in_use && strcmp(ns->mounts[i].path, mountpoint) == 0) {
            ns->mounts[i].in_use = 0;
            vfs_mount_clear_strings(&ns->mounts[i]);
            ns->mounts[i].root = NULL;
            ns->mounts[i].fs_type = NULL;
            return 0;
        }
    }

    return -1;
}

uint64_t vfs_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    uint64_t read;

    if (!node || !buffer || !node->read) return 0;
    read = node->read(node, offset, size, buffer);
    if (read <= size && VFS_GET_TYPE(node->flags) == VFS_FILE)
        pfa_copy_mapped_file(node, offset, read, buffer, 0);
    if (read && read <= size) inotify_notify(node, 0x00000001U, NULL);
    return read;
}

int vfs_seek_sparse(vfs_node_t *node, uint64_t *offset, int whence) {
    uint64_t length;
    uint64_t position;
    uint64_t found;
    uint64_t dirty;
    uint64_t limit;
    int result;

    position = *offset;
    length = __atomic_load_n(&node->length, __ATOMIC_RELAXED);
    if (position >= length) return -ENXIO;
    if (!node->ops || !node->ops->seek_sparse) {
        if (whence == VFS_SEEK_HOLE) *offset = length;
        return 0;
    }
    for (;;) {
        found = position;
        result = node->ops->seek_sparse(node, &found, whence);
        if (whence == VFS_SEEK_DATA &&
            (result == 0 || result == -ENXIO)) {
            limit = result == 0 ? found : length;
            dirty = pfa_find_dirty_file_data(node, position, limit);
            if (dirty < limit) {
                found = dirty;
                result = 0;
            }
        }
        if (result < 0) return result;
        if (whence == VFS_SEEK_DATA || found >= length ||
            pfa_find_dirty_file_data(node, found, found + 1) != found)
            break;
        position = (found & ~(PAGE_SIZE - 1)) + PAGE_SIZE;
        if (position >= length) {
            found = length;
            break;
        }
    }
    *offset = found;
    return 0;
}

uint64_t vfs_read_phys_page(vfs_node_t *node, uint64_t offset, uint64_t size,
                            uint64_t phys_addr, uint64_t phys_offset) {
    extern void *pt_direct_ptr(uint64_t phys_addr);
    uint64_t scratch_phys;
    uint64_t result;
    uint8_t *page;

    if (!node || !phys_addr) return 0;
    if (phys_offset > PAGE_SIZE || size > PAGE_SIZE - phys_offset) return 0;
    if (size == 0) return 0;
    scratch_phys = 0;
    page = (uint8_t *)pt_direct_ptr(phys_addr);
    if (!page) {
        scratch_phys = (uint64_t)pmm_alloc_mapped_page();
        if (!scratch_phys) {
            pmm_zero_page_phys(phys_addr);
            return 0;
        }
        page = (uint8_t *)(uintptr_t)(scratch_phys + KERNEL_VMA);
    }
    result = vfs_read(node, offset, size, page + phys_offset);
    if (result > size) result = 0;
    memset(page, 0, phys_offset);
    memset(page + phys_offset + result, 0, PAGE_SIZE - phys_offset - result);
    if (scratch_phys) {
        pmm_copy_to_page_phys(phys_addr, 0, page, PAGE_SIZE);
        pfa_free(scratch_phys);
    }
    return result;
}

static int vfs_lock_inplace_write(task_fd_io_t *io, vfs_node_t *node,
                                  uint64_t offset, uint64_t size) {
    if (!ext4_inplace_write_range(node, offset, size)) return 0;
    task_fd_io_begin_node_range(io, node, offset, offset + size);
    if (ext4_inplace_write_range(node, offset, size)) return 1;
    task_fd_io_end(io);
    io->start = 0;
    io->end = 0;
    return 0;
}

uint64_t vfs_write(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    task_fd_io_t access __attribute__((cleanup(task_fd_io_end))) = {0};
    uint64_t written;
    int nested;
    int inplace;

    if (!node || !buffer || !node->write) return 0;
    inplace = vfs_lock_inplace_write(&io, node, offset, size);
    nested = node->ops && node->ops->writeback;
    if (!inplace) {
        task_fd_io_begin_node(&io, node);
        if (!nested) task_fd_io_begin_node_access(&access, node);
    }
    written = node->write(node, offset, size, buffer);
    if (written && written <= size) {
        if (nested) task_fd_io_begin_node_access(&access, node);
        if (VFS_GET_TYPE(node->flags) == VFS_FILE)
            pfa_copy_mapped_file(node, offset, written, buffer, 1);
        inotify_notify(node, 0x00000002U, NULL);
    }
    return written;
}

int vfs_truncate(vfs_node_t *node, uint64_t size) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    task_fd_io_t access __attribute__((cleanup(task_fd_io_end))) = {0};
    uint64_t previous;
    uint64_t length;
    int result;

    if (!node || !node->ops || !node->ops->truncate) return -EOPNOTSUPP;
    task_fd_io_begin_node(&io, node);
    task_fd_io_begin_node_access(&access, node);
    previous = node->length;
    result = node->ops->truncate(node, size);
    length = node->length;
    if (length < previous &&
        (__atomic_load_n(&node->flags, __ATOMIC_ACQUIRE) & VFS_MMAP)) {
        pfa_zero_mapped_file_tail(node, length);
        task_fd_io_end(&access);
        task_invalidate_file_mappings(node, length);
        task_fd_io_end(&io);
        pfa_collect_file_pages();
    }
    return result;
}

uint64_t vfs_writeback(vfs_node_t *node, uint64_t offset, uint64_t size,
                       uint8_t *buffer) {
    task_fd_io_t access __attribute__((cleanup(task_fd_io_end))) = {0};
    write_type_t write;
    uint64_t written;

    task_fd_io_begin_node_access(&access, node);
    if (offset >= node->length) return 0;
    if (size > node->length - offset) size = node->length - offset;
    write = node->ops && node->ops->writeback ? node->ops->writeback : node->write;
    if (!write) return (uint64_t)-EIO;
    written = write(node, offset, size, buffer);
    if (written && written <= size) inotify_notify(node, 0x00000002U, NULL);
    return written;
}

int vfs_write_mapped(vfs_node_t *node, uint64_t offset, uint64_t size,
                     uint64_t pml4, uint64_t address, uint8_t **buffer) {
    task_fd_io_t access __attribute__((cleanup(task_fd_io_end))) = {0};

    task_fd_io_begin_node_access(&access, node);
    if (offset >= node->length) return 0;
    if (size > node->length - offset) size = node->length - offset;
    if (!*buffer) {
        *buffer = slab_page_alloc(PAGE_SIZE);
        if (!*buffer) return -ENOMEM;
    }
    vmm_read_from_pml4(pml4, address, *buffer, size);
    return vfs_writeback(node, offset, size, *buffer) == size ? 0 : -EIO;
}

uint64_t vfs_transfer_window_size(vfs_node_t *node) {
    vfs_node_t *backing;
    uint64_t size;

    if (!node) return 0;
    backing = overlay_get_backing_node(node);
    if (!backing) backing = node;
    size = squashfs_transfer_window_size(backing);
    if (size != 0) return size;
    return 65536;
}

int vfs_transfer_reuse_supported(vfs_node_t *node) {
    vfs_node_t *backing;

    if (!node) return 0;
    backing = overlay_get_backing_node(node);
    if (!backing) backing = node;
    return squashfs_transfer_window_size(backing) != 0;
}

uint64_t vfs_transfer_read(vfs_node_t *node, uint64_t offset, uint64_t size,
                           uint8_t *buffer, uint64_t capacity) {
    vfs_node_t *backing;
    uint64_t window_size;

    if (!node || !buffer || capacity == 0) return 0;
    if (size > capacity) size = capacity;
    backing = overlay_get_backing_node(node);
    if (!backing) backing = node;
    window_size = squashfs_transfer_window_size(backing);
    if (window_size != 0)
        return squashfs_transfer_read(backing, offset, size, buffer,
                                      capacity);
    return vfs_read(node, offset, size, buffer);
}

uint64_t vfs_transfer_read_view(vfs_node_t *node, uint64_t offset,
                                uint64_t size,
                                struct squashfs_transfer_cache *cache,
                                uint8_t **view) {
    vfs_node_t *backing;
    uint64_t window_size;

    if (!node || !cache || !view) return 0;
    backing = overlay_get_backing_node(node);
    if (!backing) backing = node;
    window_size = squashfs_transfer_window_size(backing);
    if (window_size == 0) return 0;
    if (size > cache->data_capacity) size = cache->data_capacity;
    return squashfs_transfer_read_view(backing, offset, size, cache, view);
}

uint64_t vfs_transfer_write(vfs_node_t *node, uint64_t offset, uint64_t size,
                            uint8_t *buffer, uint8_t *scratch,
                            uint64_t scratch_capacity) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    task_fd_io_t access __attribute__((cleanup(task_fd_io_end))) = {0};
    uint64_t written;

    if (!node || !buffer) return 0;
    if (!vfs_lock_inplace_write(&io, node, offset, size)) {
        task_fd_io_begin_node(&io, node);
        task_fd_io_begin_node_access(&access, node);
    }
    written = ext4_transfer_write(node, offset, size, buffer, scratch,
                                  scratch_capacity);
    if (written != UINT64_MAX) {
        if (written && written <= size) {
            pfa_copy_mapped_file(node, offset, written, buffer, 1);
            inotify_notify(node, 0x00000002U, NULL);
        }
        return written;
    }
    task_fd_io_end(&access);
    return vfs_write(node, offset, size, buffer);
}

void vfs_pin(vfs_node_t *node) {
    if (!node) return;
    __atomic_add_fetch(&node->ref_count, 1, __ATOMIC_ACQ_REL);
    vfs_lookup_hazard_clear(node);
}

void vfs_unpin(vfs_node_t *node) {
    if (node && __atomic_sub_fetch(&node->ref_count, 1, __ATOMIC_ACQ_REL) == 0)
        vfs_release(node);
}

void vfs_open(vfs_node_t *node, uint64_t flags) {
    open_type_t open;
    uintptr_t open_addr;

    if (!node) return;
    vfs_pin(node);
    open = node->open;
    open_addr = (uintptr_t)open;
    if (open && open_addr >= KERNEL_VMA) open(node, flags);
}

void vfs_close(vfs_node_t *node) {
    close_type_t close;
    int generic_owned;
    int callback_owns_node;
    uintptr_t close_addr;
    uint64_t refs;
    int decremented;

    if (!node) return;
    vfs_lookup_hazard_clear(node);

    decremented = 0;
    refs = __atomic_load_n(&node->ref_count, __ATOMIC_ACQUIRE);
    while (refs > 0) {
        if (__atomic_compare_exchange_n(&node->ref_count, &refs, refs - 1, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            refs--;
            decremented = 1;
            break;
        }
    }
    if (!decremented) return;

    generic_owned = (node->flags & VFS_DYNAMIC) && !(node->flags & VFS_EMBEDDED);
    callback_owns_node = (node->flags & VFS_EMBEDDED) != 0;

    close = node->close;
    close_addr = (uintptr_t)close;
    if (close && close_addr >= KERNEL_VMA) {
        close(node);
        if (callback_owns_node) return;
    }

    refs = __atomic_load_n(&node->ref_count, __ATOMIC_ACQUIRE);
    if (generic_owned && refs == 0 && node->private_data == NULL) {
        kfree(node);
    }
}

void vfs_lookup_hazard_set(vfs_node_t *node) {
    task_t *task;

    task = current_task;
    if (!task) return;
    __atomic_store_n(&task->vfs_lookup_node, node, __ATOMIC_RELEASE);
}

void vfs_lookup_hazard_clear(vfs_node_t *node) {
    task_t *task;
    void *expected;

    task = current_task;
    if (!task) return;
    expected = node;
    __atomic_compare_exchange_n(&task->vfs_lookup_node, &expected, NULL, 0,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

int vfs_lookup_hazard_contains(vfs_node_t *node) {
    task_t *task;
    int found;

    if (!node) return 0;
    task = current_task;
    if (task &&
        __atomic_load_n(&task->vfs_lookup_node, __ATOMIC_ACQUIRE) == node)
        return 1;
    found = 0;
    lock_scheduler();
    task = all_tasks_head;
    while (task) {
        if (__atomic_load_n(&task->vfs_lookup_node, __ATOMIC_ACQUIRE) == node) {
            found = 1;
            break;
        }
        task = task->all_next;
    }
    unlock_scheduler();
    return found;
}

static dirent_t mount_child_dirent;


static dirent_t *vfs_readdir_mount_children(vfs_node_t *node, uint64_t mount_index) {
    char *dir_path;
    size_t dir_len;
    int i;
    uint64_t count;
    const char *child_name;
    size_t child_len;
    int is_dup;
    uint64_t fi;
    dirent_t *fs_entry;
    vfs_mnt_ns_t *ns;

    if (node == vfs_root)
        return NULL;

    dir_path = vfs_get_path_alloc(node);
    if (!dir_path) return NULL;

    dir_len = strlen(dir_path);
    if (dir_len > 1 && dir_path[dir_len - 1] == '/') {
        dir_path[--dir_len] = '\0';
    }

    count = 0;
    ns = vfs_task_ns();
    for (i = 0; i < ns->capacity; i++) {
        if (!ns->mounts[i].in_use)
            continue;
        if (strncmp(ns->mounts[i].path, dir_path, dir_len) != 0)
            continue;
        if (ns->mounts[i].path[dir_len] != '/')
            continue;
        child_name = ns->mounts[i].path + dir_len + 1;
        if (strchr(child_name, '/') != NULL)
            continue;
        if (*child_name == '\0')
            continue;
        if (node->readdir) {
            is_dup = 0;
            for (fi = 0; ; fi++) {
                fs_entry = node->readdir(node, fi);
                if (!fs_entry)
                    break;
                if (strcmp(vfs_dirent_name(fs_entry), child_name) == 0) {
                    is_dup = 1;
                    break;
                }
            }
            if (is_dup)
                continue;
        }
        if (count == mount_index) {
            child_len = strlen(child_name);
            if (vfs_dirent_set_name_n(&mount_child_dirent, child_name, child_len) != 0) {
                kfree(dir_path);
                return NULL;
            }
            mount_child_dirent.inode = i;
            mount_child_dirent.type = VFS_DIRECTORY;
            kfree(dir_path);
            return &mount_child_dirent;
        }
        count++;
    }

    kfree(dir_path);
    return NULL;
}

static int vfs_has_mount_children(vfs_node_t *node) {
    char *dir_path;
    size_t dir_len;
    const char *child_name;
    vfs_mnt_ns_t *ns;
    int i;

    if (node == vfs_root)
        return 0;
    dir_path = vfs_get_path_alloc(node);
    if (!dir_path) return 0;
    dir_len = strlen(dir_path);
    if (dir_len > 1 && dir_path[dir_len - 1] == '/')
        dir_path[--dir_len] = '\0';
    ns = vfs_task_ns();
    for (i = 0; i < ns->capacity; i++) {
        if (!ns->mounts[i].in_use)
            continue;
        if (strncmp(ns->mounts[i].path, dir_path, dir_len) != 0)
            continue;
        if (ns->mounts[i].path[dir_len] != '/')
            continue;
        child_name = ns->mounts[i].path + dir_len + 1;
        if (*child_name != '\0' && strchr(child_name, '/') == NULL) {
            kfree(dir_path);
            return 1;
        }
    }
    kfree(dir_path);
    return 0;
}

dirent_t *vfs_readdir(vfs_node_t *node, uint64_t index) {
    uint64_t fs_count;
    dirent_t *result;

    if (!node) return NULL;

    if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY &&
        (node->flags & VFS_MOUNTPOINT) == 0) {
        return NULL;
    }
    
    if (node->readdir) {
        result = node->readdir(node, index);
        if (result)
            return result;
        if (!vfs_has_mount_children(node))
            return NULL;
        for (fs_count = 0; fs_count < index; fs_count++) {
            if (!node->readdir(node, fs_count))
                break;
        }
        return vfs_readdir_mount_children(node, index - fs_count);
    }
    
    return vfs_readdir_mount_children(node, index);
}

int vfs_readdir_copy(vfs_node_t *node, uint64_t index, dirent_t *entry) {
    const char *name;
    dirent_t *result;
    int status;

    if (!node || !entry) return -1;
    mutex_lock(&vfs_lock);
    result = vfs_readdir(node, index);
    status = -1;
    if (result) {
        name = vfs_dirent_name(result);
        memset(entry, 0, sizeof(*entry));
        if (vfs_dirent_set_name(entry, name) == 0) {
            entry->inode = result->inode;
            entry->type = result->type;
            status = 0;
        }
    }
    mutex_unlock(&vfs_lock);
    return status;
}

int vfs_readdir_next_copy(vfs_node_t *node, uint64_t *cookie,
                          dirent_t *entry) {
    const char *name;
    dirent_t *result;
    int status;

    if (!node || !cookie || !entry) return -1;
    mutex_lock(&vfs_lock);
    if (node->ops && node->ops->readdir_next && !vfs_has_mount_children(node)) {
        mutex_unlock(&vfs_lock);
        return node->ops->readdir_next(node, cookie, entry);
    }
    result = vfs_readdir(node, *cookie);
    if (result) {
        (*cookie)++;
        name = vfs_dirent_name(result);
        entry->inode = result->inode;
        entry->type = result->type;
        if (vfs_dirent_set_name(entry, name) != 0) {
            result = NULL;
            status = VFS_READDIR_NOMEM;
        } else {
            status = 0;
        }
    } else {
        status = VFS_READDIR_END;
    }
    mutex_unlock(&vfs_lock);
    return status;
}

vfs_node_t *vfs_finddir(vfs_node_t *node, const char *name) {
    char *path;
    const char *mounted;
    vfs_mnt_ns_t *ns;
    size_t dir_len;
    int i;
    vfs_node_t *result;

    if (!node || !name) return NULL;
    if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY && (node->flags & VFS_MOUNTPOINT) == 0) return NULL;
    if (node->finddir) {
        if ((uintptr_t)node->finddir < 0x1000) {
            return NULL;
        }
        result = node->finddir(node, name);
        if (result)
            return result;
    }

    if (node == vfs_root)
        return NULL;

    path = vfs_get_path_alloc(node);
    if (!path) return NULL;

    dir_len = strlen(path);
    if (dir_len > 1 && path[dir_len - 1] == '/') {
        path[--dir_len] = '\0';
    }

    ns = vfs_task_ns();
    result = NULL;
    for (i = 0; i < ns->capacity; i++) {
        if (!ns->mounts[i].in_use) continue;
        mounted = ns->mounts[i].path;
        if (strncmp(mounted, path, dir_len) == 0 && mounted[dir_len] == '/' &&
            strcmp(mounted + dir_len + 1, name) == 0) {
            result = ns->mounts[i].root;
            break;
        }
    }
    kfree(path);
    return result;
}

int vfs_create(vfs_node_t *parent, const char *name, uint64_t flags) {
    create_type_t create;
    int result;

    if (!parent || !name) return -1;
    if (VFS_GET_TYPE(parent->flags) != VFS_DIRECTORY) return -1;
    if (parent->flags & VFS_UNLINKED) return -ENOENT;
    create = parent->ops ? parent->ops->create : NULL;
    if (create) {
        result = create(parent, name, flags);
        if (result == 0)
            inotify_notify(parent, 0x00000100U, name);
        return result;
    }
    return -1;
}

int vfs_unlink(vfs_node_t *parent, const char *name) {
    unlink_type_t unlink;
    vfs_node_t *target;
    uint64_t links;
    uint64_t blocks;
    uint32_t mask;
    int result;

    if (!parent || !name) return -1;
    if (VFS_GET_TYPE(parent->flags) != VFS_DIRECTORY) return -1;
    unlink = parent->ops ? parent->ops->unlink : NULL;
    if (unlink) {
        target = vfs_finddir(parent, name);
        vfs_open(target, 0);
        result = unlink(parent, name);
        if (result == 0) {
            mask = 0x00000200U;
            if (target) {
                if (VFS_GET_TYPE(target->flags) == VFS_DIRECTORY) mask |= 0x40000000U;
                __atomic_fetch_or(&target->flags, VFS_UNLINKED, __ATOMIC_RELEASE);
                links = target->flags & VFS_LINGER_PARENT ?
                        ramfs_node_link_count(target) : 0;
                blocks = 0;
                if (target->ops && target->ops->stat_usage)
                    target->ops->stat_usage(target, &links, &blocks);
                if (!links || VFS_GET_TYPE(target->flags) == VFS_DIRECTORY)
                    inotify_invalidate_node(target);
            }
            inotify_notify(parent, mask, name);
        }
        vfs_close(target);
        return result;
    }
    return -1;
}

int vfs_unlink_checked(vfs_node_t *parent, const char *name, int remove_directory) {
    vfs_node_t *target;
    int is_directory;
    int result;

    if (!parent || !name) return -2;
    __atomic_add_fetch(&parent->ref_count, 1, __ATOMIC_ACQ_REL);
    target = vfs_finddir(parent, name);
    if (!target) {
        result = -2;
    } else {
        is_directory = VFS_GET_TYPE(target->flags) == VFS_DIRECTORY;
        result = target->flags & VFS_MOUNTPOINT ? -EBUSY : 0;
        vfs_release(target);
        if (!result) {
            if (remove_directory && !is_directory)
                result = -ENOTDIR;
            else if (!remove_directory && is_directory)
                result = -EISDIR;
            else
                result = vfs_unlink(parent, name);
        }
    }
    vfs_lookup_hazard_set(parent);
    __atomic_sub_fetch(&parent->ref_count, 1, __ATOMIC_ACQ_REL);
    return result;
}

int vfs_mkdir(vfs_node_t *parent, const char *name, uint64_t perms) {
    mkdir_type_t mkdir;
    int result;

    if (!parent || !name) return -1;
    if (VFS_GET_TYPE(parent->flags) != VFS_DIRECTORY) return -1;
    mkdir = parent->ops ? parent->ops->mkdir : NULL;
    if (mkdir) {
        result = mkdir(parent, name, perms);
        if (result == 0)
            inotify_notify(parent, 0x40000100U, name);
        return result;
    }
    return -1;
}

static int vfs_prepare_cwd_move(vfs_node_t *source, vfs_node_t *parent,
                                const char *name, struct task_cwd_move **moves) {
    char *from;
    char *to;
    char *parent_path;
    size_t from_len;
    size_t parent_len;
    size_t name_len;
    int result;

    if (VFS_GET_TYPE(source->flags) != VFS_DIRECTORY) return 0;
    from = vfs_get_path_alloc(source);
    parent_path = vfs_get_path_alloc(parent);
    to = NULL;
    result = -ENOMEM;
    if (from && parent_path) {
        from_len = strlen(from);
        if (!strncmp(parent_path, from, from_len) &&
            (!parent_path[from_len] || parent_path[from_len] == '/')) {
            result = -EINVAL;
            goto out;
        }
        parent_len = strlen(parent_path);
        name_len = strlen(name);
        if (name_len <= SIZE_MAX - parent_len - 2)
            to = kmalloc(parent_len + name_len + 2);
        if (to) {
            memcpy(to, parent_path, parent_len);
            if (to[parent_len - 1] != '/') to[parent_len++] = '/';
            memcpy(to + parent_len, name, name_len + 1);
            if (!task_prepare_cwd_move(from, to, moves)) result = 0;
        }
    }

out:
    kfree(from);
    kfree(to);
    kfree(parent_path);
    return result;
}

int vfs_rename(vfs_node_t *old_parent, const char *old_name,
               vfs_node_t *new_parent, const char *new_name, unsigned int flags) {
    rename_type_t rename;
    vfs_node_t *root;
    vfs_node_t *source;
    vfs_node_t *old_watch;
    vfs_node_t *new_watch;
    struct task_cwd_move *moves;
    vfs_mount_t *source_mount;
    int result;

    if (!old_parent || !old_name || !new_parent || !new_name ||
        !strcmp(old_name, ".") || !strcmp(old_name, "..") ||
        !strcmp(new_name, ".") || !strcmp(new_name, "..")) return -EINVAL;
    old_watch = old_parent;
    new_watch = new_parent;
    if (old_parent == vfs_root || new_parent == vfs_root) {
        root = root_mount_root();
        if (root) {
            if (old_parent == vfs_root) old_parent = root;
            if (new_parent == vfs_root) new_parent = root;
        }
    }
    if (VFS_GET_TYPE(old_parent->flags) != VFS_DIRECTORY ||
        VFS_GET_TYPE(new_parent->flags) != VFS_DIRECTORY) return -ENOTDIR;
    rename = old_parent->ops ? old_parent->ops->rename : NULL;
    if (!rename || vfs_get_mount_for_node(old_parent) !=
                   vfs_get_mount_for_node(new_parent)) return -EXDEV;
    source = vfs_finddir(old_parent, old_name);
    if (!source) return -ENOENT;
    vfs_open(source, 0);
    source_mount = vfs_get_mount_for_node(source);
    if ((source->flags & VFS_MOUNTPOINT) ||
        (source_mount && source_mount != vfs_get_mount_for_node(old_parent))) {
        vfs_close(source);
        return -EBUSY;
    }
    if (old_parent == new_parent && !strcmp(old_name, new_name)) {
        vfs_close(source);
        return flags & VFS_RENAME_NOREPLACE ? -EEXIST : 0;
    }
    moves = NULL;
    result = vfs_prepare_cwd_move(source, new_parent, new_name, &moves);
    if (!result) result = rename(old_parent, old_name, new_parent, new_name, flags);
    task_finish_cwd_move(moves, !result);
    if (!result) inotify_rename(source, old_watch, old_name, new_watch, new_name);
    vfs_close(source);
    return result;
}

static vfs_mount_t *find_mount_for_path(const char *path) {
    size_t best_len;
    int i;
    size_t len;
    vfs_mount_t *best;
    vfs_mnt_ns_t *ns;
    
    best = NULL;
    best_len = 0;
    ns = vfs_task_ns();
    for (i = 0; i < ns->capacity; i++) {
        if (!ns->mounts[i].in_use) continue;
        
        len = ns->mounts[i].path_length;
        if (len <= best_len) continue;
        if (strncmp(path, ns->mounts[i].path, len) == 0) {
            if (path[len] == '\0' || path[len] == '/' || 
                (len == 1 && ns->mounts[i].path[0] == '/')) {
                best = &ns->mounts[i];
                best_len = len;
            }
        }
    }
    return best;
}

static char *vfs_resolve_path(const char *path) {
    char *resolved;
    size_t size;

    if (!path) return NULL;
    if (path[0] != '/') return task_cwd_path(current_task, path);
    size = strlen(path) + 1;
    resolved = kmalloc(size);
    if (resolved) memcpy(resolved, path, size);
    return resolved;
}

static void vfs_normalize_path(char *path) {
    char *src;
    char *dst;
    char *comp_start;
    size_t comp_len;
    size_t length;
    int directory;
    
    if (!path || path[0] != '/') return;

    length = strlen(path);
    directory = path[length - 1] == '/' ||
                (length > 1 && path[length - 1] == '.' &&
                 path[length - 2] == '/');
    src = path;
    dst = path;
    *dst++ = '/';

    while (*src) {
        while (*src == '/') src++;
        if (*src == '\0') break;

        comp_start = src;
        while (*src && *src != '/') src++;
        comp_len = src - comp_start;

        if (comp_len == 1 && comp_start[0] == '.') continue;

        if (dst > path + 1) *dst++ = '/';
        if (dst != comp_start) memmove(dst, comp_start, comp_len);
        dst += comp_len;
    }

    if (directory && dst > path + 1) *dst++ = '/';
    *dst = '\0';
}

static int vfs_apply_task_root(char **path_ptr, int redirected_before) {
    char *path;
    char *rooted;
    const char *root;
    size_t root_len;
    size_t path_len;
    size_t position;

    if (!path_ptr || !*path_ptr) return -1;
    if (!current_task || !current_task->is_user || !current_task->root)
        return 0;
    path = *path_ptr;
    root = current_task->root;
    if (path[0] == '/' && root[0] == '/' && !root[1]) return 0;
    root_len = strlen(root);
    if (redirected_before && strncmp(path, root, root_len) == 0 &&
        (path[root_len] == '\0' || path[root_len] == '/')) return 0;
    path_len = strlen(path);
    if (root_len > SIZE_MAX - path_len - 1) return -1;
    rooted = (char *)kmalloc(root_len + path_len + 1);
    if (!rooted) return -1;
    memcpy(rooted, root, root_len);
    position = root_len;
    if (position > 1 && rooted[position - 1] == '/') position--;
    memcpy(rooted + position, path, path_len + 1);
    vfs_normalize_path(rooted);
    kfree(path);
    *path_ptr = rooted;
    return 0;
}

static char *vfs_readlink_node(vfs_node_t *node) {
    uint64_t n;
    size_t size;
    char *buf;

    if (!node || VFS_GET_TYPE(node->flags) != VFS_SYMLINK) return NULL;
    if (node->length >= SIZE_MAX) return NULL;
    size = (size_t)node->length + 1;
    if (size < 2) size = 2;
    buf = (char *)kmalloc(size);
    if (!buf) return NULL;

    n = vfs_read(node, 0, (uint64_t)(size - 1), (uint8_t *)buf);
    if (n >= size) n = (uint64_t)(size - 1);
    buf[n] = '\0';
    if (n == 0) {
        kfree(buf);
        return NULL;
    }
    return buf;
}

static char *vfs_build_symlink_path(const char *base_dir, size_t base_len,
                                    const char *target,
                                    const char *rest_raw) {
    size_t target_len;
    size_t rest_len;
    size_t length;
    size_t position;
    char *path;

    if (!base_dir || !target || !rest_raw) return NULL;
    if (target[0] == '/') base_len = 0;
    target_len = strlen(target);
    rest_len = strlen(rest_raw);
    if (base_len > SIZE_MAX - target_len - 2 ||
        rest_len > SIZE_MAX - base_len - target_len - 2) return NULL;
    length = base_len + target_len + rest_len + 2;
    path = (char *)kmalloc(length);
    if (!path) return NULL;
    position = 0;
    if (base_len) {
        memcpy(path, base_dir, base_len);
        position = base_len;
        if (position == 0 || path[position - 1] != '/') path[position++] = '/';
    }
    memcpy(path + position, target, target_len);
    position += target_len;
    memcpy(path + position, rest_raw, rest_len + 1);
    vfs_normalize_path(path);
    return path;
}


static void vfs_mount_used(vfs_mount_t *mount) {
    if (__atomic_load_n(&mount->expiry_marked, __ATOMIC_RELAXED))
        __atomic_store_n(&mount->expiry_marked, 0, __ATOMIC_RELEASE);
}

static vfs_node_t *vfs_namei_once_dynamic(char *resolved,
                                          int follow_final,
                                          int redirected_before,
                                          int real_ids,
                                          int mark_used,
                                          char **redirect,
                                          int *did_redirect, int *error) {
    char *component;
    char *target;
    char *newpath;
    char *remaining;
    char separator;
    size_t plen;
    int node_is_transient;
    int next_ephemeral;
    int i;
    vfs_mount_t *mount;
    vfs_mnt_ns_t *ns;
    vfs_node_t *node;
    vfs_node_t *next;
    size_t root_len;

    *redirect = NULL;
    *did_redirect = 0;
    if (vfs_apply_task_root(&resolved, redirected_before) != 0) {
        kfree(resolved);
        return NULL;
    }
    if (resolved[0] != '/') {
        kfree(resolved);
        return NULL;
    }
    if (squashfs_access_blocked &&
        strncmp(resolved, "/squashfs", 9) == 0 &&
        (resolved[9] == '\0' || resolved[9] == '/')) {
        kfree(resolved);
        return NULL;
    }
    if (resolved[1] == '\0') {
        kfree(resolved);
        return vfs_root;
    }

    node_is_transient = 0;
    mount = find_mount_for_path(resolved);
    if (mount && mount->root) {
        if (mark_used) vfs_mount_used(mount);
        node = mount->root;
        remaining = resolved + mount->path_length;
        if (*remaining == '/') {
            if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) goto not_directory;
            remaining++;
        }
    } else {
        node = vfs_root;
        remaining = resolved + 1;
    }
    ns = vfs_task_ns();
    while (*remaining) {
        if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) goto not_directory;
        component = remaining;
        plen = component - resolved;
        if (plen > 1) plen--;
        while (*remaining && *remaining != '/') remaining++;
        if (remaining - component == 2 && component[0] == '.' && component[1] == '.') {
            root_len = current_task && current_task->is_user &&
                       current_task->root ? strlen(current_task->root) : 0;
            while (root_len > 1 && current_task->root[root_len - 1] == '/')
                root_len--;
            for (;;) {
                if (plen > 1 && (root_len <= 1 || plen > root_len)) {
                    while (plen > 1 && resolved[plen - 1] != '/') plen--;
                    if (plen > 1) plen--;
                }
                while (*remaining == '/' || (remaining[0] == '.' &&
                       (remaining[1] == '/' || remaining[1] == '\0')))
                    remaining++;
                if (remaining[0] != '.' || remaining[1] != '.' ||
                    (remaining[2] != '/' && remaining[2] != '\0')) break;
                remaining += 2;
            }
            newpath = (char *)kmalloc(plen + strlen(remaining) + 2);
            if (newpath) {
                memcpy(newpath, resolved, plen);
                newpath[plen] = '/';
                strcpy(newpath + plen + 1, remaining);
                vfs_normalize_path(newpath);
            }
            if (node_is_transient) vfs_release(node);
            kfree(resolved);
            if (!newpath) return NULL;
            *redirect = newpath;
            *did_redirect = 2;
            return NULL;
        }

        separator = *remaining;
        *remaining = '\0';
        if (current_task && current_task->is_user &&
            (node->mask & ~7ULL) &&
            vfs_check_perm_ids(node, VFS_PERM_EXEC, real_ids) < 0) {
            if (error) *error = -EACCES;
            if (node_is_transient) vfs_release(node);
            else vfs_lookup_hazard_clear(node);
            kfree(resolved);
            return NULL;
        }
        next = vfs_finddir(node, component);
        *remaining = separator;
        if (!next) {
            if (node_is_transient) vfs_release(node);
            kfree(resolved);
            return NULL;
        }
        vfs_lookup_hazard_set(next);
        if (next->flags & VFS_MOUNTPOINT) {
            for (i = 0; i < ns->capacity; i++) {
                mount = &ns->mounts[i];
                if (!mount->in_use || mount->covered != next) continue;
                if (mark_used) vfs_mount_used(mount);
                if (next->flags & VFS_DYNAMIC) vfs_release(next);
                next = mount->root;
                vfs_lookup_hazard_set(next);
                break;
            }
        }

        if (VFS_GET_TYPE(next->flags) == VFS_SYMLINK &&
            (separator || follow_final)) {
            target = vfs_readlink_node(next);
            if (target) {
                next_ephemeral = (next->flags & VFS_DYNAMIC) != 0;
                newpath = vfs_build_symlink_path(resolved, plen, target, remaining);
                kfree(target);
                if (node_is_transient) vfs_release(node);
                if (next_ephemeral) vfs_release(next);
                kfree(resolved);
                if (!newpath) return NULL;
                *redirect = newpath;
                *did_redirect = 1;
                return NULL;
            }
        }

        if (node_is_transient) vfs_release(node);
        node = next;
        node_is_transient = (next->flags & VFS_DYNAMIC) != 0;
        if (separator) {
            if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) goto not_directory;
            remaining++;
        }
    }

    kfree(resolved);
    return node;

not_directory:
    if (error) *error = -ENOTDIR;
    if (node_is_transient) vfs_release(node);
    else vfs_lookup_hazard_clear(node);
    kfree(resolved);
    return NULL;
}

#define VFS_SYMLOOP_MAX 40

static vfs_node_t *vfs_namei_lookup(const char *path, int follow_final,
                                    int real_ids, int mark_used, int *error) {
    char *redirect;
    char *current;
    vfs_node_t *result;
    int links;
    int did_redirect;

    if (error) *error = -ENOENT;
    current = vfs_resolve_path(path);
    if (!current) return NULL;
    vfs_normalize_path(current);
    links = 0;
    did_redirect = 0;
    for (;;) {
        result = vfs_namei_once_dynamic(current, follow_final, did_redirect,
                                        real_ids, mark_used, &redirect, &did_redirect, error);
        if (!did_redirect) return result;
        if (did_redirect == 1 && ++links > VFS_SYMLOOP_MAX) {
            if (error) *error = -ELOOP;
            kfree(redirect);
            return NULL;
        }
        current = redirect;
    }
}

vfs_node_t *vfs_namei_access(const char *path, int follow_final,
                            int real_ids, int *error) {
    return vfs_namei_lookup(path, follow_final, real_ids, 1, error);
}

vfs_node_t *vfs_resolve_at(vfs_node_t *base, const char *path, int follow_final,
                           int real_ids, int *error) {
    vfs_node_t *node;
    vfs_node_t *next;
    vfs_node_t *root;
    vfs_mnt_ns_t *ns;
    char *storage;
    char *component;
    char *rest;
    char *target;
    char *joined;
    char separator;
    size_t target_len;
    size_t rest_len;
    int links;
    int i;

    if (!base || path[0] == '/') {
        node = vfs_namei_access(path, follow_final, real_ids, error);
        vfs_pin(node);
        return node;
    }
    storage = kmalloc(strlen(path) + 1);
    if (!storage) {
        *error = -ENOMEM;
        return NULL;
    }
    strcpy(storage, path);
    root = current_task && current_task->root ?
           vfs_namei_access("/", 1, real_ids, error) : vfs_root;
    vfs_pin(root);
    node = base;
    vfs_pin(node);
    rest = storage;
    ns = vfs_task_ns();
    links = 0;
    while (*rest) {
        if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) {
            *error = -ENOTDIR;
            goto fail;
        }
        if (current_task && current_task->is_user && (node->mask & ~7ULL) &&
            vfs_check_perm_ids(node, VFS_PERM_EXEC, real_ids) < 0) {
            *error = -EACCES;
            goto fail;
        }
        component = rest;
        while (*rest && *rest != '/') rest++;
        separator = *rest;
        *rest = '\0';
        if (!strcmp(component, ".")) {
            next = node;
        } else if (!strcmp(component, "..")) {
            next = node == root || !node->parent ? node : node->parent;
        } else {
            next = vfs_finddir(node, component);
            if (!next) {
                *error = -ENOENT;
                goto fail;
            }
            if (next->flags & VFS_MOUNTPOINT) {
                for (i = 0; i < ns->capacity; i++) {
                    if (!ns->mounts[i].in_use || ns->mounts[i].covered != next) continue;
                    vfs_mount_used(&ns->mounts[i]);
                    vfs_release(next);
                    next = ns->mounts[i].root;
                    break;
                }
            }
        }
        vfs_pin(next);
        *rest = separator;
        if (VFS_GET_TYPE(next->flags) == VFS_SYMLINK && (separator || follow_final)) {
            if (++links > VFS_SYMLOOP_MAX) {
                vfs_unpin(next);
                *error = -ELOOP;
                goto fail;
            }
            target = vfs_readlink_node(next);
            vfs_unpin(next);
            if (!target) {
                *error = -ENOENT;
                goto fail;
            }
            target_len = strlen(target);
            rest_len = strlen(rest);
            joined = rest_len < SIZE_MAX - target_len ?
                     kmalloc(target_len + rest_len + 1) : NULL;
            if (joined) {
                memcpy(joined, target, target_len);
                memcpy(joined + target_len, rest, rest_len + 1);
            }
            kfree(target);
            if (!joined) {
                *error = -ENOMEM;
                goto fail;
            }
            kfree(storage);
            storage = joined;
            rest = storage;
            if (*rest == '/') {
                vfs_unpin(node);
                node = vfs_namei_access(rest, follow_final, real_ids, error);
                vfs_pin(node);
                break;
            }
            continue;
        }
        vfs_unpin(node);
        node = next;
        if (separator && VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) {
            *error = -ENOTDIR;
            goto fail;
        }
        while (*rest == '/') rest++;
    }
    vfs_unpin(root);
    kfree(storage);
    return node;

fail:
    vfs_unpin(node);
    vfs_unpin(root);
    kfree(storage);
    return NULL;
}

vfs_node_t *vfs_namei_error(const char *path, int follow_final, int *error) {
    return vfs_namei_access(path, follow_final, 0, error);
}

vfs_node_t *vfs_namei(const char *path) {
    return vfs_namei_error(path, 1, NULL);
}

void KERNEL_INIT vfs_block_squashfs_access(void) {
    squashfs_access_blocked = 1;
    squashfs_set_access_blocked(1);
}

vfs_node_t *vfs_namei_nofollow(const char *path) {
    return vfs_namei_error(path, 0, NULL);
}

vfs_node_t *vfs_lookup(const char *path) {
    return vfs_namei(path);
}

void vfs_release(vfs_node_t *node) {
    close_type_t close;
    int generic_owned;
    int callback_owns_node;
    uintptr_t close_addr;
    uint64_t refs;

    if (!node) return;
    vfs_lookup_hazard_clear(node);
    refs = __atomic_load_n(&node->ref_count, __ATOMIC_ACQUIRE);
    if (refs == 0) {
        generic_owned = (node->flags & VFS_DYNAMIC) && !(node->flags & VFS_EMBEDDED);
        callback_owns_node = (node->flags & VFS_EMBEDDED) != 0;
        close = node->close;
        close_addr = (uintptr_t)close;
        if (close && close_addr >= KERNEL_VMA) {
            close(node);
            if (callback_owns_node) return;
        }
        if (generic_owned && node->private_data == NULL) {
            vfs_node_release_name(node);
            kfree(node);
        }
    }
}

char *vfs_get_path_alloc(vfs_node_t *node) {
    vfs_node_t *inline_nodes[8];
    vfs_node_t **nodes;
    vfs_node_t **resized;
    vfs_node_t *cur;
    size_t count;
    size_t capacity;
    size_t total;
    size_t index;
    size_t check;
    size_t len;
    size_t position;
    const char *cur_name;
    char *path;

    if (!node) return NULL;
    nodes = inline_nodes;
    count = 0;
    capacity = sizeof(inline_nodes) / sizeof(inline_nodes[0]);
    total = 2;
    cur = node;
    while (cur && cur != vfs_root) {
        for (check = 0; check < count; check++) {
            if (nodes[check] == cur) {
                if (nodes != inline_nodes) kfree(nodes);
                return NULL;
            }
        }
        if (count == capacity) {
            if (capacity > SIZE_MAX / 2 / sizeof(*nodes)) {
                if (nodes != inline_nodes) kfree(nodes);
                return NULL;
            }
            capacity *= 2;
            resized = (vfs_node_t **)kmalloc(capacity * sizeof(*nodes));
            if (!resized) {
                if (nodes != inline_nodes) kfree(nodes);
                return NULL;
            }
            memcpy(resized, nodes, count * sizeof(*nodes));
            if (nodes != inline_nodes) kfree(nodes);
            nodes = resized;
        }
        nodes[count++] = cur;
        cur_name = vfs_node_name(cur);
        len = strlen(cur_name);
        if (len > SIZE_MAX - total - 1) {
            if (nodes != inline_nodes) kfree(nodes);
            return NULL;
        }
        total += len + 1;
        cur = cur->parent;
    }
    path = (char *)kmalloc(total);
    if (!path) {
        if (nodes != inline_nodes) kfree(nodes);
        return NULL;
    }
    position = 0;
    path[position++] = '/';
    for (index = count; index > 0; index--) {
        cur_name = vfs_node_name(nodes[index - 1]);
        len = strlen(cur_name);
        if (!len) continue;
        if (position > 1) path[position++] = '/';
        memcpy(path + position, cur_name, len);
        position += len;
    }
    path[position] = '\0';
    if (nodes != inline_nodes) kfree(nodes);
    return path;
}

char *vfs_get_path(vfs_node_t *node, char *buf, size_t size) {
    char *path;
    size_t length;

    if (!node || !buf || size == 0) return NULL;
    path = vfs_get_path_alloc(node);
    if (!path) return NULL;
    length = strlen(path);
    if (length >= size) {
        kfree(path);
        return NULL;
    }
    memcpy(buf, path, length + 1);
    kfree(path);
    return buf;
}

int vfs_split_path_alloc(const char *path, char **parent_out,
                           char **name_out) {
    const char *slash;
    const char *name_start;
    size_t parent_len;
    size_t name_len;
    char *parent;
    char *name;

    if (!path || !parent_out || !name_out) return -1;
    *parent_out = NULL;
    *name_out = NULL;
    slash = strrchr(path, '/');
    if (!slash || slash == path) {
        parent_len = 1;
        name_start = slash ? slash + 1 : path;
    } else {
        parent_len = (size_t)(slash - path);
        name_start = slash + 1;
    }
    name_len = strlen(name_start);
    if (name_len == 0 || parent_len == SIZE_MAX || name_len == SIZE_MAX)
        return -1;
    parent = (char *)kmalloc(parent_len + 1);
    if (!parent) return -2;
    name = (char *)kmalloc(name_len + 1);
    if (!name) {
        kfree(parent);
        return -2;
    }
    if (!slash || slash == path) {
        parent[0] = '/';
        parent[1] = '\0';
    } else {
        memcpy(parent, path, parent_len);
        parent[parent_len] = '\0';
    }
    memcpy(name, name_start, name_len + 1);
    *parent_out = parent;
    *name_out = name;
    return 0;
}

vfs_mount_t *vfs_get_mount_for_node(vfs_node_t *node) {
    vfs_node_t *ancestor;
    vfs_mnt_ns_t *ns;
    int i;

    ancestor = node;
    ns = vfs_task_ns();
    while (ancestor) {
        for (i = 0; i < ns->capacity; i++) {
            if (ns->mounts[i].in_use && ns->mounts[i].root == ancestor)
                return &ns->mounts[i];
        }
        if (ancestor->flags & VFS_DETACHED_ROOT) break;
        ancestor = ancestor->parent;
    }
    return NULL;
}

uint64_t vfs_get_mount_flags_for_node(vfs_node_t *node) {
    vfs_mount_t *mount;

    mount = vfs_get_mount_for_node(node);
    if (mount) return mount->flags;
    while (node) {
        if (node->flags & VFS_DETACHED_ROOT)
            return (node->flags >> VFS_DETACHED_FLAGS_SHIFT) & 15u;
        node = node->parent;
    }
    return 0;
}

int vfs_sync_node(vfs_node_t *node, int data_only) {
    vfs_mount_t *mount;

    if (!node) return -1;
    mount = vfs_get_mount_for_node(node);
    if (!mount || !mount->fs_type || !mount->fs_type->sync) return 0;
    return mount->fs_type->sync(node, data_only != 0);
}

int vfs_sync_all(int data_only) {
    vfs_mnt_ns_t *ns;
    int i;
    int result;

    result = 0;
    ns = vfs_task_ns();
    for (i = 0; i < ns->capacity; i++) {
        if (!ns->mounts[i].in_use || !ns->mounts[i].fs_type ||
            !ns->mounts[i].fs_type->sync)
            continue;
        if (ns->mounts[i].fs_type->sync(ns->mounts[i].root, data_only != 0) != 0)
            result = -1;
    }
    return result;
}

int vfs_set_times(vfs_node_t *node, const vfs_time_t times[3]) {
    vfs_mount_t *mount;

    if (!node) return -1;
    if (node->ops && node->ops->set_times)
        return node->ops->set_times(node, times);
    mount = vfs_get_mount_for_node(node);
    if (!mount || !mount->fs_type || !mount->fs_type->name) return -1;
    if (strcmp(mount->fs_type->name, "ramfs") == 0 ||
        strcmp(mount->fs_type->name, "tmpfs") == 0)
        return ramfs_set_times_node(node, times);
    if (strcmp(mount->fs_type->name, "ext4") == 0)
        return ext4_set_times_node(node, times);
    return -1;
}

int vfs_mknod(vfs_node_t *parent, const char *name, uint64_t mode) {
    vfs_mount_t *mount;

    if (!parent || !name) return -1;
    mount = vfs_get_mount_for_node(parent);
    if (!mount || !mount->fs_type || !mount->fs_type->name) return -1;
    if (mount->flags & VFS_MS_RDONLY) return -1;
    if (strcmp(mount->fs_type->name, "ramfs") == 0 ||
        strcmp(mount->fs_type->name, "tmpfs") == 0)
        return ramfs_mknod_node(parent, name, mode);
    if (strcmp(mount->fs_type->name, "ext4") == 0)
        return ext4_mknod_node(parent, name, mode);
    return -1;
}

int vfs_exchange(vfs_node_t *old_parent, const char *old_name,
                 vfs_node_t *new_parent, const char *new_name) {
    vfs_mount_t *mount;
    vfs_node_t *old_node;
    vfs_node_t *new_node;
    vfs_node_t *root;
    struct task_cwd_move *moves;
    int result;

    if (!strcmp(old_name, ".") || !strcmp(old_name, "..") ||
        !strcmp(new_name, ".") || !strcmp(new_name, "..")) return -EINVAL;
    root = root_mount_root();
    if (root && old_parent == vfs_root) old_parent = root;
    if (root && new_parent == vfs_root) new_parent = root;
    mount = vfs_get_mount_for_node(old_parent);
    if (!mount || mount != vfs_get_mount_for_node(new_parent) ||
        !mount->fs_type || !mount->fs_type->name) return -EXDEV;
    if (mount->flags & VFS_MS_RDONLY) return -EROFS;
    old_node = vfs_finddir(old_parent, old_name);
    if (!old_node) return -ENOENT;
    vfs_open(old_node, 0);
    new_node = vfs_finddir(new_parent, new_name);
    if (!new_node) {
        vfs_close(old_node);
        return -ENOENT;
    }
    vfs_open(new_node, 0);
    result = 0;
    moves = NULL;
    if ((old_node->flags | new_node->flags) & VFS_MOUNTPOINT) {
        result = -EBUSY;
    } else if (old_node != new_node) {
        result = vfs_prepare_cwd_move(old_node, new_parent, new_name, &moves);
        if (!result)
            result = vfs_prepare_cwd_move(new_node, old_parent, old_name, &moves);
        if (!result) {
            if (!strcmp(mount->fs_type->name, "ramfs") ||
                !strcmp(mount->fs_type->name, "tmpfs"))
                result = ramfs_err_to_errno(ramfs_exchange_nodes(old_parent,
                    old_name, new_parent, new_name));
            else if (!strcmp(mount->fs_type->name, "ext4"))
                result = ext4_exchange_nodes(old_parent, old_name, new_parent, new_name);
            else
                result = -EXDEV;
        }
        task_finish_cwd_move(moves, !result);
        if (!result) {
            inotify_rename(old_node, old_parent, old_name, new_parent, new_name);
            inotify_rename(new_node, new_parent, new_name, old_parent, old_name);
        }
    }
    vfs_close(new_node);
    vfs_close(old_node);
    return result;
}

vfs_node_t *vfs_get_root(void) {
    vfs_mnt_ns_t *ns;
    int i;
    
    ns = vfs_task_ns();
    for (i = 0; i < ns->capacity; i++) {
        if (ns->mounts[i].in_use && strcmp(ns->mounts[i].path, "/") == 0) {
            return ns->mounts[i].root;
        }
    }
    return vfs_root;
}

int KERNEL_INIT vfs_replace_mount_root(const char *mountpoint,
                                       vfs_node_t *new_root,
                                       const char *device,
                                       const char *fs_name) {
    int i;
    vfs_fs_type_t *fs;

    if (!mountpoint || !new_root) return -1;

    fs = fs_name ? vfs_find_fs(fs_name) : NULL;

    {
        vfs_mnt_ns_t *ns = vfs_task_ns();
        for (i = 0; i < ns->capacity; i++) {
            if (ns->mounts[i].in_use && strcmp(ns->mounts[i].path, mountpoint) == 0) {
                if (device && vfs_mount_set_strings(&ns->mounts[i], ns->mounts[i].path, device) != 0)
                    return -1;
                ns->mounts[i].root = new_root;
                new_root->parent = vfs_root;
                if (strcmp(mountpoint, "/") == 0) {
                    vfs_node_release_name(new_root);
                }
                new_root->flags |= VFS_MOUNTPOINT;
                if (fs) {
                    ns->mounts[i].fs_type = fs;
                    if (fs->mount_flags)
                        ns->mounts[i].flags |= fs->mount_flags(new_root);
                }
                return 0;
            }
        }
    }
    return -1;
}

int vfs_get_mount_count(void) {
    vfs_mnt_ns_t *ns;
    int count;
    int i;
    
    count = 0;
    ns = vfs_task_ns();
    for (i = 0; i < ns->capacity; i++) {
        if (ns->mounts[i].in_use) count++;
    }
    return count;
}

vfs_mount_t *vfs_get_mount(int index) {
    vfs_mnt_ns_t *ns;
    int count;
    int i;
    
    count = 0;
    ns = vfs_task_ns();
    for (i = 0; i < ns->capacity; i++) {
        if (ns->mounts[i].in_use) {
            if (count == index) return &ns->mounts[i];
            count++;
        }
    }
    return NULL;
}

void vfs_list_mounts(void) {
    vfs_mnt_ns_t *ns;
    int i;
    
    ns = vfs_task_ns();
    printf("VFS: Mount table:\n");
    for (i = 0; i < ns->capacity; i++) {
        if (ns->mounts[i].in_use) {
            printf("  %s -> %s\n", 
                   ns->mounts[i].path,
                   ns->mounts[i].fs_type ? ns->mounts[i].fs_type->name : "(unknown)");
        }
    }
}

static dirent_t *root_readdir(vfs_node_t *node, uint64_t index) {
    uint64_t count;
    uint64_t ramfs_idx;
    uint64_t ramfs_count;
    uint64_t target;
    int i;
    int is_dup;
    int k;
    const char *path;
    dirent_t *entry;
    size_t entry_len;
    
    (void)node;
    
    count = 0;
    {
        vfs_mnt_ns_t *ns = vfs_task_ns();
        for (i = 0; i < ns->capacity; i++) {
            if (ns->mounts[i].in_use && strcmp(ns->mounts[i].path, "/") != 0) {
                if (strcmp(ns->mounts[i].path, "/ro") == 0) {
                    continue;
                }
                if (strcmp(ns->mounts[i].path, "/squashfs") == 0) {
                    continue;
                }
                path = ns->mounts[i].path;
                if (path[0] == '/') path++;
                if (strchr(path, '/') != NULL) {
                    continue;
                }
                if (count == index) {
                    if (vfs_dirent_set_name(&root_dirent, path) != 0)
                        return NULL;
                    root_dirent.inode = i;
                    root_dirent.type = VFS_DIRECTORY;
                    
                    return &root_dirent;
                }
                count++;
            }
        }
    }
    
    {
        vfs_mnt_ns_t *ns = vfs_task_ns();
        for (i = 0; i < ns->capacity; i++) {
            if (ns->mounts[i].in_use && strcmp(ns->mounts[i].path, "/") == 0 && ns->mounts[i].root) {
                if (ns->mounts[i].root->readdir) {
                    target = index - count;
                    ramfs_count = 0;
                    for (ramfs_idx = 0; ; ramfs_idx++) {
                        entry = ns->mounts[i].root->readdir(ns->mounts[i].root, ramfs_idx);
                        if (!entry) return NULL;

                        path = vfs_dirent_name(entry);
                        entry_len = strlen(path);

                        is_dup = 0;
                        for (k = 0; k < ns->capacity; k++) {
                            if (ns->mounts[k].in_use && ns->mounts[k].path[0] == '/' &&
                                strlen(ns->mounts[k].path + 1) == entry_len &&
                                memcmp(ns->mounts[k].path + 1, path, entry_len) == 0) {
                                is_dup = 1;
                                break;
                            }
                        }
                        if (is_dup) continue;

                        if (ramfs_count == target) {
                            return entry;
                        }
                        ramfs_count++;
                    }
                }
                break;
            }
        }
    }
    
    return NULL;
}

static vfs_node_t *root_finddir(vfs_node_t *node, const char *name) {
    size_t name_len;
    int i;
    vfs_node_t *found;
    vfs_node_t *root;
    
    (void)node;
    
    if (strcmp(name, "ro") == 0) {
        return NULL;
    }
    if (strcmp(name, "squashfs") == 0) {
        return NULL;
    }
    
    name_len = strlen(name);
    
    {
        vfs_mnt_ns_t *ns = vfs_task_ns();
        for (i = 0; i < ns->capacity; i++) {
            if (!ns->mounts[i].in_use) continue;
            
            if (strcmp(ns->mounts[i].path, "/ro") == 0) {
                continue;
            }
            if (strcmp(ns->mounts[i].path, "/squashfs") == 0) {
                continue;
            }
            
            if (ns->mounts[i].path[0] == '/' &&
                strlen(ns->mounts[i].path + 1) == name_len &&
                memcmp(ns->mounts[i].path + 1, name, name_len) == 0) {
                return ns->mounts[i].root;
            }
        }
        
        for (i = 0; i < ns->capacity; i++) {
            if (!ns->mounts[i].in_use) continue;
            if (strcmp(ns->mounts[i].path, "/") == 0 && ns->mounts[i].root) {
                root = ns->mounts[i].root;
                if ((uintptr_t)root < 0x1000) {
                    return NULL;
                }
                if (root->finddir) {
                    if ((uintptr_t)root->finddir < 0x1000) {
                        return NULL;
                    }
                    found = root->finddir(root, name);
                    if (found) return found;
                }
                break;
            }
        }
    }
    
    return NULL;
}

static vfs_node_t *root_mount_root(void) {
    vfs_mnt_ns_t *ns;
    int i;

    ns = vfs_task_ns();
    for (i = 0; i < ns->capacity; i++) {
        if (ns->mounts[i].in_use && strcmp(ns->mounts[i].path, "/") == 0 && ns->mounts[i].root)
            return ns->mounts[i].root;
    }
    return NULL;
}

static int root_create(vfs_node_t *parent, const char *name, uint64_t flags) {
    vfs_node_t *r;

    (void)parent;
    r = root_mount_root();
    if (r && r->ops && r->ops->create)
        return r->ops->create(r, name, flags);
    return -1;
}

static int root_unlink(vfs_node_t *parent, const char *name) {
    vfs_node_t *r;

    (void)parent;
    r = root_mount_root();
    if (r && r->ops && r->ops->unlink)
        return r->ops->unlink(r, name);
    return -1;
}

static int root_mkdir(vfs_node_t *parent, const char *name, uint64_t perms) {
    vfs_node_t *r;

    (void)parent;
    r = root_mount_root();
    if (r && r->ops && r->ops->mkdir)
        return r->ops->mkdir(r, name, perms);
    return -1;
}

static int root_rename(vfs_node_t *old_parent, const char *old_name, vfs_node_t *new_parent, const char *new_name, unsigned int flags) {
    vfs_node_t *r;

    (void)old_parent;
    r = root_mount_root();
    if (r && r->ops && r->ops->rename)
        return r->ops->rename(r, old_name, new_parent, new_name, flags);
    return -1;
}
