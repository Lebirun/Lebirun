#include <lebirun/fs/ext4/ext4.h>
#include <lebirun/blkdev.h>
#include <lebirun/mem_map.h>
#include <lebirun/tty.h>
#include <string.h>

int ext4_read_superblock(ext4_fs_t *fs) {
    blkdev_t *dev BLKDEV_REF = NULL;
    uint8_t *buffer;

    dev = blkdev_get(fs->port_index);
    if (!dev) {
        return -1;
    }

    buffer = (uint8_t *)slab_page_alloc(PAGE_SIZE);
    if (!buffer) {
        return -1;
    }

    if (blkdev_read(dev, fs->partition_start_lba, 8, buffer) != 0) {
        slab_page_free(buffer, PAGE_SIZE);
        return -1;
    }

    memcpy(&fs->sb, buffer + EXT4_SUPERBLOCK_OFFSET, sizeof(ext4_superblock_t));
    slab_page_free(buffer, PAGE_SIZE);

    if (fs->sb.s_magic != EXT4_SUPER_MAGIC) {
        return -1;
    }

    if (fs->sb.s_log_block_size > 6) {
        return -1;
    }
    if (fs->sb.s_blocks_per_group == 0 ||
        fs->sb.s_inodes_per_group == 0) {
        return -1;
    }

    fs->block_size = 1024 << fs->sb.s_log_block_size;
    fs->inode_size = fs->sb.s_inode_size;
    if (fs->inode_size == 0) {
        fs->inode_size = EXT4_GOOD_OLD_INODE_SIZE;
    }
    fs->inodes_per_block = fs->block_size / fs->inode_size;
    fs->sectors_per_block = fs->block_size / 512;
    fs->first_data_block = fs->sb.s_first_data_block;

    fs->total_blocks = fs->sb.s_blocks_count_lo;
    if (fs->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
        fs->total_blocks |= ((uint64_t)fs->sb.s_blocks_count_hi << 32);
        fs->is_64bit = true;
    } else {
        fs->is_64bit = false;
    }

    fs->total_inodes = fs->sb.s_inodes_count;
    if (fs->total_blocks < fs->sb.s_first_data_block) return -1;
    fs->groups_count = (fs->total_blocks - fs->sb.s_first_data_block +
                        fs->sb.s_blocks_per_group - 1) /
                       fs->sb.s_blocks_per_group;

    if (fs->is_64bit && fs->sb.s_desc_size > 0) {
        fs->desc_size = fs->sb.s_desc_size;
    } else {
        fs->desc_size = 32;
    }
    if (fs->desc_size < 32 || fs->desc_size > fs->block_size ||
        (fs->desc_size & (fs->desc_size - 1)))
        return -1;
    fs->use_extents = (fs->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_EXTENTS) != 0;
    ext4_csum_init(fs);
    fs->read_only = (fs->sb.s_feature_incompat & ~EXT4_RW_INCOMPAT) ||
                    (fs->sb.s_feature_ro_compat & ~EXT4_RW_RO_COMPAT) ||
                    (fs->metadata_csum && fs->sb.s_checksum_type != 1);

    return 0;
}

int ext4_write_superblock(ext4_fs_t *fs) {
    blkdev_t *dev BLKDEV_REF = NULL;
    uint8_t *buffer;

    dev = blkdev_get(fs->port_index);
    if (!dev) {
        return -1;
    }

    buffer = (uint8_t *)slab_page_alloc(PAGE_SIZE);
    if (!buffer) {
        return -1;
    }

    memset(buffer, 0, 4096);
    if (blkdev_read(dev, fs->partition_start_lba, 8, buffer) != 0) {
        slab_page_free(buffer, PAGE_SIZE);
        return -1;
    }

    ext4_super_csum(fs);
    memcpy(buffer + EXT4_SUPERBLOCK_OFFSET, &fs->sb, sizeof(ext4_superblock_t));

    if (blkdev_write(dev, fs->partition_start_lba, 8, buffer) != 0) {
        slab_page_free(buffer, PAGE_SIZE);
        return -1;
    }

    slab_page_free(buffer, PAGE_SIZE);
    return 0;
}

int ext4_validate_superblock(ext4_superblock_t *sb) {
    uint32_t block_size;
    uint32_t inode_size;

    if (sb->s_magic != EXT4_SUPER_MAGIC) {
        return -1;
    }

    if (sb->s_log_block_size > 6) {
        return -1;
    }

    if (sb->s_blocks_per_group == 0 || sb->s_inodes_per_group == 0) {
        return -1;
    }

    block_size = 1024U << sb->s_log_block_size;
    inode_size = sb->s_inode_size ? sb->s_inode_size :
                                   EXT4_GOOD_OLD_INODE_SIZE;
    if (inode_size < EXT4_GOOD_OLD_INODE_SIZE ||
        inode_size > block_size ||
        (inode_size & (inode_size - 1)) != 0) {
        return -1;
    }

    return 0;
}

void ext4_print_superblock(ext4_superblock_t *sb) {
    (void)sb;
}
