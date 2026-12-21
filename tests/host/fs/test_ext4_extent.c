#include <errno.h>
#include <string.h>

#include <lebirun/fs/ext4/ext4.h>
#include <lebirun/vfs.h>

#include "host.h"

enum { EXTENT_BLOCK = 80, BLOCK_SIZE = 1024 };

static _Alignas(8) uint8_t leaf_storage[BLOCK_SIZE];
static int allocations;
static int pins;

int64_t ext4_alloc_block(ext4_fs_t *fs, uint64_t hint)
{
    assert(fs->block_size == BLOCK_SIZE && hint == 0 && allocations == 0);
    allocations++;
    return EXTENT_BLOCK;
}

uint8_t *ext4_get_block(ext4_fs_t *fs, uint64_t block)
{
    assert(fs->block_size == BLOCK_SIZE && block == EXTENT_BLOCK);
    pins++;
    return leaf_storage;
}

uint8_t *ext4_get_block_overwrite(ext4_fs_t *fs, uint64_t block)
{
    return ext4_get_block(fs, block);
}

int ext4_free_block(ext4_fs_t *fs, uint64_t block)
{
    assert(fs->block_size == BLOCK_SIZE && block == EXTENT_BLOCK);
    return 0;
}

void ext4_release_block(ext4_fs_t *fs, uint64_t block)
{
    assert(fs->block_size == BLOCK_SIZE && block == EXTENT_BLOCK && pins > 0);
    pins--;
}

void ext4_mark_block_dirty(ext4_fs_t *fs, uint64_t block)
{
    assert(fs->block_size == BLOCK_SIZE && block == EXTENT_BLOCK && pins > 0);
}

static void test_extent_merge_and_overlap(void)
{
    ext4_fs_t fs = {.block_size = BLOCK_SIZE, .sectors_per_block = 2};
    ext4_inode_cache_t inode = {0};
    ext4_extent_header_t *root = (void *)inode.inode.i_block;
    ext4_extent_t *entry = (void *)(root + 1);
    const uint64_t physical = 0x100000012ULL;

    root->eh_magic = EXT4_EXTENT_MAGIC;
    root->eh_max = 4;
    assert(ext4_ext_map(&fs, &inode, 9, physical) == 0);
    assert(ext4_ext_map(&fs, &inode, 10, physical + 1) == 0);
    assert(root->eh_entries == 1 && entry->ee_block == 9 && entry->ee_len == 2);
    assert(entry->ee_start_hi == 1 && entry->ee_start_lo == 0x12);
    assert(ext4_ext_map(&fs, &inode, 10, 99) == -1);
    assert(root->eh_entries == 1 && entry->ee_len == 2);
}

static void test_extent_root_growth(void)
{
    ext4_fs_t fs = {.block_size = BLOCK_SIZE, .sectors_per_block = 2};
    ext4_inode_cache_t inode = {0};
    ext4_extent_header_t *root = (void *)inode.inode.i_block;
    const ext4_extent_idx_t *index = (const void *)(root + 1);
    const ext4_extent_header_t *leaf = (const void *)leaf_storage;
    const ext4_extent_t *entry = (const void *)(leaf + 1);
    unsigned i;

    inode.inode.i_flags = EXT4_INODE_FLAG_EXTENTS;
    root->eh_magic = EXT4_EXTENT_MAGIC;
    root->eh_max = 4;
    for (i = 0; i < 5; i++)
        assert(ext4_ext_map(&fs, &inode, 4 + 2 * i, 100 + 2 * i) == 0);
    assert(allocations == 1 && pins == 0 && inode.inode.i_blocks_lo == 2);
    assert(root->eh_depth == 1 && root->eh_entries == 1);
    assert(index->ei_block == 4 && index->ei_leaf_lo == EXTENT_BLOCK);
    assert(leaf->eh_magic == EXT4_EXTENT_MAGIC && leaf->eh_depth == 0 && leaf->eh_entries == 5);
    for (i = 0; i < 5; i++) {
        assert(entry[i].ee_block == 4 + 2 * i && entry[i].ee_len == 1);
        assert(entry[i].ee_start_lo == 100 + 2 * i);
    }
    assert(ext4_inode_get_block(&fs, &inode.inode, 12) == 108 && pins == 0);
    assert(ext4_inode_get_block(&fs, &inode.inode, 11) == 0 && pins == 0);
}

