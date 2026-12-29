#include <lebirun/fs/ext4/ext4.h>
#include <lebirun/common.h>
#include <lebirun/blkdev.h>
#include <lebirun/idt.h>
#include <lebirun/mem_map.h>
#include <lebirun/tty.h>
#include <lebirun/timekeeping.h>
#include <lebirun/task.h>
#include <string.h>
#include <errno.h>

extern void ext4_flush_cache(ext4_fs_t *fs);
extern void ext4_mark_inode_dirty(ext4_inode_cache_t *ic);
extern int ext4_unlink_file(ext4_fs_t *fs, uint32_t parent_ino, const char *name);
extern int ext4_link_file(ext4_fs_t *fs, uint32_t ino, uint32_t parent_ino,
                          const char *name);
extern int ext4_rename_file(ext4_fs_t *fs, uint32_t old_parent_ino, const char *old_name,
                            uint32_t new_parent_ino, const char *new_name, unsigned int flags);

static ext4_fs_t *mounted_fs = NULL;
static ext4_fs_t *ext4_mounts_head = NULL;
static mutex_t ext4_mounts_lock;

static int ext4_flush_device(ext4_fs_t *fs) {
    blkdev_t *dev BLKDEV_REF = NULL;

    dev = blkdev_get(fs->port_index);
    if (!dev) return -1;
    return blkdev_flush(dev);
}

static int ext4_recover_orphans(ext4_fs_t *fs) {
    ext4_inode_t inode;
    uint32_t ino;
    uint32_t next;
    uint64_t remaining;
    int result;

    ino = fs->sb.s_last_orphan;
    remaining = fs->total_inodes;
    while (ino != 0 && remaining != 0) {
        if (ino > fs->total_inodes) return -1;
        if (ext4_read_inode(fs, ino, &inode) != 0) return -1;
        next = inode.i_dtime;
        if (next == ino || next > fs->total_inodes) return -1;
        if (inode.i_links_count == 0) {
            result = ext4_finish_orphan(fs, ino);
            if (result != 0 || fs->sb.s_last_orphan != next) return -1;
            ino = next;
            remaining--;
            continue;
        } else {
            inode.i_dtime = 0;
            if (ext4_write_inode(fs, ino, &inode) != 0) return -1;
        }
        fs->sb.s_last_orphan = next;
        fs->super_dirty = true;
        if (ext4_sync_inodes(fs) != 0) return -1;
        if (ext4_sync_blocks(fs) != 0) return -1;
        if (ext4_write_superblock(fs) != 0) return -1;
        fs->super_dirty = false;
        if (ext4_flush_device(fs) != 0) return -1;
        ino = next;
        remaining--;
    }
    return ino == 0 ? 0 : -1;
}

static int ext4_prepare_rw_mount(ext4_fs_t *fs) {
    int needs_recovery;

    needs_recovery = !(fs->sb.s_state & EXT4_VALID_FS);
    if (fs->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) {
        if (ext4_journal_replay(fs) != 0) return -1;
        if (ext4_sync_blocks(fs) != 0) return -1;
        if (ext4_flush_device(fs) != 0) return -1;
        ext4_drop_block_cache(fs);
        fs->itable_block = 0;
        if (ext4_read_superblock(fs) != 0) return -1;
        fs->sb.s_feature_incompat &= ~EXT4_FEATURE_INCOMPAT_RECOVER;
        if (ext4_write_superblock(fs) != 0) return -1;
        if (ext4_flush_device(fs) != 0) return -1;
    }
    if (fs->read_only) {
        printf("EXT4: unsupported features, mounting read-only\n");
        return 0;
    }
    if (needs_recovery || fs->sb.s_last_orphan != 0) {
        if (ext4_recover_orphans(fs) != 0) {
            fs->sb.s_state |= EXT4_ERROR_FS;
            ext4_write_superblock(fs);
            ext4_flush_device(fs);
            return -1;
        }
    }
    fs->sb.s_state &= (uint16_t)~EXT4_VALID_FS;
    fs->super_dirty = true;
    if (ext4_write_superblock(fs) != 0) return -1;
    fs->super_dirty = false;
    return ext4_flush_device(fs);
}

static int ext4_mark_clean(ext4_fs_t *fs) {
    if (fs->read_only) return 0;
    fs->sb.s_state |= EXT4_VALID_FS;
    fs->sb.s_state &= (uint16_t)~EXT4_ERROR_FS;
    fs->sb.s_feature_incompat &= ~EXT4_FEATURE_INCOMPAT_RECOVER;
    fs->super_dirty = true;
    if (ext4_write_superblock(fs) != 0) return -1;
    fs->super_dirty = false;
    return ext4_flush_device(fs);
}
static vfs_fs_type_t ext4_fs_type;

typedef struct {
    ext4_fs_t *fs;
    uint32_t ino;
    int parent_pinned;
    uint32_t child_refs;
    uint32_t orphaned;
} ext4_vfs_private_t;

static dirent_t ext4_dirent;

typedef struct {
    ext4_fs_t *fs;
    uint32_t ino;
    vfs_node_t *node;
} ext4_vfs_cache_entry_t;

static ext4_vfs_cache_entry_t *ext4_vfs_cache;
static int ext4_vfs_cache_count = 0;
static int ext4_vfs_cache_capacity = 0;

static void ext4_mount_list_add_locked(ext4_fs_t *fs) {
    if (!fs) return;
    fs->next_mount = ext4_mounts_head;
    ext4_mounts_head = fs;
    mounted_fs = fs;
}

static void ext4_mount_list_remove_locked(ext4_fs_t *fs) {
    ext4_fs_t *prev;
    ext4_fs_t *cur;

    prev = NULL;
    cur = ext4_mounts_head;
    while (cur) {
        if (cur == fs) {
            if (prev) {
                prev->next_mount = cur->next_mount;
            } else {
                ext4_mounts_head = cur->next_mount;
            }
            cur->next_mount = NULL;
            if (mounted_fs == fs) {
                mounted_fs = ext4_mounts_head;
            }
            return;
        }
        prev = cur;
        cur = cur->next_mount;
    }
    if (mounted_fs == fs) {
        mounted_fs = ext4_mounts_head;
    }
}

static void ext4_mount_list_add(ext4_fs_t *fs) {
    mutex_lock(&ext4_mounts_lock);
    ext4_mount_list_add_locked(fs);
    mutex_unlock(&ext4_mounts_lock);
}

static int ext4_fs_is_mounted(ext4_fs_t *fs) {
    ext4_fs_t *cur;
    int found;

    found = 0;
    mutex_lock(&ext4_mounts_lock);
    cur = ext4_mounts_head;
    while (cur) {
        if (cur == fs) {
            found = 1;
            break;
        }
        cur = cur->next_mount;
    }
    mutex_unlock(&ext4_mounts_lock);
    return found;
}

static ext4_fs_t *ext4_find_node_mount(vfs_node_t *node) {
    ext4_fs_t *cur;
    ext4_fs_t *found;
    vfs_node_t *n;

    found = NULL;
    mutex_lock(&ext4_mounts_lock);
    cur = ext4_mounts_head;
    while (cur) {
        if (cur->root_node == node) {
            found = cur;
            break;
        }
        n = cur->vfs_nodes;
        while (n) {
            if (n == node) {
                found = cur;
                break;
            }
            n = (vfs_node_t *)(uintptr_t)n->impl;
        }
        if (found) {
            break;
        }
        cur = cur->next_mount;
    }
    mutex_unlock(&ext4_mounts_lock);
    return found;
}

static ext4_vfs_private_t *ext4_reset_private(vfs_node_t *node, ext4_fs_t *fs) {
    ext4_vfs_private_t *priv;

    if (!node || !fs) {
        return NULL;
    }

    priv = (ext4_vfs_private_t *)node->private_data;
    if (!priv) {
        return NULL;
    }

    priv->fs = fs;
    priv->ino = node == fs->root_node ? EXT4_ROOT_INO : (uint32_t)node->inode;
    priv->parent_pinned = 0;
    priv->child_refs = 0;
    priv->orphaned = 0;
    return priv;
}

int KERNEL_INIT ext4_prepare_root_node(vfs_node_t *node) {
    ext4_fs_t *fs;
    ext4_vfs_private_t *priv;

    fs = ext4_find_node_mount(node);
    priv = ext4_reset_private(node, fs);
    if (!priv) {
        return -1;
    }

    fs->root_node = node;
    node->inode = EXT4_ROOT_INO;
    node->flags &= ~VFS_DYNAMIC;
    node->flags |= VFS_DIRECTORY | VFS_MOUNTPOINT;
    vfs_node_set_name(node, "");
    node->ref_count = 1;
    return 0;
}

