#include <string.h>

#include <lebirun/fs/ext4/ext4.h>

#include "host.h"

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

int main(void)
{
    RUN(test_metadata_checksum_seed_and_bitmap);
    RUN(test_directory_checksum_tail);
    return 0;
}
