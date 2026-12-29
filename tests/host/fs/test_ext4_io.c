#include <errno.h>
#include <string.h>

#include <lebirun/blkdev.h>
#include <lebirun/fs/ext4/ext4.h>
#include <lebirun/mem_map.h>
#include <lebirun/timekeeping.h>
#include <lebirun/vfs.h>

#include "host.h"

int ext4_create_file(ext4_fs_t *fs, uint32_t parent_ino, const char *name, uint16_t mode);
int ext4_link_file(ext4_fs_t *fs, uint32_t ino, uint32_t parent_ino, const char *name);
int ext4_unlink_file(ext4_fs_t *fs, uint32_t parent_ino, const char *name);
int ext4_rename_file(ext4_fs_t *fs, uint32_t old_parent_ino, const char *old_name,
                    uint32_t new_parent_ino, const char *new_name, unsigned int flags);
void ext4_mark_block_dirty(ext4_fs_t *fs, uint64_t block);

enum {
    BLOCK_BYTES = 4096,
    DISK_BLOCKS = 64,
    DESCRIPTOR_BLOCK = 1,
    BLOCK_BITMAP = 2,
    INODE_BITMAP = 3,
    INODE_TABLE = 4,
    ROOT_BLOCK = 5,
    FIRST_FREE_BLOCK = 6,
    INODES = 16,
    INODE_BYTES = 256,
    RESERVED_INODES = 10
};

static uint8_t disk_bytes[DISK_BLOCKS * BLOCK_BYTES];
static blkdev_t disk;
static unsigned reads;
static unsigned vector_writes;
static int read_error;
static int write_error;
static unsigned flushes_until_error;

blkdev_t *blkdev_get(uint64_t index)
{
    assert(index == 0);
    disk.refs++;
    return &disk;
}

void blkdev_put(blkdev_t *dev)
{
    if (!dev) return;
    assert(dev == &disk && dev->refs > 0);
    dev->refs--;
}

int blkdev_read(blkdev_t *dev, uint64_t lba, uint64_t count, void *buffer)
{
    assert(dev == &disk && lba <= dev->sectors && count <= dev->sectors - lba);
    reads++;
    if (read_error) return -1;
    memcpy(buffer, disk_bytes + lba * BLKDEV_SECTOR_SIZE, count * BLKDEV_SECTOR_SIZE);
    return 0;
}

int blkdev_write(blkdev_t *dev, uint64_t lba, uint64_t count, const void *buffer)
{
    assert(dev == &disk && lba <= dev->sectors && count <= dev->sectors - lba);
    if (write_error) return -1;
    memcpy(disk_bytes + lba * BLKDEV_SECTOR_SIZE, buffer, count * BLKDEV_SECTOR_SIZE);
    return 0;
}

int blkdev_writev(blkdev_t *dev, uint64_t lba, uint64_t sectors,
                  const void *const *buffers, uint32_t count, uint64_t bytes)
{
    uint64_t stride = bytes / BLKDEV_SECTOR_SIZE;
    uint32_t i;

    assert(stride * count == sectors && bytes == BLOCK_BYTES && count > 1);
    vector_writes++;
    for (i = 0; i < count; i++)
        if (blkdev_write(dev, lba + i * stride, stride, buffers[i])) return -1;
    return 0;
}

int blkdev_flush(blkdev_t *dev)
{
    assert(dev == &disk);
    if (flushes_until_error && --flushes_until_error == 0) return -1;
    return 0;
}

void *slab_page_alloc(size_t size)
{
    return kmalloc(size);
}

void slab_page_free(void *ptr, size_t size)
{
    assert(size == BLOCK_BYTES);
    kfree(ptr);
}

void mutex_lock(mutex_t *mutex)
{
    assert(mutex->depth == 0);
    mutex->depth = 1;
}

void mutex_unlock(mutex_t *mutex)
{
    assert(mutex->depth == 1);
    mutex->depth = 0;
}

void schedule(void)
{
    assert(0);
}

int vfs_lookup_hazard_contains(vfs_node_t *node)
{
    assert(node != NULL);
    return 0;
}

uint64_t timekeeping_realtime_ns(void)
{
    return 1700000000000000000ULL;
}