static vfs_node_t *ext4_vfs_cache_lookup(ext4_fs_t *fs, uint32_t ino) {
    int i;
    for (i = 0; i < ext4_vfs_cache_count; i++) {
        if (ext4_vfs_cache[i].fs == fs && ext4_vfs_cache[i].ino == ino)
            return ext4_vfs_cache[i].node;
    }
    return NULL;
}

static int ext4_vfs_cache_grow(void) {
    ext4_vfs_cache_entry_t *new_cache;
    int new_capacity;

    new_cache = krealloc_grow_array(ext4_vfs_cache, ext4_vfs_cache_capacity,
                                    &new_capacity, 4, sizeof(*new_cache));
    if (!new_cache) return -1;
    ext4_vfs_cache = new_cache;
    ext4_vfs_cache_capacity = new_capacity;
    return 0;
}

static void ext4_vfs_cache_release_empty(void) {
    if (ext4_vfs_cache_count != 0) return;
    if (!ext4_vfs_cache) return;
    kfree(ext4_vfs_cache);
    ext4_vfs_cache = NULL;
    ext4_vfs_cache_capacity = 0;
}

int ext4_vfs_inode_held(ext4_fs_t *fs, uint32_t ino, int orphaned) {
    vfs_node_t *node;
    ext4_vfs_private_t *priv;
    int held;

    held = 0;
    for (node = fs->vfs_nodes; node; node = (vfs_node_t *)(uintptr_t)node->impl) {
        priv = node->private_data;
        if (!priv || priv->ino != ino) continue;
        if (orphaned) priv->orphaned = 1;
        if (__atomic_load_n(&node->ref_count, __ATOMIC_ACQUIRE) ||
            vfs_lookup_hazard_contains(node))
            held = 1;
    }
    return held;
}

static void ext4_vfs_node_link(ext4_fs_t *fs, vfs_node_t *node) {
    if (!fs || !node) return;
    node->impl = (uint64_t)(uintptr_t)fs->vfs_nodes;
    fs->vfs_nodes = node;
}

static void ext4_vfs_node_unlink(ext4_fs_t *fs, vfs_node_t *node) {
    vfs_node_t *cur;
    vfs_node_t *prev;

    if (!fs || !node) return;
    prev = NULL;
    cur = fs->vfs_nodes;
    while (cur) {
        if (cur == node) {
            if (prev) {
                prev->impl = cur->impl;
            } else {
                fs->vfs_nodes = (vfs_node_t *)(uintptr_t)cur->impl;
            }
            cur->impl = 0;
            return;
        }
        prev = cur;
        cur = (vfs_node_t *)(uintptr_t)cur->impl;
    }
}

static void ext4_release_parent_pin(vfs_node_t *node) {
    ext4_vfs_private_t *priv;
    ext4_vfs_private_t *parent_priv;
    vfs_node_t *parent;

    if (!node) return;

    priv = (ext4_vfs_private_t *)node->private_data;
    if (!priv || !priv->parent_pinned || !node->parent) return;

    parent = node->parent;
    priv->parent_pinned = 0;
    node->parent = NULL;
    parent_priv = (ext4_vfs_private_t *)parent->private_data;
    if (parent_priv && parent_priv->child_refs > 0) {
        parent_priv->child_refs--;
    }
    vfs_close(parent);
}

static void ext4_set_parent(vfs_node_t *child, vfs_node_t *parent) {
    ext4_vfs_private_t *priv;
    ext4_vfs_private_t *parent_priv;

    if (!child) return;

    priv = (ext4_vfs_private_t *)child->private_data;
    if (priv && priv->parent_pinned && child->parent != parent) {
        ext4_release_parent_pin(child);
    }

    if (!parent) {
        child->parent = NULL;
        return;
    }

    if (priv && !priv->parent_pinned && (parent->flags & VFS_DYNAMIC)) {
        parent_priv = (ext4_vfs_private_t *)parent->private_data;
        if (!parent_priv) {
            child->parent = NULL;
            return;
        }
        parent->ref_count++;
        parent_priv->child_refs++;
        priv->parent_pinned = 1;
    }
    child->parent = parent;
}

static void ext4_vfs_cache_insert(ext4_fs_t *fs, uint32_t ino, vfs_node_t *node) {
    ext4_fs_t *old_fs;
    ext4_vfs_private_t *old_priv;
    vfs_node_t *old_node;
    ext4_inode_cache_t *ic;
    int i;

    if (ext4_vfs_cache_count >= ext4_vfs_cache_capacity &&
        ext4_vfs_cache_grow() < 0 &&
        ext4_vfs_cache_capacity == 0) {
        return;
    }

    if (ext4_vfs_cache_count < ext4_vfs_cache_capacity) {
        ext4_vfs_cache[ext4_vfs_cache_count].fs = fs;
        ext4_vfs_cache[ext4_vfs_cache_count].ino = ino;
        ext4_vfs_cache[ext4_vfs_cache_count].node = node;
        ext4_vfs_cache_count++;
    } else {
        for (i = 0; i < ext4_vfs_cache_count; i++) {
            old_node = ext4_vfs_cache[i].node;
            old_fs = ext4_vfs_cache[i].fs;
            old_priv = (ext4_vfs_private_t *)old_node->private_data;
            if (old_fs &&
                old_node != old_fs->root_node &&
                old_node->ref_count == 0 &&
                !vfs_lookup_hazard_contains(old_node) &&
                (!old_priv || old_priv->child_refs == 0)) {
                ext4_vfs_cache[i].fs = fs;
                ext4_vfs_cache[i].ino = ino;
                ext4_vfs_cache[i].node = node;
                ext4_release_parent_pin(old_node);
                ext4_vfs_node_unlink(old_fs, old_node);
                if (old_fs) {
                    for (ic = old_fs->inode_cache; ic; ic = ic->next) {
                        if (ic->vfs_node == old_node)
                            ic->vfs_node = NULL;
                    }
                }
                if (old_priv) kfree(old_priv);
                old_node->private_data = NULL;
                kfree(old_node);
                return;
            }
        }
    }
}

static void ext4_vfs_cache_remove(vfs_node_t *node) {
    int i;
    for (i = 0; i < ext4_vfs_cache_count; i++) {
        if (ext4_vfs_cache[i].node == node) {
            ext4_vfs_cache_count--;
            if (i < ext4_vfs_cache_count) {
                memmove(&ext4_vfs_cache[i], &ext4_vfs_cache[i + 1],
                        (ext4_vfs_cache_count - i) * sizeof(ext4_vfs_cache[0]));
            }
            ext4_vfs_cache_release_empty();
            return;
        }
    }
}

static void ext4_vfs_cache_remove_fs(ext4_fs_t *fs) {
    int i;

    i = 0;
    while (i < ext4_vfs_cache_count) {
        if (ext4_vfs_cache[i].fs != fs) {
            i++;
            continue;
        }
        ext4_vfs_cache_count--;
        if (i < ext4_vfs_cache_count) {
            memmove(&ext4_vfs_cache[i], &ext4_vfs_cache[i + 1],
                    (ext4_vfs_cache_count - i) * sizeof(ext4_vfs_cache[0]));
        }
    }
    ext4_vfs_cache_release_empty();
}

static int ext4_detach_vfs_node(ext4_fs_t *fs, vfs_node_t *node) {
    ext4_vfs_private_t *priv;
    ext4_inode_cache_t *ic;

    if (!fs || !node) return -1;
    if (node == fs->root_node) return -1;
    if (node->ref_count != 0) return -1;
    if (vfs_lookup_hazard_contains(node)) return -1;

    priv = (ext4_vfs_private_t *)node->private_data;
    if (priv && priv->fs != fs) return -1;
    if (priv && priv->child_refs != 0) return -1;

    ext4_release_parent_pin(node);
    ext4_vfs_cache_remove(node);
    ext4_vfs_node_unlink(fs, node);
    for (ic = fs->inode_cache; ic; ic = ic->next) {
        if (ic->vfs_node == node)
            ic->vfs_node = NULL;
    }
    if (priv) kfree(priv);
    node->private_data = NULL;
    node->impl = 0;
    return 0;
}

static void ext4_free_vfs_nodes(ext4_fs_t *fs) {
    ext4_vfs_private_t *priv;
    vfs_node_t *n;
    vfs_node_t *next;
    ext4_inode_cache_t *ic;

    if (!fs) return;

    for (ic = fs->inode_cache; ic; ic = ic->next)
        ic->vfs_node = NULL;

    ext4_vfs_cache_remove_fs(fs);

    n = fs->vfs_nodes;
    while (n) {
        next = (vfs_node_t *)(uintptr_t)n->impl;
        priv = (ext4_vfs_private_t *)n->private_data;
        if (priv) kfree(priv);
        n->private_data = NULL;
        n->impl = 0;
        vfs_node_release_name(n);
        kfree(n);
        n = next;
    }
    fs->vfs_nodes = NULL;
    fs->root_node = NULL;
}