static void test_sparse_seek_through_direct_and_indirect_blocks(void)
{
    ext4_fs_t fs = {.block_size = BLOCK_SIZE};
    ext4_inode_t inode = {.i_mode = EXT4_S_IFREG};
    uint32_t *pointers = (void *)leaf_storage;
    uint64_t offset = 0;

    ext4_inode_set_size(&inode, (EXT4_NDIR_BLOCKS + 6) * BLOCK_SIZE + 12);
    inode.i_block[2] = 90;
    inode.i_block[EXT4_IND_BLOCK] = EXTENT_BLOCK;
    memset(leaf_storage, 0, sizeof(leaf_storage));
    pointers[3] = 91;
    assert(ext4_inode_seek_sparse(&fs, &inode, &offset, VFS_SEEK_DATA) == 0);
    assert(offset == 2 * BLOCK_SIZE);
    offset++;
    assert(ext4_inode_seek_sparse(&fs, &inode, &offset, VFS_SEEK_HOLE) == 0);
    assert(offset == 3 * BLOCK_SIZE);
    assert(ext4_inode_seek_sparse(&fs, &inode, &offset, VFS_SEEK_DATA) == 0);
    assert(offset == (EXT4_NDIR_BLOCKS + 3) * BLOCK_SIZE);
    assert(ext4_inode_seek_sparse(&fs, &inode, &offset, VFS_SEEK_HOLE) == 0);
    assert(offset == (EXT4_NDIR_BLOCKS + 4) * BLOCK_SIZE);
    assert(ext4_inode_seek_sparse(&fs, &inode, &offset, VFS_SEEK_DATA) == -ENXIO);
    offset = ext4_inode_get_size(&inode);
    assert(ext4_inode_seek_sparse(&fs, &inode, &offset, VFS_SEEK_HOLE) == -ENXIO);
    assert(pins == 0);
}

static void test_sparse_seek_treats_unwritten_extent_as_hole(void)
{
    ext4_fs_t fs = {.block_size = BLOCK_SIZE};
    ext4_inode_t inode = {.i_mode = EXT4_S_IFREG, .i_flags = EXT4_INODE_FLAG_EXTENTS};
    ext4_extent_header_t *root = (void *)inode.i_block;
    ext4_extent_t *entry = (void *)(root + 1);
    uint64_t offset = 0;

    root->eh_magic = EXT4_EXTENT_MAGIC;
    root->eh_entries = 2;
    root->eh_max = 4;
    entry[0] = (ext4_extent_t){.ee_len = 32770, .ee_start_lo = 80};
    entry[1] = (ext4_extent_t){.ee_block = 2, .ee_len = 2, .ee_start_lo = 82};
    ext4_inode_set_size(&inode, 3 * BLOCK_SIZE + 51);
    assert(ext4_inode_seek_sparse(&fs, &inode, &offset, VFS_SEEK_HOLE) == 0 && offset == 0);
    assert(ext4_inode_seek_sparse(&fs, &inode, &offset, VFS_SEEK_DATA) == 0);
    assert(offset == 2 * BLOCK_SIZE);
    assert(ext4_inode_seek_sparse(&fs, &inode, &offset, VFS_SEEK_HOLE) == 0);
    assert(offset == ext4_inode_get_size(&inode));
}

int main(void)
{
    RUN(test_extent_merge_and_overlap);
    RUN(test_extent_root_growth);
    RUN(test_sparse_seek_through_direct_and_indirect_blocks);
    RUN(test_sparse_seek_treats_unwritten_extent_as_hole);
    return 0;
}