static void setup(ext4_fs_t *fs)
{
    ext4_superblock_t super = {
        .s_magic = EXT4_SUPER_MAGIC, .s_log_block_size = 2,
        .s_blocks_count_lo = DISK_BLOCKS, .s_blocks_per_group = DISK_BLOCKS,
        .s_free_blocks_count_lo = DISK_BLOCKS - FIRST_FREE_BLOCK,
        .s_inodes_count = INODES, .s_inodes_per_group = INODES,
        .s_free_inodes_count = INODES - RESERVED_INODES, .s_inode_size = INODE_BYTES,
        .s_first_ino = RESERVED_INODES + 1,
        .s_feature_incompat = EXT4_FEATURE_INCOMPAT_FILETYPE | EXT4_FEATURE_INCOMPAT_EXTENTS
    };
    ext4_group_desc_t group = {
        .bg_block_bitmap_lo = BLOCK_BITMAP, .bg_inode_bitmap_lo = INODE_BITMAP,
        .bg_inode_table_lo = INODE_TABLE,
        .bg_free_blocks_count_lo = DISK_BLOCKS - FIRST_FREE_BLOCK,
        .bg_free_inodes_count_lo = INODES - RESERVED_INODES, .bg_used_dirs_count_lo = 1
    };
    ext4_inode_t root = {
        .i_mode = EXT4_S_IFDIR | 0755, .i_size_lo = BLOCK_BYTES,
        .i_links_count = 2, .i_blocks_lo = BLOCK_BYTES / BLKDEV_SECTOR_SIZE,
        .i_block = {ROOT_BLOCK}
    };
    ext4_dir_entry_t dot = {
        .inode = EXT4_ROOT_INO, .rec_len = 12, .name_len = 1, .file_type = EXT4_FT_DIR, .name = "."
    };
    ext4_dir_entry_t parent = {
        .inode = EXT4_ROOT_INO, .rec_len = BLOCK_BYTES - 12,
        .name_len = 2, .file_type = EXT4_FT_DIR, .name = ".."
    };

    memset(fs, 0, sizeof(*fs));
    memset(disk_bytes, 0, sizeof(disk_bytes));
    disk.sectors = sizeof(disk_bytes) / BLKDEV_SECTOR_SIZE;
    reads = vector_writes = 0;
    read_error = write_error = 0;
    flushes_until_error = 0;
    memcpy(disk_bytes + EXT4_SUPERBLOCK_OFFSET, &super, sizeof(super));
    memcpy(disk_bytes + DESCRIPTOR_BLOCK * BLOCK_BYTES, &group, 32);
    disk_bytes[BLOCK_BITMAP * BLOCK_BYTES] = (1u << FIRST_FREE_BLOCK) - 1;
    disk_bytes[INODE_BITMAP * BLOCK_BYTES] = 0xff;
    disk_bytes[INODE_BITMAP * BLOCK_BYTES + 1] = (1u << (RESERVED_INODES - 8)) - 1;
    memcpy(disk_bytes + INODE_TABLE * BLOCK_BYTES + (EXT4_ROOT_INO - 1) * INODE_BYTES,
           &root, sizeof(root));
    memcpy(disk_bytes + ROOT_BLOCK * BLOCK_BYTES, &dot, 12);
    memcpy(disk_bytes + ROOT_BLOCK * BLOCK_BYTES + 12, &parent, 12);
    assert(ext4_read_superblock(fs) == 0 && !fs->read_only);
    mutex_lock(&fs->lock);
}

static void teardown(ext4_fs_t *fs)
{
    assert(disk.refs == 0 && fs->io_inflight == NULL);
    ext4_drop_inode_cache(fs);
    ext4_drop_block_cache(fs);
    mutex_unlock(&fs->lock);
}