void ext4_drop_vfs_node(ext4_fs_t *fs, vfs_node_t *node) {
    if (!fs || !node) return;
    if (node == fs->root_node) return;
    if (node->ref_count != 0) return;
    ext4_vfs_cache_remove(node);
    vfs_lookup_hazard_clear(node);
    if (ext4_detach_vfs_node(fs, node) != 0) {
        vfs_lookup_hazard_set(node);
        return;
    }
    vfs_node_release_name(node);
    kfree(node);
}

static uint64_t ext4_vfs_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer);
static uint64_t ext4_vfs_write(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer);
static void ext4_vfs_open(vfs_node_t *node, uint64_t flags);
static void ext4_vfs_close(vfs_node_t *node);
static dirent_t *ext4_vfs_readdir(vfs_node_t *node, uint64_t index);
static int ext4_vfs_readdir_next(vfs_node_t *node, uint64_t *cookie,
                                 dirent_t *result);
static vfs_node_t *ext4_vfs_finddir(vfs_node_t *node, const char *name);
static int ext4_vfs_create(vfs_node_t *parent, const char *name, uint64_t flags);
static int ext4_vfs_unlink(vfs_node_t *parent, const char *name);
static int ext4_vfs_mkdir(vfs_node_t *parent, const char *name, uint64_t perms);
static int ext4_vfs_truncate(vfs_node_t *node, uint64_t length);
static int ext4_vfs_seek_sparse(vfs_node_t *node, uint64_t *offset, int whence);
static int ext4_vfs_sync(vfs_node_t *node, int data_only);
static uint64_t ext4_vfs_mount_flags(vfs_node_t *root);
static int ext4_vfs_rename(vfs_node_t *old_parent, const char *old_name,
                           vfs_node_t *new_parent, const char *new_name, unsigned int flags);

static int ext4_vfs_set_ids_mode(vfs_node_t *node, uint64_t mode,
                                  uint64_t uid, uint64_t gid) {
    ext4_vfs_private_t *priv;
    ext4_inode_cache_t *ic;

    priv = node->private_data;
    if (priv->fs->read_only) return -EROFS;
    mutex_lock(&priv->fs->lock);
    ic = ext4_get_inode(priv->fs, priv->ino);
    if (!ic) {
        mutex_unlock(&priv->fs->lock);
        return -EIO;
    }
    if (mode != UINT64_MAX) {
        ic->inode.i_mode = (ic->inode.i_mode & 0xF000) | (mode & 07777);
        node->mask = mode & 07777;
    }
    if (uid != UINT64_MAX) {
        ic->inode.i_uid = (uint16_t)uid;
        ic->inode.i_uid_high = (uint16_t)(uid >> 16);
        node->uid = uid;
    }
    if (gid != UINT64_MAX) {
        ic->inode.i_gid = (uint16_t)gid;
        ic->inode.i_gid_high = (uint16_t)(gid >> 16);
        node->gid = gid;
    }
    node->ctime = EXT4_INODE_SET_TIME(priv->fs, &ic->inode, i_ctime,
                                      timekeeping_realtime_ns() / 1000000000ULL);
    node->ctime_nsec = 0;
    ext4_mark_inode_dirty(ic);
    ext4_release_inode(ic);
    mutex_unlock(&priv->fs->lock);
    return 0;
}

static int ext4_vfs_chmod(vfs_node_t *node, uint64_t mode) {
    return ext4_vfs_set_ids_mode(node, mode, UINT64_MAX, UINT64_MAX);
}

static int ext4_vfs_chown(vfs_node_t *node, uint64_t uid, uint64_t gid) {
    return ext4_vfs_set_ids_mode(node, UINT64_MAX, uid, gid);
}

static void ext4_vfs_stat_usage(vfs_node_t *node, uint64_t *links, uint64_t *blocks) {
    ext4_vfs_private_t *priv;
    ext4_inode_cache_t *ic;

    priv = node->private_data;
    mutex_lock(&priv->fs->lock);
    ic = ext4_get_inode(priv->fs, priv->ino);
    if (ic) {
        *links = ic->inode.i_links_count;
        *blocks = ic->inode.i_blocks_lo | (uint64_t)ic->inode.i_blocks_high << 32;
        if (ic->inode.i_flags & EXT4_INODE_FLAG_HUGE_FILE)
            *blocks *= priv->fs->block_size / 512;
        ext4_release_inode(ic);
    }
    mutex_unlock(&priv->fs->lock);
}

static const vfs_node_ops_t ext4_node_ops = {
    .create = ext4_vfs_create,
    .unlink = ext4_vfs_unlink,
    .mkdir = ext4_vfs_mkdir,
    .truncate = ext4_vfs_truncate,
    .seek_sparse = ext4_vfs_seek_sparse,
    .rename = ext4_vfs_rename,
    .chmod = ext4_vfs_chmod,
    .chown = ext4_vfs_chown,
    .readdir_next = ext4_vfs_readdir_next,
    .set_times = ext4_set_times_node,
    .stat_usage = ext4_vfs_stat_usage
};

static vfs_node_t *ext4_create_vfs_node(ext4_fs_t *fs, uint32_t ino, const char *name) {
    ext4_inode_cache_t *ic;
    vfs_node_t *node;
    ext4_vfs_private_t *priv;
    uint16_t mode;
    vfs_node_t *cached;

    cached = ext4_vfs_cache_lookup(fs, ino);
    if (cached) return cached;

    ic = ext4_get_inode(fs, ino);
    if (!ic) {
        return NULL;
    }
    if (ic->vfs_node) {
        cached = ic->vfs_node;
        ext4_release_inode(ic);
        return cached;
    }

    node = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
    if (!node) {
        ext4_release_inode(ic);
        return NULL;
    }

    priv = (ext4_vfs_private_t *)kmalloc(sizeof(ext4_vfs_private_t));
    if (!priv) {
        kfree(node);
        ext4_release_inode(ic);
        return NULL;
    }

    memset(node, 0, sizeof(vfs_node_t));
    priv->fs = fs;
    priv->ino = ino;
    priv->parent_pinned = 0;
    priv->child_refs = 0;
    priv->orphaned = 0;

    node->inode = ino;
    node->length = ext4_inode_get_size(&ic->inode);
    node->uid = ic->inode.i_uid | (uint32_t)ic->inode.i_uid_high << 16;
    node->gid = ic->inode.i_gid | (uint32_t)ic->inode.i_gid_high << 16;
    node->atime = EXT4_INODE_GET_TIME(fs, &ic->inode, i_atime);
    node->atime_nsec = ext4_inode_get_nsec(fs, &ic->inode,
        offsetof(ext4_inode_t, i_atime_extra));
    node->mtime = EXT4_INODE_GET_TIME(fs, &ic->inode, i_mtime);
    node->mtime_nsec = ext4_inode_get_nsec(fs, &ic->inode,
        offsetof(ext4_inode_t, i_mtime_extra));
    node->ctime = EXT4_INODE_GET_TIME(fs, &ic->inode, i_ctime);
    node->ctime_nsec = ext4_inode_get_nsec(fs, &ic->inode,
        offsetof(ext4_inode_t, i_ctime_extra));

    mode = ic->inode.i_mode;
    node->mask = mode & 07777;

    if ((mode & 0xF000) == EXT4_S_IFDIR) {
        node->flags = VFS_DIRECTORY | VFS_DYNAMIC;
    } else if ((mode & 0xF000) == EXT4_S_IFLNK) {
        node->flags = VFS_SYMLINK | VFS_DYNAMIC;
    } else if ((mode & 0xF000) == EXT4_S_IFREG) {
        node->flags = VFS_FILE | VFS_DYNAMIC;
    } else if ((mode & 0xF000) == EXT4_S_IFCHR) {
        node->flags = VFS_CHARDEVICE | VFS_DYNAMIC;
    } else if ((mode & 0xF000) == EXT4_S_IFBLK) {
        node->flags = VFS_BLOCKDEVICE | VFS_DYNAMIC;
    } else if ((mode & 0xF000) == EXT4_S_IFIFO) {
        node->flags = VFS_PIPE | VFS_DYNAMIC;
    } else if ((mode & 0xF000) == EXT4_S_IFSOCK) {
        node->flags = VFS_SOCKET | VFS_DYNAMIC;
    } else {
        node->flags = VFS_FILE | VFS_DYNAMIC;
    }
    if (vfs_node_set_name(node, name) != 0) {
        kfree(priv);
        kfree(node);
        ext4_release_inode(ic);
        return NULL;
    }

    node->read = ext4_vfs_read;
    node->write = ext4_vfs_write;
    node->open = ext4_vfs_open;
    node->close = ext4_vfs_close;
    node->readdir = ext4_vfs_readdir;
    node->finddir = ext4_vfs_finddir;
    node->ops = &ext4_node_ops;

    node->private_data = priv;
    node->ref_count = 0;

    ext4_vfs_node_link(fs, node);
    ic->vfs_node = node;
    ext4_release_inode(ic);
    ext4_vfs_cache_insert(fs, ino, node);

    return node;
}

