#include <string.h>

#include <lebirun/blkdev.h>
#include <lebirun/fs/ext4/ext4.h>
#include <lebirun/mem_map.h>

#include "host.h"

static ext4_superblock_t disk_super;
static uint8_t sector_buffer[PAGE_SIZE];
static blkdev_t disk;
static int disk_refs;
static int buffer_active;

blkdev_t *blkdev_get(uint64_t index)
{
    assert(index == 1 && disk_refs == 0);
    disk_refs++;
    return &disk;
}

void blkdev_put(blkdev_t *dev)
{
    assert(dev == &disk && disk_refs == 1);
    disk_refs--;
}

void *slab_page_alloc(size_t size)
{
    assert(size == sizeof(sector_buffer) && !buffer_active);
    buffer_active = 1;
    return sector_buffer;
}

void slab_page_free(void *ptr, size_t size)
{
    assert(ptr == sector_buffer && size == sizeof(sector_buffer) && buffer_active);
    buffer_active = 0;
}

int blkdev_read(blkdev_t *dev, uint64_t lba, uint64_t count, void *buffer)
{
    assert(dev == &disk && lba == 2048 && count == 8 && buffer == sector_buffer);
    memset(sector_buffer, 0, sizeof(sector_buffer));
    memcpy(sector_buffer + EXT4_SUPERBLOCK_OFFSET, &disk_super, sizeof(disk_super));
    return 0;
}

static void test_metadata_checksum_seed_and_bitmap(void)
{
    const uint8_t bytes[] = "123456789";
    ext4_group_desc_t group = {0};
    ext4_fs_t fs = {0};

    fs.sb.s_feature_ro_compat = EXT4_FEATURE_RO_COMPAT_METADATA_CSUM;
    fs.sb.s_feature_incompat = EXT4_FEATURE_INCOMPAT_CSUM_SEED;
    fs.sb.s_checksum_seed = UINT32_MAX;
    fs.sb.s_inodes_per_group = 72;
    fs.sb.s_clusters_per_group = 72;
    fs.desc_size = sizeof(group);
    ext4_csum_init(&fs);
    assert(fs.metadata_csum && !fs.gdt_csum && fs.csum_seed == UINT32_MAX);
    ext4_bitmap_csum(&fs, &group, bytes, 1);
    ext4_bitmap_csum(&fs, &group, bytes, 0);
    assert(group.bg_inode_bitmap_csum_lo == 0x6d7c && group.bg_inode_bitmap_csum_hi == 0x1cf9);
    assert(group.bg_block_bitmap_csum_lo == 0x6d7c && group.bg_block_bitmap_csum_hi == 0x1cf9);
}

static void test_directory_checksum_tail(void)
{
    uint8_t block[1024] = {0};
    ext4_fs_t fs = {.block_size = sizeof(block), .metadata_csum = 1, .csum_seed = UINT32_MAX};
    ext4_inode_t inode = {0};
    uint32_t first;
    uint32_t second;

    assert(ext4_dir_tail_size(&fs, block) == 0);
    ext4_dir_set_tail(&fs, block);
    assert(ext4_dir_tail_size(&fs, block) == EXT4_DIR_TAIL_SIZE);
    ext4_dir_csum(&fs, 42, &inode, block);
    memcpy(&first, block + sizeof(block) - sizeof(first), sizeof(first));
    block[0] = 1;
    ext4_dir_csum(&fs, 42, &inode, block);
    memcpy(&second, block + sizeof(block) - sizeof(second), sizeof(second));
    assert(first != second);
    fs.metadata_csum = 0;
    assert(ext4_dir_tail_size(&fs, block) == 0);
}

static void test_superblock_geometry_and_readonly_features(void)
{
    ext4_fs_t fs = {.port_index = 1, .partition_start_lba = 2048};

    disk_super = (ext4_superblock_t){
        .s_magic = EXT4_SUPER_MAGIC, .s_log_block_size = 2,
        .s_blocks_count_lo = 8192, .s_blocks_per_group = 4096,
        .s_inodes_count = 1024, .s_inodes_per_group = 512, .s_inode_size = 256,
        .s_feature_incompat = EXT4_FEATURE_INCOMPAT_EXTENTS
    };
    assert(ext4_validate_superblock(&disk_super) == 0);
    assert(ext4_read_superblock(&fs) == 0);
    assert(fs.block_size == 4096 && fs.sectors_per_block == 8 && fs.inodes_per_block == 16);
    assert(fs.groups_count == 2 && fs.desc_size == 32 && fs.use_extents && !fs.read_only);
    disk_super.s_feature_ro_compat = EXT4_FEATURE_RO_COMPAT_METADATA_CSUM;
    disk_super.s_checksum_type = 0;
    assert(ext4_read_superblock(&fs) == 0 && fs.metadata_csum && fs.read_only);
    assert(disk_refs == 0 && !buffer_active);
}

static void test_superblock_validation(void)
{
    ext4_superblock_t sb = {
        .s_magic = EXT4_SUPER_MAGIC, .s_blocks_per_group = 8192, .s_inodes_per_group = 512
    };

    assert(ext4_validate_superblock(&sb) == 0);
    sb.s_inode_size = 192;
    assert(ext4_validate_superblock(&sb) == -1);
    sb.s_inode_size = 2048;
    assert(ext4_validate_superblock(&sb) == -1);
    sb.s_inode_size = 256;
    sb.s_inodes_per_group = 0;
    assert(ext4_validate_superblock(&sb) == -1);
    sb.s_inodes_per_group = 512;
    sb.s_log_block_size = 7;
    assert(ext4_validate_superblock(&sb) == -1);
    sb.s_log_block_size = 0;
    sb.s_magic = 0;
    assert(ext4_validate_superblock(&sb) == -1);
}

int main(void)
{
    RUN(test_metadata_checksum_seed_and_bitmap);
    RUN(test_directory_checksum_tail);
    RUN(test_superblock_geometry_and_readonly_features);
    RUN(test_superblock_validation);
    return 0;
}