static void test_block_cache_retries_failed_reads_and_keeps_pins(void)
{
    ext4_fs_t fs;
    uint8_t *first;
    uint8_t *second;
    unsigned before;

    setup(&fs);
    before = reads;
    read_error = 1;
    assert(ext4_get_block(&fs, FIRST_FREE_BLOCK) == NULL);
    read_error = 0;
    first = ext4_get_block(&fs, FIRST_FREE_BLOCK);
    assert(first && ext4_get_block(&fs, FIRST_FREE_BLOCK) == first && reads == before + 2);
    second = ext4_get_block(&fs, FIRST_FREE_BLOCK + 1);
    assert(second && second != first);
    ext4_release_block(&fs, FIRST_FREE_BLOCK);
    ext4_release_block(&fs, FIRST_FREE_BLOCK + 1);
    assert(fs.reclaimable_blocks == 1);
    assert(ext4_reclaim_clean_blocks(&fs, 0) == 1);
    assert(fs.reclaimable_blocks == 0);
    ext4_release_block(&fs, FIRST_FREE_BLOCK);
    assert(fs.reclaimable_blocks == 1);
    assert(ext4_get_block(&fs, FIRST_FREE_BLOCK) == first);
    assert(fs.reclaimable_blocks == 0);
    ext4_release_block(&fs, FIRST_FREE_BLOCK);
    assert(ext4_reclaim_clean_blocks(&fs, 0) == 1);
    assert(fs.reclaimable_blocks == 0);
    ext4_compact_block_cache(&fs);
    teardown(&fs);
}

static void test_block_cache_retries_dirty_vector_writeback(void)
{
    ext4_fs_t fs;
    uint8_t *first;
    uint8_t *second;

    setup(&fs);
    second = ext4_get_block(&fs, FIRST_FREE_BLOCK + 1);
    first = ext4_get_block(&fs, FIRST_FREE_BLOCK);
    assert(first && second);
    first[0] = 'a';
    second[0] = 'b';
    ext4_mark_block_dirty(&fs, FIRST_FREE_BLOCK);
    ext4_mark_block_dirty(&fs, FIRST_FREE_BLOCK + 1);
    ext4_release_block(&fs, FIRST_FREE_BLOCK);
    ext4_release_block(&fs, FIRST_FREE_BLOCK + 1);
    assert(fs.reclaimable_blocks == 0);
    write_error = 1;
    assert(ext4_sync_blocks(&fs) == -1 && vector_writes == 1);
    assert(fs.reclaimable_blocks == 0);
    assert(ext4_reclaim_clean_blocks(&fs, 0) == 0);
    write_error = 0;
    assert(ext4_sync_blocks(&fs) == 0 && vector_writes == 2);
    assert(fs.reclaimable_blocks == 2);
    assert(disk_bytes[FIRST_FREE_BLOCK * BLOCK_BYTES] == 'a');
    assert(disk_bytes[(FIRST_FREE_BLOCK + 1) * BLOCK_BYTES] == 'b');
    assert(ext4_reclaim_clean_blocks(&fs, 0) == 2);
    teardown(&fs);
}

static void test_block_allocation_and_release_persist(void)
{
    ext4_fs_t fs;
    uint64_t first;
    unsigned free_blocks = DISK_BLOCKS - FIRST_FREE_BLOCK;

    setup(&fs);
    assert(ext4_alloc_block_run(&fs, 0, 3, &first) == 3 && first == FIRST_FREE_BLOCK);
    assert(fs.sb.s_free_blocks_count_lo == free_blocks - 3);
    assert(ext4_sync(&fs) == 0);
    assert(disk_bytes[BLOCK_BITMAP * BLOCK_BYTES] == 0xff);
    assert(disk_bytes[BLOCK_BITMAP * BLOCK_BYTES + 1] == 1);
    assert(ext4_free_blocks(&fs, first, 3) == 0);
    assert(ext4_sync(&fs) == 0 && fs.sb.s_free_blocks_count_lo == free_blocks);
    assert(disk_bytes[BLOCK_BITMAP * BLOCK_BYTES] == (1u << FIRST_FREE_BLOCK) - 1);
    assert(disk_bytes[BLOCK_BITMAP * BLOCK_BYTES + 1] == 0);
    teardown(&fs);
}