static uint64_t ext4_vfs_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    ext4_vfs_private_t *priv;
    uint64_t ret;

    if (!node || !node->private_data || !buffer) {
        return 0;
    }

    priv = (ext4_vfs_private_t *)node->private_data;
    mutex_lock(&priv->fs->lock);
    ret = ext4_file_read(priv->fs, priv->ino, offset, size, buffer);
    mutex_unlock(&priv->fs->lock);
    return ret;
}

static uint64_t ext4_vfs_write(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer) {
    ext4_vfs_private_t *priv;
    uint64_t written;
    ext4_inode_cache_t *ic;

    if (!node || !node->private_data || !buffer) {
        return 0;
    }

    priv = (ext4_vfs_private_t *)node->private_data;
    if (priv->fs->read_only) return 0;
    mutex_lock(&priv->fs->lock);
    written = ext4_file_write(priv->fs, priv->ino, offset, size, buffer);

    if (written && written <= size) {
        ic = ext4_get_inode(priv->fs, priv->ino);
        if (ic) {
            node->length = ext4_inode_get_size(&ic->inode);
            node->mtime = EXT4_INODE_GET_TIME(priv->fs, &ic->inode, i_mtime);
            node->mtime_nsec = ext4_inode_get_nsec(priv->fs, &ic->inode,
                offsetof(ext4_inode_t, i_mtime_extra));
            node->ctime = EXT4_INODE_GET_TIME(priv->fs, &ic->inode, i_ctime);
            node->ctime_nsec = ext4_inode_get_nsec(priv->fs, &ic->inode,
                offsetof(ext4_inode_t, i_ctime_extra));
            ext4_release_inode(ic);
        }
    }

    mutex_unlock(&priv->fs->lock);
    return written;
}

int ext4_inplace_write_range(vfs_node_t *node, uint64_t offset, uint64_t size) {
    ext4_vfs_private_t *priv;
    uint64_t length;
    uint32_t mask;

    if (!node || node->write != ext4_vfs_write || !node->private_data || !size)
        return 0;
    priv = node->private_data;
    mask = priv->fs->block_size - 1;
    length = __atomic_load_n(&node->length, __ATOMIC_ACQUIRE);
    return !((offset | size) & mask) && offset < length && size <= length - offset;
}

uint64_t ext4_transfer_write(vfs_node_t *node, uint64_t offset,
                             uint64_t size, uint8_t *buffer,
                             uint8_t *scratch,
                             uint64_t scratch_capacity) {
    ext4_vfs_private_t *priv;
    ext4_inode_cache_t *ic;
    uint64_t written;

    if (!node || node->write != ext4_vfs_write) return UINT64_MAX;
    if (!node->private_data || !buffer)
        return 0;
    priv = (ext4_vfs_private_t *)node->private_data;
    if (priv->fs->read_only) return 0;
    mutex_lock(&priv->fs->lock);
    written = ext4_file_write_workspace(priv->fs, priv->ino,
                                        offset, size,
                                        buffer, scratch,
                                        scratch_capacity);
    if (written && written <= size) {
        ic = ext4_get_inode(priv->fs, priv->ino);
        if (ic) {
            node->length = ext4_inode_get_size(&ic->inode);
            node->mtime = EXT4_INODE_GET_TIME(priv->fs, &ic->inode, i_mtime);
            node->mtime_nsec = ext4_inode_get_nsec(priv->fs, &ic->inode,
                offsetof(ext4_inode_t, i_mtime_extra));
            node->ctime = EXT4_INODE_GET_TIME(priv->fs, &ic->inode, i_ctime);
            node->ctime_nsec = ext4_inode_get_nsec(priv->fs, &ic->inode,
                offsetof(ext4_inode_t, i_ctime_extra));
            ext4_release_inode(ic);
        }
    }
    mutex_unlock(&priv->fs->lock);
    return written;
}

static void ext4_vfs_open(vfs_node_t *node, uint64_t flags) {
    (void)node;
    (void)flags;
}

static void ext4_vfs_close(vfs_node_t *node) {
    ext4_vfs_private_t *priv;
    ext4_fs_t *fs;

    if (!node) return;
    if (node->ref_count != 0) return;
    priv = (ext4_vfs_private_t *)node->private_data;
    if (!priv) return;
    fs = priv->fs;
    ext4_release_parent_pin(node);
    mutex_lock(&fs->lock);
    if (priv->orphaned) ext4_finish_orphan(fs, priv->ino);
    ext4_reclaim_clean_blocks(fs, 0);
    ext4_detach_vfs_node(fs, node);
    mutex_unlock(&fs->lock);
}

static int ext4_vfs_readdir_next(vfs_node_t *node, uint64_t *cookie,
                                 dirent_t *result) {
    ext4_vfs_private_t *priv;
    ext4_inode_cache_t *ic;
    uint64_t dir_size;
    uint64_t offset;
    uint64_t remaining_dir;
    uint64_t block_num;
    uint32_t block_off;
    uint32_t remaining_block;
    uint64_t phys_block;
    uint8_t *block;
    ext4_dir_entry_t *entry;
    size_t name_len;
    uint16_t rec_len;

    if (!node || !node->private_data || !cookie || !result) {
        return VFS_READDIR_IO;
    }

    if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) {
        return VFS_READDIR_IO;
    }

    priv = (ext4_vfs_private_t *)node->private_data;

    mutex_lock(&priv->fs->lock);
    ic = ext4_get_inode(priv->fs, priv->ino);
    if (!ic) {
        mutex_unlock(&priv->fs->lock);
        return VFS_READDIR_IO;
    }

    if ((ic->inode.i_mode & 0xF000) != EXT4_S_IFDIR) {
        ext4_release_inode(ic);
        mutex_unlock(&priv->fs->lock);
        return VFS_READDIR_IO;
    }

    dir_size = ext4_inode_get_size(&ic->inode);
    offset = *cookie;
    if (offset > dir_size) offset = dir_size;

    while (offset < dir_size) {
        block_num = offset / priv->fs->block_size;
        block_off = offset % priv->fs->block_size;
        phys_block = ext4_inode_get_block(priv->fs, &ic->inode, block_num);
        if (phys_block == 0) {
            ext4_release_inode(ic);
            mutex_unlock(&priv->fs->lock);
            return VFS_READDIR_IO;
        }

        block = ext4_get_block(priv->fs, phys_block);
        if (!block) {
            ext4_release_inode(ic);
            mutex_unlock(&priv->fs->lock);
            return VFS_READDIR_IO;
        }

        while (block_off < priv->fs->block_size && offset < dir_size) {
            remaining_block = priv->fs->block_size - block_off;
            remaining_dir = dir_size - offset;
            if (remaining_block < 8 || remaining_dir < 8) {
                ext4_release_block(priv->fs, phys_block);
                ext4_release_inode(ic);
                mutex_unlock(&priv->fs->lock);
                return VFS_READDIR_IO;
            }
            entry = (ext4_dir_entry_t *)(block + block_off);
            rec_len = entry->rec_len;
            if (rec_len < 8 || (rec_len & 3) != 0 ||
                rec_len > remaining_block || rec_len > remaining_dir ||
                entry->name_len > rec_len - 8) {
                ext4_release_block(priv->fs, phys_block);
                ext4_release_inode(ic);
                mutex_unlock(&priv->fs->lock);
                return VFS_READDIR_IO;
            }

            if (entry->inode != 0) {
                name_len = entry->name_len;
                if (vfs_dirent_set_name_n(result, entry->name,
                                          name_len) != 0) {
                    ext4_release_block(priv->fs, phys_block);
                    ext4_release_inode(ic);
                    mutex_unlock(&priv->fs->lock);
                    return VFS_READDIR_NOMEM;
                }
                result->inode = entry->inode;
                result->type = ext4_type_to_vfs(entry->file_type);
                *cookie = offset + rec_len;
                ext4_release_block(priv->fs, phys_block);
                ext4_release_inode(ic);
                mutex_unlock(&priv->fs->lock);
                return 0;
            }

            offset += rec_len;
            block_off += rec_len;
        }

        ext4_release_block(priv->fs, phys_block);
    }

    *cookie = dir_size;
    ext4_release_inode(ic);
    mutex_unlock(&priv->fs->lock);
    return VFS_READDIR_END;
}

