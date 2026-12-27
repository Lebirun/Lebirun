#ifndef SQUASHFS_H
#define SQUASHFS_H

#include <stdint.h>
#include <stddef.h>
#include <lebirun/vfs.h>

#define SQUASHFS_MAGIC      0x73717368
#define SQUASHFS_MAGIC_SWAP 0x68737173

#define SQUASHFS_ZLIB  1
#define SQUASHFS_LZMA  2
#define SQUASHFS_LZO   3
#define SQUASHFS_XZ    4
#define SQUASHFS_LZ4   5
#define SQUASHFS_ZSTD  6
#define SQUASHFS_NONE  0

#define SQUASHFS_DIR_TYPE           1
#define SQUASHFS_REG_TYPE           2
#define SQUASHFS_SYMLINK_TYPE       3
#define SQUASHFS_BLKDEV_TYPE        4
#define SQUASHFS_CHRDEV_TYPE        5
#define SQUASHFS_FIFO_TYPE          6
#define SQUASHFS_SOCKET_TYPE        7
#define SQUASHFS_LDIR_TYPE          8
#define SQUASHFS_LREG_TYPE          9
#define SQUASHFS_LSYMLINK_TYPE      10

#define SQUASHFS_INVALID_FRAG       0xFFFFFFFF
#define SQUASHFS_INVALID_BLK        (-1ULL)

typedef struct {
    uint32_t magic;
    uint32_t inode_count;
    uint32_t modification_time;
    uint32_t block_size;
    uint32_t fragment_entry_count;
    uint16_t compression_id;
    uint16_t block_log;
    uint16_t flags;
    uint16_t id_count;
    uint16_t version_major;
    uint16_t version_minor;
    uint64_t root_inode;
    uint64_t bytes_used;
    uint64_t id_table_start;
    uint64_t xattr_id_table_start;
    uint64_t inode_table_start;
    uint64_t directory_table_start;
    uint64_t fragment_table_start;
    uint64_t export_table_start;
} __attribute__((packed)) squashfs_super_t;

typedef struct squashfs_transfer_cache {
    uint8_t *data;
    uint64_t data_capacity;
    uint8_t *scratch;
    uint64_t scratch_capacity;
    uint64_t metadata_block;
    uint64_t metadata_size;
    uint64_t fragment_start;
    uint64_t fragment_stored_size;
    uint64_t fragment_size;
    uint64_t fragment_index;
    uint64_t fragment_entry_start;
    uint32_t fragment_entry_size;
    int metadata_valid;
    int fragment_valid;
    int fragment_entry_valid;
} squashfs_transfer_cache_t;

typedef struct {
    uint16_t inode_type;
    uint16_t mode;
    uint16_t uid_idx;
    uint16_t gid_idx;
    uint32_t mtime;
    uint32_t inode_number;
} __attribute__((packed)) squashfs_base_inode_t;

typedef struct {
    uint16_t inode_type;
    uint16_t mode;
    uint16_t uid_idx;
    uint16_t gid_idx;
    uint32_t mtime;
    uint32_t inode_number;
    uint32_t start_block;
    uint32_t nlink;
    uint16_t file_size;
    uint16_t offset;
    uint32_t parent_inode;
} __attribute__((packed)) squashfs_dir_inode_t;

typedef struct {
    uint16_t inode_type;
    uint16_t mode;
    uint16_t uid_idx;
    uint16_t gid_idx;
    uint32_t mtime;
    uint32_t inode_number;
    uint32_t nlink;
    uint32_t file_size;
    uint32_t start_block;
    uint16_t offset;
    uint32_t xattr;
    uint32_t parent_inode;
} __attribute__((packed)) squashfs_ldir_inode_t;

typedef struct {
    uint16_t inode_type;
    uint16_t mode;
    uint16_t uid_idx;
    uint16_t gid_idx;
    uint32_t mtime;
    uint32_t inode_number;
    uint32_t start_block;
    uint32_t fragment;
    uint32_t offset;
    uint32_t file_size;
} __attribute__((packed)) squashfs_reg_inode_t;

typedef struct {
    uint16_t inode_type;
    uint16_t mode;
    uint16_t uid_idx;
    uint16_t gid_idx;
    uint32_t mtime;
    uint32_t inode_number;
    uint64_t start_block;
    uint64_t file_size;
    uint64_t sparse;
    uint32_t nlink;
    uint32_t fragment;
    uint32_t offset;
    uint32_t xattr;
} __attribute__((packed)) squashfs_lreg_inode_t;

typedef struct {
    uint16_t inode_type;
    uint16_t mode;
    uint16_t uid_idx;
    uint16_t gid_idx;
    uint32_t mtime;
    uint32_t inode_number;
    uint32_t nlink;
    uint32_t symlink_size;
} __attribute__((packed)) squashfs_symlink_inode_t;

typedef struct {
    uint32_t count;
    uint32_t start_block;
    uint32_t inode_number;
} __attribute__((packed)) squashfs_dir_header_t;

typedef struct {
    uint16_t offset;
    int16_t inode_offset;
    uint16_t type;
    uint16_t name_size;
} __attribute__((packed)) squashfs_dir_entry_t;

typedef struct {
    uint64_t start_block;
    uint32_t size;
    uint32_t unused;
} __attribute__((packed)) squashfs_fragment_entry_t;

typedef struct squashfs_context {
    uint8_t *base;
    uint64_t size;
    squashfs_super_t *super;
    uint64_t block_size;
    uint16_t compression_id;
    uint64_t inode_table_start;
    uint64_t directory_table_start;
    uint64_t fragment_table_start;
    uint64_t id_table_start;
    uint64_t *id_table;
    squashfs_fragment_entry_t *fragment_table;
    uint64_t fragment_count;
} squashfs_context_t;

typedef struct squashfs_vfs_node {
    vfs_node_t vfs;
    uint64_t inode_ref;
    uint64_t start_block;
    uint64_t dir_block_offset;
    uint64_t parent_inode;
    uint64_t rd_last_index;
    uint64_t rd_last_pos;
    uint64_t rd_last_entry_count;
    uint16_t rd_last_group_remaining;
    uint32_t rd_last_inode_number;
    uint8_t *rd_cached_data;
    uint64_t rd_cached_size;
    int cached;
    struct squashfs_vfs_node *next_all;
    dirent_t rd_dirent;
} squashfs_vfs_node_t;

void squashfs_init(uint64_t mod_start, uint64_t mod_end);
void squashfs_vfs_register(void);
int squashfs_file_identity(vfs_node_t *node, uint64_t *inode);
squashfs_context_t *squashfs_get_context(void);
int squashfs_decompress(uint8_t *src, uint64_t src_len, uint8_t *dst, uint64_t dst_len, uint16_t comp_id);
void squashfs_flush_cache(void);
uint64_t squashfs_reclaimable_pages(void);
void squashfs_set_access_blocked(int blocked);
void squashfs_cache_stats(uint64_t *nodes, uint64_t *capacity, uint64_t *bytes, uint64_t *data_bytes);
void squashfs_decomp_stats(uint64_t *failures, uint64_t *oversize, uint64_t *padded);
uint64_t squashfs_get_module_pages(void);
uint64_t squashfs_transfer_window_size(vfs_node_t *node);
uint64_t squashfs_transfer_read(vfs_node_t *node, uint64_t offset,
                                uint64_t size, uint8_t *buffer,
                                uint64_t capacity);
uint64_t squashfs_transfer_read_view(vfs_node_t *node, uint64_t offset,
                                     uint64_t size,
                                     squashfs_transfer_cache_t *cache,
                                     uint8_t **view);

#endif