static void test_sparse_file_write_and_truncate_persist(void)
{
    ext4_fs_t fs;
    const uint64_t end = 2 * BLOCK_BYTES + 5;
    uint8_t output[12];
    int ino;

    setup(&fs);
    ino = ext4_create_file(&fs, EXT4_ROOT_INO, "sparse", EXT4_S_IFREG | 0644);
    assert(ino > 0);
    assert(ext4_file_write(&fs, ino, end, 3, (const uint8_t *)"end") == 3);
    assert(ext4_sync(&fs) == 0);
    assert(ext4_file_read(&fs, ino, end - 7, sizeof(output), output) == 10);
    assert(memcmp(output, "\0\0\0\0\0\0\0end", 10) == 0);
    assert(ext4_file_truncate(&fs, ino, end + 1) == 0);
    assert(ext4_file_truncate(&fs, ino, end + 3) == 0);
    assert(ext4_file_read(&fs, ino, end, 3, output) == 3);
    assert(memcmp(output, "e\0\0", 3) == 0);
    teardown(&fs);
}

static void test_failed_file_write_releases_new_blocks(void)
{
    ext4_fs_t fs;
    uint8_t input[2 * BLOCK_BYTES] = {0};
    uint32_t free_blocks;
    int ino;

    setup(&fs);
    ino = ext4_create_file(&fs, EXT4_ROOT_INO, "failed-write", EXT4_S_IFREG | 0644);
    assert(ino > 0);
    free_blocks = fs.sb.s_free_blocks_count_lo;
    write_error = 1;
    assert(ext4_file_write(&fs, ino, 0, sizeof(input), input) == 0);
    write_error = 0;
    assert(fs.sb.s_free_blocks_count_lo == free_blocks);
    assert(ext4_file_read(&fs, ino, 0, sizeof(input), input) == 0);
    teardown(&fs);
}

static void test_committed_indirect_truncate_retries_block_reclaim(void)
{
    ext4_fs_t fs;
    ext4_inode_cache_t *inode;
    const uint64_t indirect = EXT4_NDIR_BLOCKS * BLOCK_BYTES;
    const uint64_t shortened = indirect + 1;
    uint8_t input[2 * BLOCK_BYTES];
    uint8_t output[2];
    uint32_t free_blocks;
    int ino;

    setup(&fs);
    fs.use_extents = false;
    ino = ext4_create_file(&fs, EXT4_ROOT_INO, "indirect", EXT4_S_IFREG | 0644);
    assert(ino > 0);
    memset(input, 'x', sizeof(input));
    assert(ext4_file_write(&fs, ino, indirect, sizeof(input), input) == sizeof(input));
    assert(ext4_sync(&fs) == 0);
    free_blocks = fs.sb.s_free_blocks_count_lo;

    flushes_until_error = 1;
    assert(ext4_file_truncate(&fs, ino, shortened) != 0);
    inode = ext4_get_inode(&fs, ino);
    assert(inode && ext4_inode_get_size(&inode->inode) == indirect + sizeof(input));
    ext4_release_inode(inode);
    assert(!fs.truncate_pending);

    flushes_until_error = 3;
    assert(ext4_file_truncate(&fs, ino, shortened) == 0);
    assert(fs.truncate_pending && fs.truncate_reclaim && flushes_until_error == 0);
    assert(fs.sb.s_free_blocks_count_lo == free_blocks);
    flushes_until_error = 1;
    assert(ext4_file_write(&fs, ino, shortened, 1, input) == (uint64_t)-EIO);
    assert(fs.truncate_pending && fs.truncate_reclaim && flushes_until_error == 0);
    assert(ext4_file_read(&fs, ino, indirect, sizeof(output), output) == 1 && output[0] == 'x');
    assert(ext4_sync(&fs) == 0);
    assert(!fs.truncate_pending && !fs.truncate_reclaim);
    assert(fs.sb.s_free_blocks_count_lo == free_blocks + 1);
    assert(ext4_file_truncate(&fs, ino, shortened + 1) == 0);
    assert(ext4_file_read(&fs, ino, indirect, sizeof(output), output) == 2);
    assert(output[0] == 'x' && output[1] == 0);
    teardown(&fs);
}

static void test_contiguous_file_write_and_read(void)
{
    ext4_fs_t fs;
    uint8_t input[3 * BLOCK_BYTES];
    uint8_t output[sizeof(input)];
    size_t i;
    int ino;

    setup(&fs);
    ino = ext4_create_file(&fs, EXT4_ROOT_INO, "blocks", EXT4_S_IFREG | 0644);
    assert(ino > 0);
    for (i = 0; i < sizeof(input); i++) input[i] = (uint8_t)(i / BLOCK_BYTES + i);
    assert(ext4_file_write(&fs, ino, 0, sizeof(input), input) == sizeof(input));
    assert(ext4_sync(&fs) == 0);
    assert(ext4_file_read(&fs, ino, 0, sizeof(output), output) == sizeof(output));
    assert(memcmp(input, output, sizeof(input)) == 0);
    teardown(&fs);
}

