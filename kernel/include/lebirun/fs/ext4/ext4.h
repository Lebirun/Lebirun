#ifndef EXT4_H
#define EXT4_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <lebirun/vfs.h>
#include <lebirun/mutex.h>
#include <lebirun/fs/ext4/ext4_types.h>

#define EXT4_MAX_BLOCK_SIZE     65536
#define EXT4_MIN_BLOCK_SIZE     1024

struct ext4_fs;

typedef struct {
    uint64_t block_num;
    uint8_t *data;
    bool dirty;
    uint32_t ref_count;
    uint32_t last_access;
    uint32_t hash_next;
} ext4_block_cache_entry_t;

typedef struct ext4_io {
    uint64_t start;
    uint64_t count;
    volatile int done;
    struct ext4_io *next;
} ext4_io_t;

typedef struct ext4_inode_cache {
    uint32_t ino;
    ext4_inode_t inode;
    bool dirty;
    uint32_t ref_count;
    struct ext4_fs *fs;
    vfs_node_t *vfs_node;
    struct ext4_inode_cache *next;
} ext4_inode_cache_t;

struct ext4_truncate_reclaim;

typedef struct ext4_fs {
    uint32_t port_index;
    uint64_t partition_start_lba;
    ext4_superblock_t sb;
    uint32_t block_size;
    uint32_t inodes_per_block;
    uint64_t groups_count;
    uint32_t sectors_per_block;
    uint32_t inode_size;
    uint32_t first_data_block;
    uint64_t total_blocks;
    uint64_t total_inodes;
    bool use_extents;
    bool is_64bit;
    bool metadata_csum;
    bool gdt_csum;
    bool read_only;
    uint32_t csum_seed;
    uint32_t desc_size;
    ext4_block_cache_entry_t *block_cache;
    uint32_t block_cache_count;
    uint32_t block_cache_buckets;
    uint32_t *block_cache_hash;
    ext4_inode_cache_t *inode_cache;
    uint32_t itable_group;
    uint32_t reclaimable_blocks;
    uint64_t itable_block;
    mutex_t lock;
    uint32_t cache_tick;
    uint32_t alloc_last_group;
    uint32_t alloc_last_bit;
    uint64_t free_gen;
    ext4_io_t *io_inflight;
    ext4_inode_cache_t *truncate_pending;
    struct ext4_truncate_reclaim *truncate_reclaim;
    bool super_dirty;
    vfs_node_t *root_node;
    vfs_node_t *vfs_nodes;
    struct ext4_fs *next_mount;
} ext4_fs_t;

int ext4_read_superblock(ext4_fs_t *fs);
int ext4_write_superblock(ext4_fs_t *fs);
int ext4_sync_inodes(ext4_fs_t *fs);
void ext4_reclaim_inodes(ext4_fs_t *fs);
void ext4_drop_inode_cache(ext4_fs_t *fs);
int ext4_validate_superblock(ext4_superblock_t *sb);
void ext4_print_superblock(ext4_superblock_t *sb);

int ext4_read_block(ext4_fs_t *fs, uint64_t block, void *buffer);
int ext4_read_blocks(ext4_fs_t *fs, uint64_t block, uint32_t count,
                     void *buffer);
int ext4_read_blocks_unlocked(ext4_fs_t *fs, uint64_t block, uint32_t count,
                              void *buffer);
int ext4_write_blocks_unlocked(ext4_fs_t *fs, uint64_t block, uint32_t count,
                               const void *buffer);
int ext4_write_block(ext4_fs_t *fs, uint64_t block, const void *buffer);
int ext4_write_blocks(ext4_fs_t *fs, uint64_t block, uint32_t count, const void *buffer);
uint8_t *ext4_get_block(ext4_fs_t *fs, uint64_t block);
uint8_t *ext4_get_block_overwrite(ext4_fs_t *fs, uint64_t block);
int ext4_zero_block(ext4_fs_t *fs, uint64_t block);
void ext4_release_block(ext4_fs_t *fs, uint64_t block);
int ext4_reclaim_clean_blocks(ext4_fs_t *fs, uint32_t max_blocks);
void ext4_compact_block_cache(ext4_fs_t *fs);
void ext4_drop_block_cache(ext4_fs_t *fs);
void ext4_wait_file_blocks(ext4_fs_t *fs, uint64_t block, uint64_t count);
int ext4_write_cached_block(ext4_fs_t *fs, uint64_t block);
int ext4_sync_blocks(ext4_fs_t *fs);
int ext4_read_group_desc(ext4_fs_t *fs, uint64_t group, ext4_group_desc_t *desc);
int ext4_write_group_desc(ext4_fs_t *fs, uint64_t group, ext4_group_desc_t *desc);
int64_t ext4_alloc_block(ext4_fs_t *fs, uint64_t hint);
uint32_t ext4_alloc_block_run(ext4_fs_t *fs, uint64_t hint,
                              uint32_t max_count, uint64_t *first_block);