static dirent_t *ext4_vfs_readdir(vfs_node_t *node, uint64_t index) {
    dirent_t *entry;
    uint64_t cookie;
    uint64_t current;

    cookie = 0;
    entry = NULL;
    for (current = 0; current <= index; current++) {
        if (ext4_vfs_readdir_next(node, &cookie, &ext4_dirent) != 0)
            return NULL;
        entry = &ext4_dirent;
    }
    return entry;
}

static vfs_node_t *ext4_vfs_finddir(vfs_node_t *node, const char *name) {
    ext4_vfs_private_t *priv;
    ext4_fs_t *fs;
    uint32_t ino;
    vfs_node_t *child;

    if (!node || !node->private_data || !name) {
        return NULL;
    }

    if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) {
        return NULL;
    }

    priv = (ext4_vfs_private_t *)node->private_data;
    fs = priv->fs;
    if (!ext4_fs_is_mounted(fs)) {
        fs = ext4_find_node_mount(node);
        priv = ext4_reset_private(node, fs);
        if (!priv) {
            return NULL;
        }
    }

    mutex_lock(&fs->lock);
    if (ext4_dir_lookup(fs, priv->ino, name, &ino) != 0) {
        mutex_unlock(&fs->lock);
        return NULL;
    }
    child = ext4_create_vfs_node(fs, ino, name);
    if (child) {
        ext4_set_parent(child, node);
        vfs_lookup_hazard_set(child);
    }
    mutex_unlock(&fs->lock);

    return child;
}

static int ext4_vfs_create(vfs_node_t *parent, const char *name, uint64_t flags) {
    ext4_vfs_private_t *priv;
    uint16_t mode;
    int ino;
    uint32_t existing;

    if (!parent || !parent->private_data || !name) {
        return -1;
    }

    if (VFS_GET_TYPE(parent->flags) != VFS_DIRECTORY) {
        return -1;
    }

    priv = (ext4_vfs_private_t *)parent->private_data;
    if (priv->fs->read_only) return -1;

    mode = EXT4_S_IFREG | (flags & 0777);

    mutex_lock(&priv->fs->lock);
    if ((flags & VFS_CREATE_EXCL) &&
        ext4_dir_lookup(priv->fs, priv->ino, name, &existing) == 0) {
        mutex_unlock(&priv->fs->lock);
        return -EEXIST;
    }
    ino = ext4_create_owned_file(priv->fs, priv->ino, name, mode,
                                 current_task ? current_task->euid : 0,
                                 current_task ? current_task->egid : 0);
    mutex_unlock(&priv->fs->lock);
    if (ino < 0) {
        return -1;
    }

    return 0;
}

int ext4_vfs_symlink_node(vfs_node_t *parent, const char *name, const char *target) {
    size_t target_len;
    ext4_vfs_private_t *priv;
    int ino;
    uint64_t written;
    int ret;

    if (!parent || parent->ops != &ext4_node_ops || !parent->private_data)
        return -EOPNOTSUPP;
    target_len = strlen(target);
    if (!target_len || target_len > INT32_MAX) return -EINVAL;
    if (strlen(name) > EXT4_NAME_LEN) return -ENAMETOOLONG;
    priv = parent->private_data;
    if (priv->fs->read_only) return -EROFS;
    mutex_lock(&priv->fs->lock);
    ino = ext4_create_owned_file(priv->fs, priv->ino, name, EXT4_S_IFLNK | 0777,
                                 current_task ? current_task->euid : 0,
                                 current_task ? current_task->egid : 0);
    ret = ino;
    if (ino >= 0) {
        written = ext4_file_write(priv->fs, (uint32_t)ino, 0,
                                  target_len, (const uint8_t *)target);
        ret = 0;
        if (written != target_len) {
            ext4_unlink_file(priv->fs, priv->ino, name);
            ret = -EIO;
        }
    }
    mutex_unlock(&priv->fs->lock);
    return ret;
}

int ext4_vfs_link_node(vfs_node_t *source, vfs_node_t *parent,
                       const char *name) {
    ext4_vfs_private_t *source_priv;
    ext4_vfs_private_t *parent_priv;
    int result;

    if (source->ops != &ext4_node_ops || parent->ops != &ext4_node_ops)
        return -95;
    if (strlen(name) > EXT4_NAME_LEN) return -36;
    source_priv = source->private_data;
    parent_priv = parent->private_data;
    if (source_priv->fs != parent_priv->fs) return -18;
    if (source_priv->fs->read_only) return -30;

    mutex_lock(&source_priv->fs->lock);
    result = ext4_link_file(source_priv->fs, source_priv->ino,
                            parent_priv->ino, name);
    mutex_unlock(&source_priv->fs->lock);
    return result == -1 ? -5 : result;
}

static int ext4_vfs_unlink(vfs_node_t *parent, const char *name) {
    ext4_vfs_private_t *priv;
    vfs_node_t *victim;
    uint32_t ino;
    int ret;

    if (!parent || !parent->private_data || !name) {
        return -1;
    }

    if (VFS_GET_TYPE(parent->flags) != VFS_DIRECTORY) {
        return -1;
    }

    priv = (ext4_vfs_private_t *)parent->private_data;
    if (priv->fs->read_only) return -1;
    mutex_lock(&priv->fs->lock);
    victim = NULL;
    if (ext4_dir_lookup(priv->fs, priv->ino, name, &ino) == 0)
        victim = ext4_vfs_cache_lookup(priv->fs, ino);
    ret = ext4_unlink_file(priv->fs, priv->ino, name);
    if (ret == 0 && victim)
        ext4_drop_vfs_node(priv->fs, victim);
    mutex_unlock(&priv->fs->lock);
    return ret;
}

static int ext4_vfs_seek_sparse(vfs_node_t *node, uint64_t *offset, int whence) {
    ext4_vfs_private_t *priv;
    ext4_inode_cache_t *ic;
    int result;

    priv = node->private_data;
    mutex_lock(&priv->fs->lock);
    ic = ext4_get_inode(priv->fs, priv->ino);
    result = -EIO;
    if (ic) {
        result = ext4_inode_seek_sparse(priv->fs, &ic->inode, offset, whence);
        ext4_release_inode(ic);
    }
    mutex_unlock(&priv->fs->lock);
    return result;
}

static int ext4_vfs_truncate(vfs_node_t *node, uint64_t length) {
    ext4_vfs_private_t *priv;
    ext4_inode_cache_t *ic;
    int ret;

    if (!node || !node->private_data) return -1;
    if (VFS_GET_TYPE(node->flags) != VFS_FILE) return -1;
    priv = (ext4_vfs_private_t *)node->private_data;
    if (priv->fs->read_only) return -1;
    mutex_lock(&priv->fs->lock);
    ret = ext4_file_truncate(priv->fs, priv->ino, length);
    if (ret == 0) {
        node->length = length;
        ic = ext4_get_inode(priv->fs, priv->ino);
        if (ic) {
            node->mtime = EXT4_INODE_GET_TIME(priv->fs, &ic->inode, i_mtime);
            node->mtime_nsec = ext4_inode_get_nsec(priv->fs, &ic->inode,
                offsetof(ext4_inode_t, i_mtime_extra));
            node->ctime = EXT4_INODE_GET_TIME(priv->fs, &ic->inode, i_ctime);
            node->ctime_nsec = ext4_inode_get_nsec(priv->fs, &ic->inode,
                offsetof(ext4_inode_t, i_ctime_extra));
            ext4_release_inode(ic);
        }
    }
    mutex_unlock(&priv->fs->lock);
    return ret;
}