static void test_directory_links_rename_and_last_unlink(void)
{
    ext4_fs_t fs;
    uint32_t found;
    ext4_dir_entry_t entry;
    uint8_t value;
    int ino;

    setup(&fs);
    assert(ext4_dir_is_empty(&fs, EXT4_ROOT_INO));
    ino = ext4_create_file(&fs, EXT4_ROOT_INO, "first", EXT4_S_IFREG | 0644);
    assert(ino > 0);
    assert(ext4_file_write(&fs, ino, 0, 1, (const uint8_t *)"x") == 1);
    assert(ext4_link_file(&fs, ino, EXT4_ROOT_INO, "alias") == 0);
    assert(ext4_rename_file(&fs, EXT4_ROOT_INO, "first", EXT4_ROOT_INO, "alias",
                            VFS_RENAME_NOREPLACE) == -17);
    assert(ext4_rename_file(&fs, EXT4_ROOT_INO, "first", EXT4_ROOT_INO, "moved", 0) == 0);
    assert(ext4_dir_lookup(&fs, EXT4_ROOT_INO, "first", &found) == -ENOENT);
    assert(ext4_dir_lookup(&fs, EXT4_ROOT_INO, "moved", &found) == 0 && found == (uint32_t)ino);
    assert(ext4_unlink_file(&fs, EXT4_ROOT_INO, "moved") == 0);
    assert(ext4_dir_get_entry(&fs, EXT4_ROOT_INO, 2, &entry) == 0);
    assert(entry.inode == (uint32_t)ino && strcmp(entry.name, "alias") == 0);
    assert(ext4_file_read(&fs, ino, 0, 1, &value) == 1 && value == 'x');
    assert(ext4_unlink_file(&fs, EXT4_ROOT_INO, "alias") == 0);
    assert(ext4_dir_is_empty(&fs, EXT4_ROOT_INO));
    assert(fs.sb.s_last_orphan == 0 && fs.sb.s_free_inodes_count == INODES - RESERVED_INODES);
    assert(fs.sb.s_free_blocks_count_lo == DISK_BLOCKS - FIRST_FREE_BLOCK);
    teardown(&fs);
}

static void test_directory_grows_past_first_block(void)
{
    enum { LINKS = 24 };
    ext4_fs_t fs;
    char name[221];
    uint32_t found;
    ext4_dir_entry_t entry;
    int ino;
    unsigned i;

    setup(&fs);
    ino = ext4_create_file(&fs, EXT4_ROOT_INO, "source", EXT4_S_IFREG | 0644);
    assert(ino > 0);
    memset(name, 'a', sizeof(name) - 1);
    name[sizeof(name) - 1] = 0;
    for (i = 0; i < LINKS; i++) {
        name[0] = (char)('a' + i);
        assert(ext4_link_file(&fs, ino, EXT4_ROOT_INO, name) == 0);
    }
    assert(ext4_sync(&fs) == 0);
    assert(ext4_dir_lookup(&fs, EXT4_ROOT_INO, name, &found) == 0 && found == (uint32_t)ino);
    assert(ext4_dir_get_entry(&fs, EXT4_ROOT_INO, LINKS + 2, &entry) == 0);
    assert(strcmp(entry.name, name) == 0);
    teardown(&fs);
}

static void test_inline_symlink_partial_read(void)
{
    ext4_fs_t fs;
    uint8_t output[6];
    int ino;

    setup(&fs);
    ino = ext4_create_file(&fs, EXT4_ROOT_INO, "short-link", EXT4_S_IFLNK | 0777);
    assert(ino > 0);
    assert(ext4_file_write(&fs, ino, 0, 8, (const uint8_t *)"dir/leaf") == 8);
    assert(ext4_sync(&fs) == 0);
    assert(ext4_file_read(&fs, ino, 4, sizeof(output), output) == 4);
    assert(memcmp(output, "leaf", 4) == 0);
    assert(fs.sb.s_free_blocks_count_lo == DISK_BLOCKS - FIRST_FREE_BLOCK);
    teardown(&fs);
}