int ext4_free_block(ext4_fs_t *fs, uint64_t block);
int ext4_free_blocks(ext4_fs_t *fs, uint64_t block, uint64_t count);

int ext4_read_inode(ext4_fs_t *fs, uint32_t ino, ext4_inode_t *inode);
int ext4_write_inode(ext4_fs_t *fs, uint32_t ino, ext4_inode_t *inode);
int64_t ext4_inode_get_time(const ext4_fs_t *fs, const ext4_inode_t *inode,
                            uint32_t seconds, size_t extra_offset);
uint32_t ext4_inode_get_nsec(const ext4_fs_t *fs, const ext4_inode_t *inode,
                             size_t offset);
int64_t ext4_inode_set_time_nsec(const ext4_fs_t *fs, ext4_inode_t *inode,
                                 int64_t seconds, uint32_t nsec, size_t offset,
                                 size_t extra_offset);
int64_t ext4_inode_set_time(const ext4_fs_t *fs, ext4_inode_t *inode,
                            int64_t seconds, size_t offset, size_t extra_offset);
#define EXT4_INODE_GET_TIME(fs, inode, field) \
    ext4_inode_get_time(fs, inode, (inode)->field, offsetof(ext4_inode_t, field##_extra))
#define EXT4_INODE_SET_TIME(fs, inode, field, seconds) \
    ext4_inode_set_time(fs, inode, seconds, offsetof(ext4_inode_t, field), \
                        offsetof(ext4_inode_t, field##_extra))
ext4_inode_cache_t *ext4_get_inode(ext4_fs_t *fs, uint32_t ino);
void ext4_release_inode(ext4_inode_cache_t *ic);
int ext4_alloc_inode(ext4_fs_t *fs, uint16_t mode, uint32_t uid, uint32_t gid);
int ext4_create_owned_file(ext4_fs_t *fs, uint32_t parent_ino, const char *name,
                           uint16_t mode, uint32_t uid, uint32_t gid);
int ext4_free_inode(ext4_fs_t *fs, uint32_t ino);
uint64_t ext4_inode_get_size(ext4_inode_t *inode);
void ext4_inode_set_size(ext4_inode_t *inode, uint64_t size);
uint64_t ext4_inode_get_block(ext4_fs_t *fs, ext4_inode_t *inode, uint64_t logical_block);
int ext4_inode_seek_sparse(ext4_fs_t *fs, ext4_inode_t *inode,
                          uint64_t *offset, int whence);
uint32_t ext4_inode_get_run(ext4_fs_t *fs, ext4_inode_t *inode, uint64_t block,
                          uint32_t max_blocks, uint64_t *physical);
int ext4_inode_set_block(ext4_fs_t *fs, ext4_inode_cache_t *ic, uint64_t logical_block, uint64_t phys_block);
void ext4_inode_add_blocks(ext4_fs_t *fs, ext4_inode_t *inode, int64_t blocks);
int ext4_ext_map(ext4_fs_t *fs, ext4_inode_cache_t *ic, uint64_t logical, uint64_t phys);
int ext4_ext_truncate(ext4_fs_t *fs, ext4_inode_cache_t *ic, uint64_t size);
int ext4_truncate_inode(ext4_fs_t *fs, ext4_inode_cache_t *ic, uint64_t size);

void ext4_csum_init(ext4_fs_t *fs);
void ext4_super_csum(ext4_fs_t *fs);
void ext4_desc_csum(ext4_fs_t *fs, uint32_t group, uint8_t *raw);
void ext4_inode_csum(ext4_fs_t *fs, uint32_t ino, uint8_t *raw);
void ext4_bitmap_csum(ext4_fs_t *fs, ext4_group_desc_t *desc, const uint8_t *bitmap, int inode);
uint32_t ext4_dir_tail_size(ext4_fs_t *fs, const uint8_t *block);
void ext4_dir_set_tail(ext4_fs_t *fs, uint8_t *block);
void ext4_extent_csum(ext4_fs_t *fs, uint32_t ino, const ext4_inode_t *inode, uint8_t *block);
void ext4_dir_csum(ext4_fs_t *fs, uint32_t ino, const ext4_inode_t *dir, uint8_t *block);
uint32_t ext4_jsb_csum(const uint8_t *jsb);

int ext4_dir_lookup(ext4_fs_t *fs, uint32_t dir_ino, const char *name, uint32_t *result_ino);
int ext4_dir_add_entry(ext4_fs_t *fs, uint32_t dir_ino, const char *name, uint32_t ino, uint8_t file_type);
int ext4_dir_remove_entry(ext4_fs_t *fs, uint32_t dir_ino, const char *name);
int ext4_dir_replace_entry(ext4_fs_t *fs, uint32_t dir_ino, const char *name,
                           uint32_t ino, uint8_t type);
int ext4_vfs_inode_held(ext4_fs_t *fs, uint32_t ino, int orphaned);
int ext4_finish_orphan(ext4_fs_t *fs, uint32_t ino);
int ext4_dir_iterate(ext4_fs_t *fs, uint32_t dir_ino, int (*callback)(ext4_dir_entry_t *, void *), void *ctx);
int ext4_dir_is_empty(ext4_fs_t *fs, uint32_t dir_ino);
int ext4_dir_get_entry(ext4_fs_t *fs, uint32_t dir_ino, uint32_t index, ext4_dir_entry_t *entry);

uint64_t ext4_file_read(ext4_fs_t *fs, uint32_t ino, uint64_t offset, uint64_t size, uint8_t *buffer);
uint64_t ext4_file_write(ext4_fs_t *fs, uint32_t ino, uint64_t offset, uint64_t size, const uint8_t *buffer);
uint64_t ext4_file_write_workspace(ext4_fs_t *fs, uint32_t ino,
                                   uint64_t offset, uint64_t size,
                                   const uint8_t *buffer, uint8_t *scratch,
                                   uint64_t scratch_capacity);
int ext4_file_truncate(ext4_fs_t *fs, uint32_t ino, uint64_t size);

void ext4_init(void);
void ext4_vfs_register(void);
void ext4_drop_vfs_node(ext4_fs_t *fs, vfs_node_t *node);
int ext4_prepare_root_node(vfs_node_t *node);
ext4_fs_t *ext4_mount_disk(uint32_t port_index, const char *mountpoint);
int ext4_unmount(ext4_fs_t *fs);
int ext4_sync(ext4_fs_t *fs);
int ext4_sync_metadata(ext4_fs_t *fs);
int ext4_retry_truncate(ext4_fs_t *fs);
void ext4_discard_truncate(ext4_fs_t *fs);
int ext4_sync_data(ext4_fs_t *fs);
int ext4_sync_mounted(void);
int ext4_sync_file_range(vfs_node_t *node, uint64_t start, uint64_t end,
                          unsigned int flags);
int ext4_sync_node(vfs_node_t *node, int data_only);
int ext4_set_times_node(vfs_node_t *node, const vfs_time_t times[3]);
int ext4_mknod_node(vfs_node_t *parent, const char *name, uint64_t mode);
int ext4_exchange_nodes(vfs_node_t *old_parent, const char *old_name,
                        vfs_node_t *new_parent, const char *new_name);
void ext4_reclaim_mounted_caches(uint32_t max_blocks);
uint64_t ext4_reclaimable_pages(void);
int ext4_inplace_write_range(vfs_node_t *node, uint64_t offset, uint64_t size);
uint64_t ext4_transfer_write(vfs_node_t *node, uint64_t offset,
                             uint64_t size, uint8_t *buffer,
                             uint8_t *scratch,
                             uint64_t scratch_capacity);

uint8_t ext4_type_to_vfs(uint8_t ext4_type);
uint8_t ext4_mode_to_type(uint16_t mode);
int ext4_get_stats(uint64_t *total_blocks, uint64_t *free_blocks, uint32_t *block_size);
int ext4_vfs_symlink_node(vfs_node_t *parent, const char *name, const char *target);
int ext4_vfs_link_node(vfs_node_t *source, vfs_node_t *parent,
                       const char *name);
int ext4_journal_replay(ext4_fs_t *fs);

#endif