static int ext4_vfs_rename(vfs_node_t *old_parent, const char *old_name,
                           vfs_node_t *new_parent, const char *new_name, unsigned int flags) {
    ext4_vfs_private_t *old_priv;
    ext4_vfs_private_t *new_priv;
    vfs_node_t *source;
    uint32_t ino;
    int ret;

    if (!old_parent || !old_parent->private_data || !old_name) {
        return -1;
    }
    if (!new_parent || !new_parent->private_data || !new_name) {
        return -1;
    }
    if (VFS_GET_TYPE(old_parent->flags) != VFS_DIRECTORY) {
        return -1;
    }
    if (VFS_GET_TYPE(new_parent->flags) != VFS_DIRECTORY) {
        return -1;
    }

    old_priv = (ext4_vfs_private_t *)old_parent->private_data;
    new_priv = (ext4_vfs_private_t *)new_parent->private_data;

    if (old_priv->fs != new_priv->fs || old_priv->fs->read_only) {
        return old_priv->fs != new_priv->fs ? -EXDEV : -EROFS;
    }

    mutex_lock(&old_priv->fs->lock);
    ret = ext4_rename_file(old_priv->fs, old_priv->ino, old_name,
                            new_priv->ino, new_name, flags);
    if (!ret && !ext4_dir_lookup(old_priv->fs, new_priv->ino, new_name, &ino)) {
        source = ext4_vfs_cache_lookup(old_priv->fs, ino);
        if (source && VFS_GET_TYPE(source->flags) == VFS_DIRECTORY &&
            !vfs_node_set_name(source, new_name))
            ext4_set_parent(source, new_parent);
    }
    mutex_unlock(&old_priv->fs->lock);
    return ret;
}

static int ext4_vfs_mkdir(vfs_node_t *parent, const char *name, uint64_t perms) {
    ext4_vfs_private_t *priv;
    ext4_fs_t *fs;
    uint32_t existing;
    uint16_t mode;
    int new_ino;
    ext4_inode_cache_t *ic;
    int64_t new_block;
    uint8_t *dir_block;
    ext4_dir_entry_t *dot;
    ext4_dir_entry_t *dotdot;
    ext4_dir_entry_t *free_entry;
    ext4_inode_cache_t *parent_ic;

    if (!parent || !parent->private_data || !name) {
        return -1;
    }

    if (VFS_GET_TYPE(parent->flags) != VFS_DIRECTORY) {
        return -1;
    }

    priv = (ext4_vfs_private_t *)parent->private_data;
    fs = priv->fs;
    if (fs->read_only) return -1;

    mutex_lock(&fs->lock);

    if (ext4_dir_lookup(fs, priv->ino, name, &existing) == 0) {
        mutex_unlock(&fs->lock);
        return -EEXIST;
    }

    mode = EXT4_S_IFDIR | (perms & 0777);

    new_ino = ext4_alloc_inode(fs, mode, current_task ? current_task->euid : 0,
                               current_task ? current_task->egid : 0);
    if (new_ino < 0) {
        mutex_unlock(&fs->lock);
        return -1;
    }

    ic = ext4_get_inode(fs, new_ino);
    if (!ic) {
        ext4_free_inode(fs, new_ino);
        mutex_unlock(&fs->lock);
        return -1;
    }

    new_block = ext4_alloc_block(fs, 0);
    if (new_block < 0) {
        ext4_release_inode(ic);
        ext4_free_inode(fs, new_ino);
        mutex_unlock(&fs->lock);
        return -1;
    }
    if (ext4_inode_set_block(fs, ic, 0, (uint64_t)new_block) != 0) {
        ext4_free_block(fs, (uint64_t)new_block);
        ext4_release_inode(ic);
        ext4_free_inode(fs, new_ino);
        mutex_unlock(&fs->lock);
        return -1;
    }
    ext4_inode_add_blocks(fs, &ic->inode, 1);
    ext4_inode_set_size(&ic->inode, fs->block_size);
    ic->inode.i_links_count = 2;

    dir_block = (uint8_t *)kmalloc(fs->block_size);
    if (!dir_block) {
        ext4_free_block(fs, new_block);
        ext4_release_inode(ic);
        ext4_free_inode(fs, new_ino);
        mutex_unlock(&fs->lock);
        return -1;
    }

    memset(dir_block, 0, fs->block_size);

    dot = (ext4_dir_entry_t *)dir_block;
    dot->inode = new_ino;
    dot->rec_len = 12;
    dot->name_len = 1;
    dot->file_type = EXT4_FT_DIR;
    dot->name[0] = '.';

    dotdot = (ext4_dir_entry_t *)(dir_block + 12);
    dotdot->inode = priv->ino;
    dotdot->rec_len = 12;
    dotdot->name_len = 2;
    dotdot->file_type = EXT4_FT_DIR;
    dotdot->name[0] = '.';
    dotdot->name[1] = '.';

    free_entry = (ext4_dir_entry_t *)(dir_block + 24);
    free_entry->inode = 0;
    free_entry->rec_len = fs->block_size - 24 -
                          (fs->metadata_csum ? EXT4_DIR_TAIL_SIZE : 0);
    free_entry->name_len = 0;
    free_entry->file_type = 0;
    ext4_dir_set_tail(fs, dir_block);
    ext4_dir_csum(fs, (uint32_t)new_ino, &ic->inode, dir_block);

    ext4_write_block(fs, new_block, dir_block);
    kfree(dir_block);

    ext4_mark_inode_dirty(ic);
    ext4_release_inode(ic);

    if (ext4_dir_add_entry(fs, priv->ino, name, new_ino, EXT4_FT_DIR) != 0) {
        ext4_free_block(fs, new_block);
        ext4_free_inode(fs, new_ino);
        mutex_unlock(&fs->lock);
        return -1;
    }

    parent_ic = ext4_get_inode(fs, priv->ino);
    if (parent_ic) {
        parent_ic->inode.i_links_count++;
        ext4_mark_inode_dirty(parent_ic);
        ext4_release_inode(parent_ic);
    }

    mutex_unlock(&fs->lock);
    return 0;
}

static vfs_node_t *ext4_do_mount(const char *device, const char *mountpoint) {
    vfs_node_t *dev_node;
    uint32_t port_idx;
    uint64_t part_start;
    blkdev_t *dev BLKDEV_REF = NULL;
    ext4_fs_t *fs;
    vfs_node_t *root;

    extern uint64_t devfs_get_partition_start(vfs_node_t *node);

    (void)mountpoint;
    port_idx = 0;
    part_start = 0;
    if (device && device[0] != '\0') {
        dev_node = vfs_namei(device);
        if (!dev_node) {
            printf("EXT4: Device not found: %s\n", device);
            return NULL;
        }
        if ((dev_node->flags & VFS_TYPE_MASK) != VFS_BLOCKDEVICE) {
            printf("EXT4: Not a block device: %s\n", device);
            return NULL;
        }
        port_idx = dev_node->inode;
        part_start = devfs_get_partition_start(dev_node);
    }

    dev = blkdev_get(port_idx);
    if (!dev) {
        printf("EXT4: No block device available\n");
        return NULL;
    }

    fs = (ext4_fs_t *)kmalloc(sizeof(ext4_fs_t));
    if (!fs) {
        printf("EXT4: Failed to allocate filesystem structure\n");
        return NULL;
    }

    memset(fs, 0, sizeof(ext4_fs_t));
    fs->port_index = port_idx;
    fs->partition_start_lba = part_start;
    mutex_init(&fs->lock);

    fs->inode_cache = NULL;

    fs->block_cache_count = 0;
    fs->block_cache = NULL;

    if (ext4_read_superblock(fs) != 0) {
        printf("EXT4: Failed to read superblock\n");
        ext4_drop_block_cache(fs);
        ext4_drop_inode_cache(fs);
        kfree(fs);
        return NULL;
    }

    if (ext4_validate_superblock(&fs->sb) != 0) {
        printf("EXT4: Invalid superblock\n");
        ext4_drop_block_cache(fs);
        ext4_drop_inode_cache(fs);
        kfree(fs);
        return NULL;
    }

    ext4_print_superblock(&fs->sb);

    if (ext4_prepare_rw_mount(fs) != 0) {
        printf("EXT4: Filesystem recovery failed\n");
        ext4_drop_block_cache(fs);
        ext4_drop_inode_cache(fs);
        kfree(fs);
        return NULL;
    }

    root = ext4_create_vfs_node(fs, EXT4_ROOT_INO, "/");
    if (!root) {
        printf("EXT4: Failed to create root node\n");
        ext4_drop_block_cache(fs);
        ext4_drop_inode_cache(fs);
        kfree(fs);
        return NULL;
    }
    root->flags &= ~VFS_DYNAMIC;
    root->ref_count = 1;

    fs->root_node = root;
    ext4_mount_list_add(fs);

    return root;
}