static void check_journal_replay(int committed)
{
    enum {
        JOURNAL_INO = 8, JOURNAL_BLOCK = 20, HOME_BLOCK = 30,
        JOURNAL_BLOCKS = 4, FIRST_SEQUENCE = 17
    };
    const uint8_t superblock[] = {
        0xc0, 0x3b, 0x39, 0x98, 0, 0, 0, 4,
        0, 0, 0, 0, 0, 0, BLOCK_BYTES >> 8, 0,
        0, 0, 0, JOURNAL_BLOCKS, 0, 0, 0, 1,
        0, 0, 0, FIRST_SEQUENCE, 0, 0, 0, 1
    };
    const uint8_t descriptor[] = {
        0xc0, 0x3b, 0x39, 0x98, 0, 0, 0, 1, 0, 0, 0, FIRST_SEQUENCE,
        0, 0, 0, HOME_BLOCK, 0, 0, 0, 10
    };
    const uint8_t commit[] = {
        0xc0, 0x3b, 0x39, 0x98, 0, 0, 0, 2, 0, 0, 0, FIRST_SEQUENCE
    };
    const ext4_inode_t journal = {
        .i_mode = EXT4_S_IFREG | 0600, .i_size_lo = JOURNAL_BLOCKS * BLOCK_BYTES,
        .i_links_count = 1, .i_blocks_lo = JOURNAL_BLOCKS * BLOCK_BYTES / BLKDEV_SECTOR_SIZE,
        .i_block = {JOURNAL_BLOCK, JOURNAL_BLOCK + 1, JOURNAL_BLOCK + 2, JOURNAL_BLOCK + 3}
    };
    uint8_t *journal_super = disk_bytes + JOURNAL_BLOCK * BLOCK_BYTES;
    uint8_t *home = disk_bytes + HOME_BLOCK * BLOCK_BYTES;
    ext4_fs_t fs;
    size_t i;

    setup(&fs);
    fs.sb.s_journal_inum = JOURNAL_INO;
    fs.sb.s_feature_incompat |= EXT4_FEATURE_INCOMPAT_RECOVER;
    memcpy(disk_bytes + INODE_TABLE * BLOCK_BYTES + (JOURNAL_INO - 1) * INODE_BYTES,
           &journal, sizeof(journal));
    memcpy(journal_super, superblock, sizeof(superblock));
    memcpy(journal_super + BLOCK_BYTES, descriptor, sizeof(descriptor));
    memset(journal_super + 2 * BLOCK_BYTES, 0x5a, BLOCK_BYTES);
    if (committed) memcpy(journal_super + 3 * BLOCK_BYTES, commit, sizeof(commit));
    memset(home, 0x19, BLOCK_BYTES);

    assert(ext4_journal_replay(&fs) == 0);
    assert(!(fs.sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) && fs.super_dirty);
    assert(ext4_sync_blocks(&fs) == 0);
    for (i = 0; i < BLOCK_BYTES; i++) assert(home[i] == (committed ? 0x5a : 0x19));
    assert(journal_super[31] == 0 && journal_super[27] == FIRST_SEQUENCE + committed);
    teardown(&fs);
}

static void test_journal_replays_committed_transaction(void)
{
    check_journal_replay(1);
}

static void test_journal_ignores_uncommitted_transaction(void)
{
    check_journal_replay(0);
}

int main(void)
{
    RUN(test_block_cache_retries_failed_reads_and_keeps_pins);
    RUN(test_block_cache_retries_dirty_vector_writeback);
    RUN(test_block_allocation_and_release_persist);
    RUN(test_sparse_file_write_and_truncate_persist);
    RUN(test_contiguous_file_write_and_read);
    RUN(test_failed_file_write_releases_new_blocks);
    RUN(test_committed_indirect_truncate_retries_block_reclaim);
    RUN(test_directory_links_rename_and_last_unlink);
    RUN(test_directory_grows_past_first_block);
    RUN(test_inline_symlink_partial_read);
    RUN(test_journal_replays_committed_transaction);
    RUN(test_journal_ignores_uncommitted_transaction);
    return 0;
}