static int ext4_do_unmount(vfs_node_t *mountpoint) {
    ext4_fs_t *fs;
    ext4_vfs_private_t *priv;
    ext4_fs_t *cur;

    fs = NULL;
    mutex_lock(&ext4_mounts_lock);
    if (mountpoint && mountpoint->private_data) {
        priv = (ext4_vfs_private_t *)mountpoint->private_data;
        fs = priv->fs;
    }
    if (!fs && mountpoint) {
        cur = ext4_mounts_head;
        while (cur) {
            if (cur->root_node == mountpoint) {
                fs = cur;
                break;
            }
            cur = cur->next_mount;
        }
    }
    if (!fs) {
        fs = mounted_fs;
    }
    if (!fs) {
        mutex_unlock(&ext4_mounts_lock);
        return -1;
    }

    ext4_mount_list_remove_locked(fs);
    mutex_lock(&fs->lock);

    if (ext4_sync(fs) != 0 && blkdev_exists(fs->port_index)) {
        ext4_mount_list_add_locked(fs);
        mutex_unlock(&fs->lock);
        mutex_unlock(&ext4_mounts_lock);
        return -1;
    }
    ext4_flush_cache(fs);

    if (ext4_mark_clean(fs) != 0 && blkdev_exists(fs->port_index)) {
        ext4_mount_list_add_locked(fs);
        mutex_unlock(&fs->lock);
        mutex_unlock(&ext4_mounts_lock);
        return -1;
    }

    ext4_discard_truncate(fs);
    ext4_free_vfs_nodes(fs);

    if (fs->block_cache) {
        ext4_drop_block_cache(fs);
    }

    ext4_drop_inode_cache(fs);

    mutex_unlock(&fs->lock);
    mutex_unlock(&ext4_mounts_lock);
    kfree(fs);

    return 0;
}

void KERNEL_INIT ext4_init(void) {
    mutex_init(&ext4_mounts_lock);
}

int ext4_get_stats(uint64_t *total_blocks, uint64_t *free_blocks, uint32_t *block_size) {
    ext4_fs_t *fs;

    fs = mounted_fs;
    if (!fs) {
        return -1;
    }
    if (total_blocks) *total_blocks = fs->total_blocks;
    if (free_blocks) {
        *free_blocks = fs->sb.s_free_blocks_count_lo;
        if (fs->is_64bit)
            *free_blocks |= (uint64_t)fs->sb.s_free_blocks_count_hi << 32;
    }
    if (block_size) *block_size = fs->block_size;
    return 0;
}

static int ext4_vfs_statfs(vfs_node_t *root, vfs_statfs_t *st) {
    ext4_vfs_private_t *priv;
    ext4_fs_t *fs;

    if (!root || !root->private_data) return -EINVAL;
    priv = root->private_data;
    fs = priv->fs;
    mutex_lock(&fs->lock);
    st->type = EXT4_SUPER_MAGIC;
    st->bsize = fs->block_size;
    st->blocks = fs->total_blocks;
    st->bfree = fs->sb.s_free_blocks_count_lo;
    st->reserved = fs->sb.s_r_blocks_count_lo;
    if (fs->is_64bit) {
        st->bfree |= (uint64_t)fs->sb.s_free_blocks_count_hi << 32;
        st->reserved |= (uint64_t)fs->sb.s_r_blocks_count_hi << 32;
    }
    st->files = fs->total_inodes;
    st->ffree = fs->sb.s_free_inodes_count;
    mutex_unlock(&fs->lock);
    return 0;
}

void KERNEL_INIT ext4_vfs_register(void) {
    ext4_fs_type.name = "ext4";
    ext4_fs_type.mount = ext4_do_mount;
    ext4_fs_type.unmount = ext4_do_unmount;
    ext4_fs_type.sync = ext4_vfs_sync;
    ext4_fs_type.mount_flags = ext4_vfs_mount_flags;
    ext4_fs_type.statfs = ext4_vfs_statfs;
    ext4_fs_type.next = NULL;

    vfs_register_fs(&ext4_fs_type);
}

static int ext4_vfs_sync(vfs_node_t *node, int data_only) {
    return ext4_sync_node(node, data_only);
}

static uint64_t ext4_vfs_mount_flags(vfs_node_t *root) {
    ext4_vfs_private_t *priv;

    priv = root ? (ext4_vfs_private_t *)root->private_data : NULL;
    return priv && priv->fs->read_only ? VFS_MS_RDONLY : 0;
}

ext4_fs_t *ext4_mount_disk(uint32_t port_index, const char *mountpoint) {
    blkdev_t *dev BLKDEV_REF = NULL;
    ext4_fs_t *fs;
    vfs_node_t *root;

    (void)mountpoint;
    dev = blkdev_get(port_index);
    if (!dev) {
        return NULL;
    }

    fs = (ext4_fs_t *)kmalloc(sizeof(ext4_fs_t));
    if (!fs) {
        return NULL;
    }

    memset(fs, 0, sizeof(ext4_fs_t));
    fs->port_index = port_index;
    mutex_init(&fs->lock);

    fs->inode_cache = NULL;

    fs->block_cache_count = 0;
    fs->block_cache = NULL;

    if (ext4_read_superblock(fs) != 0) {
        ext4_drop_block_cache(fs);
        ext4_drop_inode_cache(fs);
        kfree(fs);
        return NULL;
    }

    if (ext4_validate_superblock(&fs->sb) != 0) {
        ext4_drop_block_cache(fs);
        ext4_drop_inode_cache(fs);
        kfree(fs);
        return NULL;
    }

    if (ext4_prepare_rw_mount(fs) != 0) {
        ext4_drop_block_cache(fs);
        ext4_drop_inode_cache(fs);
        kfree(fs);
        return NULL;
    }

    root = ext4_create_vfs_node(fs, EXT4_ROOT_INO, "/");
    if (!root) {
        ext4_drop_block_cache(fs);
        ext4_drop_inode_cache(fs);
        kfree(fs);
        return NULL;
    }
    root->flags &= ~VFS_DYNAMIC;
    root->ref_count = 1;

    fs->root_node = root;
    ext4_mount_list_add(fs);

    return fs;
}

int ext4_unmount(ext4_fs_t *fs) {
    if (!fs) {
        return -1;
    }

    mutex_lock(&ext4_mounts_lock);
    ext4_mount_list_remove_locked(fs);
    mutex_lock(&fs->lock);

    if (ext4_sync(fs) != 0 && blkdev_exists(fs->port_index)) {
        ext4_mount_list_add_locked(fs);
        mutex_unlock(&fs->lock);
        mutex_unlock(&ext4_mounts_lock);
        return -1;
    }
    ext4_flush_cache(fs);

    if (ext4_mark_clean(fs) != 0 && blkdev_exists(fs->port_index)) {
        ext4_mount_list_add_locked(fs);
        mutex_unlock(&fs->lock);
        mutex_unlock(&ext4_mounts_lock);
        return -1;
    }

    ext4_discard_truncate(fs);
    ext4_free_vfs_nodes(fs);

    if (fs->block_cache) {
        ext4_drop_block_cache(fs);
    }

    ext4_drop_inode_cache(fs);

    mutex_unlock(&fs->lock);
    mutex_unlock(&ext4_mounts_lock);
    kfree(fs);
    return 0;
}

int ext4_sync_metadata(ext4_fs_t *fs) {
    int ret;

    if (!fs) {
        return -1;
    }

    ret = ext4_sync_blocks(fs);
    if (ret != 0) return ret;
    ret = ext4_flush_device(fs);
    if (ret != 0) return ret;
    ret = ext4_sync_inodes(fs);
    if (ret != 0) return ret;
    ret = ext4_sync_blocks(fs);
    if (ret != 0) return ret;
    if (fs->super_dirty) {
        ret = ext4_write_superblock(fs);
        if (ret != 0) {
            return ret;
        }
        fs->super_dirty = false;
    }
    ret = ext4_flush_device(fs);
    if (ret != 0) return ret;
    ext4_reclaim_clean_blocks(fs, 0);
    ext4_compact_block_cache(fs);
    ext4_reclaim_inodes(fs);
    return 0;
}

int ext4_sync(ext4_fs_t *fs) {
    if (!fs) return -1;
    if (fs->truncate_pending) return ext4_retry_truncate(fs);
    return ext4_sync_metadata(fs);
}

int ext4_sync_mounted(void) {
    ext4_fs_t *fs;
    int ret;

    ret = -1;
    mutex_lock(&ext4_mounts_lock);
    fs = mounted_fs;
    if (fs)
        mutex_lock(&fs->lock);
    mutex_unlock(&ext4_mounts_lock);
    if (fs) {
        ret = ext4_sync(fs);
        mutex_unlock(&fs->lock);
    }
    return ret;
}

int ext4_sync_data(ext4_fs_t *fs) {
    int ret;

    if (!fs) {
        return -1;
    }

    ret = ext4_sync_blocks(fs);
    if (ret != 0) return ret;
    ret = ext4_flush_device(fs);
    if (ret != 0) return ret;
    ret = ext4_sync_blocks(fs);
    if (ret != 0) return ret;
    ret = ext4_flush_device(fs);
    if (ret != 0) return ret;
    return 0;
}

int ext4_sync_file_range(vfs_node_t *node, uint64_t start, uint64_t end,
                          unsigned int flags) {
    ext4_vfs_private_t *priv;
    ext4_inode_cache_t *inode;
    ext4_fs_t *fs;
    uint64_t block;
    uint64_t limit;
    uint64_t physical;
    uint64_t available;
    uint32_t run;
    uint32_t index;
    int result;

    priv = node->private_data;
    if (!priv) return -EIO;
    fs = priv->fs;
    mutex_lock(&fs->lock);
    inode = ext4_get_inode(fs, priv->ino);
    if (!inode) {
        mutex_unlock(&fs->lock);
        return -EIO;
    }
    limit = ext4_inode_get_size(&inode->inode);
    if (end > limit) end = limit;
    result = 0;
    if (start < end) {
        block = start / fs->block_size;
        limit = (end - 1) / fs->block_size + 1;
        while (block < limit && !result) {
            available = limit - block;
            run = ext4_inode_get_run(fs, &inode->inode, block,
                available > UINT32_MAX ? UINT32_MAX : (uint32_t)available, &physical);
            if (!run) {
                result = -EIO;
                break;
            }
            if (physical && (flags & 7u))
                ext4_wait_file_blocks(fs, physical, run);
            if (physical && (flags & 2u)) {
                for (index = 0; index < run; index++) {
                    if (ext4_write_cached_block(fs, physical + index) == 0) continue;
                    result = -EIO;
                    break;
                }
            }
            block += run;
        }
    }
    ext4_release_inode(inode);
    mutex_unlock(&fs->lock);
    return result;
}

int ext4_sync_node(vfs_node_t *node, int data_only) {
    ext4_fs_t *fs;
    int ret;

    if (!node) return -1;
    fs = ext4_find_node_mount(node);
    if (!fs) return 0;
    mutex_lock(&fs->lock);
    if (data_only && !fs->truncate_pending)
        ret = ext4_sync_data(fs);
    else
        ret = ext4_sync(fs);
    mutex_unlock(&fs->lock);
    return ret;
}

int ext4_set_times_node(vfs_node_t *node, const vfs_time_t times[3]) {
    ext4_vfs_private_t *priv;
    ext4_inode_cache_t *ic;

    if (!node || !node->private_data) return -1;
    priv = (ext4_vfs_private_t *)node->private_data;
    if (priv->fs->read_only) return -1;
    mutex_lock(&priv->fs->lock);
    ic = ext4_get_inode(priv->fs, priv->ino);
    if (!ic) {
        mutex_unlock(&priv->fs->lock);
        return -1;
    }
    if (times[0].nsec != VFS_TIME_OMIT) {
        node->atime = ext4_inode_set_time_nsec(priv->fs, &ic->inode, times[0].sec,
            times[0].nsec, offsetof(ext4_inode_t, i_atime),
            offsetof(ext4_inode_t, i_atime_extra));
        node->atime_nsec = ext4_inode_get_nsec(priv->fs, &ic->inode,
            offsetof(ext4_inode_t, i_atime_extra));
    }
    if (times[1].nsec != VFS_TIME_OMIT) {
        node->mtime = ext4_inode_set_time_nsec(priv->fs, &ic->inode, times[1].sec,
            times[1].nsec, offsetof(ext4_inode_t, i_mtime),
            offsetof(ext4_inode_t, i_mtime_extra));
        node->mtime_nsec = ext4_inode_get_nsec(priv->fs, &ic->inode,
            offsetof(ext4_inode_t, i_mtime_extra));
    }
    if (times[2].nsec != VFS_TIME_OMIT) {
        node->ctime = ext4_inode_set_time_nsec(priv->fs, &ic->inode, times[2].sec,
            times[2].nsec, offsetof(ext4_inode_t, i_ctime),
            offsetof(ext4_inode_t, i_ctime_extra));
        node->ctime_nsec = ext4_inode_get_nsec(priv->fs, &ic->inode,
            offsetof(ext4_inode_t, i_ctime_extra));
    }
    ext4_mark_inode_dirty(ic);
    ext4_release_inode(ic);
    mutex_unlock(&priv->fs->lock);
    return 0;
}

int ext4_mknod_node(vfs_node_t *parent, const char *name, uint64_t mode) {
    ext4_vfs_private_t *priv;
    uint16_t inode_type;
    int result;

    if (!parent || !parent->private_data || !name) return -1;
    inode_type = (uint16_t)(mode & 0xF000);
    if (inode_type != EXT4_S_IFIFO && inode_type != EXT4_S_IFSOCK)
        return -1;
    priv = (ext4_vfs_private_t *)parent->private_data;
    if (priv->fs->read_only) return -1;
    mutex_lock(&priv->fs->lock);
    result = ext4_create_owned_file(priv->fs, priv->ino, name,
                                    (uint16_t)(inode_type | (mode & 07777)),
                                    current_task ? current_task->euid : 0,
                                    current_task ? current_task->egid : 0);
    mutex_unlock(&priv->fs->lock);
    return result < 0 ? result : 0;
}

int ext4_exchange_nodes(vfs_node_t *old_parent, const char *old_name,
                        vfs_node_t *new_parent, const char *new_name) {
    ext4_vfs_private_t *old_priv;
    ext4_vfs_private_t *new_priv;
    char temporary[VFS_MAX_NAME];
    uint32_t existing;
    unsigned int attempt;
    int result;
    int stage;

    if (!old_parent || !new_parent || !old_name || !new_name ||
        !old_parent->private_data || !new_parent->private_data) return -1;
    old_priv = (ext4_vfs_private_t *)old_parent->private_data;
    new_priv = (ext4_vfs_private_t *)new_parent->private_data;
    if (old_priv->fs != new_priv->fs || old_priv->fs->read_only) return -1;
    mutex_lock(&old_priv->fs->lock);
    attempt = 0;
    for (;;) {
        snprintf(temporary, sizeof(temporary), ".lebex-%u-%u-%u",
                 old_priv->ino, new_priv->ino, attempt);
        result = ext4_dir_lookup(old_priv->fs, old_priv->ino, temporary,
                                 &existing);
        if (result != 0)
            break;
        if (attempt == (unsigned int)-1) {
            mutex_unlock(&old_priv->fs->lock);
            return -1;
        }
        attempt++;
    }
    stage = 0;
    result = ext4_rename_file(old_priv->fs, old_priv->ino, old_name,
                              old_priv->ino, temporary, 0);
    if (result == 0) {
        stage = 1;
        result = ext4_rename_file(old_priv->fs, new_priv->ino, new_name,
                                  old_priv->ino, old_name, 0);
    }
    if (result == 0) {
        stage = 2;
        result = ext4_rename_file(old_priv->fs, old_priv->ino, temporary,
                                  new_priv->ino, new_name, 0);
    }
    if (result != 0) {
        if (stage >= 2)
            ext4_rename_file(old_priv->fs, old_priv->ino, old_name,
                             new_priv->ino, new_name, 0);
        if (stage >= 1)
            ext4_rename_file(old_priv->fs, old_priv->ino, temporary,
                             old_priv->ino, old_name, 0);
    }
    mutex_unlock(&old_priv->fs->lock);
    return result;
}

uint64_t ext4_reclaimable_pages(void) {
    ext4_fs_t *fs;
    uint64_t pages;

    if (!mutex_trylock(&ext4_mounts_lock)) return 0;
    pages = 0;
    for (fs = ext4_mounts_head; fs; fs = fs->next_mount) {
        if (!mutex_trylock(&fs->lock)) continue;
        pages += (uint64_t)fs->reclaimable_blocks * (fs->block_size / PAGE_SIZE);
        mutex_unlock(&fs->lock);
    }
    mutex_unlock(&ext4_mounts_lock);
    return pages;
}

void ext4_reclaim_mounted_caches(uint32_t max_blocks) {
    ext4_fs_t *fs;

    mutex_lock(&ext4_mounts_lock);
    fs = ext4_mounts_head;
    while (fs) {
        mutex_lock(&fs->lock);
        ext4_reclaim_clean_blocks(fs, max_blocks);
        ext4_compact_block_cache(fs);
        ext4_reclaim_inodes(fs);
        mutex_unlock(&fs->lock);
        fs = fs->next_mount;
    }
    mutex_unlock(&ext4_mounts_lock);
}
