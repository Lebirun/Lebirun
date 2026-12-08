#include <string.h>

#include "fat.h"
#include "host.h"

enum { SECTORS = 200, PARTITION_START = 4, DISK_INDEX = 9 };

static uint8_t disk[SECTORS][BLKDEV_SECTOR_SIZE];
static blkdev_t device = {.sectors = SECTORS, .block_size = BLKDEV_SECTOR_SIZE};

blkdev_t *blkdev_get(uint64_t index)
{
    return index == DISK_INDEX ? &device : NULL;
}

void blkdev_put(blkdev_t *dev)
{
    assert(!dev || dev == &device);
}

int blkdev_read(blkdev_t *dev, uint64_t lba, uint64_t count, void *buf)
{
    if (dev != &device || lba >= SECTORS || count > SECTORS - lba) return -1;
    memcpy(buf, (const uint8_t *)disk + lba * BLKDEV_SECTOR_SIZE, count * BLKDEV_SECTOR_SIZE);
    return 0;
}

int blkdev_write(blkdev_t *dev, uint64_t lba, uint64_t count, const void *buf)
{
    if (dev != &device || lba >= SECTORS || count > SECTORS - lba) return -1;
    memcpy((uint8_t *)disk + lba * BLKDEV_SECTOR_SIZE, buf, count * BLKDEV_SECTOR_SIZE);
    return 0;
}

void mutex_init(mutex_t *mutex)
{
    memset(mutex, 0, sizeof(*mutex));
}

static void reset_fat12(void)
{
    uint8_t *boot = disk[PARTITION_START];
    uint8_t *fat = disk[PARTITION_START + 1];

    memset(disk, 0, sizeof(disk));
    boot[12] = 2;
    boot[13] = 1;
    boot[14] = 1;
    boot[16] = 2;
    boot[17] = 32;
    boot[19] = SECTORS - PARTITION_START;
    boot[21] = 0xf8;
    boot[22] = 1;
    boot[510] = 0x55;
    boot[511] = 0xaa;
    fat[0] = 0xf8;
    fat[1] = 0xff;
    fat[2] = 0xff;
    memcpy(disk[PARTITION_START + 2], fat, BLKDEV_SECTOR_SIZE);
}

static void test_fat12_cluster_chain_and_mirrors(void)
{
    fat_fs_t fs;
    uint32_t first;
    uint32_t second;
    uint32_t free_before;
    uint8_t zeros[BLKDEV_SECTOR_SIZE] = {0};

    reset_fat12();
    assert(fat_mount_fs(&fs, DISK_INDEX, PARTITION_START) == 0);
    assert(fs.fat_bits == 12 && fs.data_start == 5 && fs.root_sectors == 2);
    free_before = fat_count_free(&fs);
    assert(free_before == SECTORS - PARTITION_START - fs.data_start);
    memset(disk[PARTITION_START + fs.data_start], 0x5a, BLKDEV_SECTOR_SIZE);
    first = fat_alloc_cluster(&fs, 0);
    second = fat_alloc_cluster(&fs, first);
    assert(first == 2 && second == 3 && fat_next_cluster(&fs, first) == second);
    assert(fat_next_cluster(&fs, second) == 0xfff);
    assert(fat_count_free(&fs) == free_before - 2);
    assert(memcmp(disk[PARTITION_START + fs.data_start], zeros, sizeof(zeros)) == 0);
    assert(memcmp(disk[PARTITION_START + 1], disk[PARTITION_START + 2], BLKDEV_SECTOR_SIZE) == 0);
    fat_unmount_fs(&fs);
    assert(fat_mount_fs(&fs, DISK_INDEX, PARTITION_START) == 0);
    assert(fat_next_cluster(&fs, first) == second);
    fat_free_chain(&fs, first);
    assert(fat_count_free(&fs) == free_before && fat_next_cluster(&fs, second) == 0);
    fat_unmount_fs(&fs);
}

static void test_fat_long_names_and_alias_collisions(void)
{
    fat_fs_t fs;
    fat_found_t first;
    fat_found_t second;
    fat_entry_t entry = {0};
    const char name[] = "Lebirun regression notes.txt";
    const char other[] = "Lebirun regression logs.txt";

    reset_fat12();
    assert(fat_mount_fs(&fs, DISK_INDEX, PARTITION_START) == 0);
    entry.raw[11] = FAT_ATTR_ARCHIVE;
    entry.raw[28] = 23;
    assert(fat_dir_create(&fs, 0, 1, name, entry.raw, NULL, NULL) == 0);
    assert(fat_dir_create(&fs, 0, 1, other, entry.raw, NULL, NULL) == 0);
    assert(fat_dir_lookup(&fs, 0, 1, "LEBIRUN regression notes.txt", &first) == 0);
    assert(fat_dir_lookup(&fs, 0, 1, other, &second) == 0);
    assert(first.start < first.idx && second.start < second.idx);
    assert(fat_file_size(&first.e) == 23 && !fat_is_dir(&second.e));
    assert(memcmp(first.e.raw, second.e.raw, FAT_SFN_LEN) != 0);
    assert(fat_dir_remove(&fs, 0, 1, &first) == 0);
    assert(fat_dir_lookup(&fs, 0, 1, name, &first) != 0);
    assert(fat_dir_lookup(&fs, 0, 1, other, &second) == 0);
    fat_unmount_fs(&fs);
}

static void test_fat_mount_geometry_validation(void)
{
    fat_fs_t fs;

    reset_fat12();
    assert(fat_mount_fs(&fs, DISK_INDEX, 0) == -1);
    disk[PARTITION_START][13] = 3;
    assert(fat_mount_fs(&fs, DISK_INDEX, PARTITION_START) == -1);
    reset_fat12();
    disk[PARTITION_START][22] = 0;
    assert(fat_mount_fs(&fs, DISK_INDEX, PARTITION_START) == -1);
}

int main(void)
{
    RUN(test_fat12_cluster_chain_and_mirrors);
    RUN(test_fat_long_names_and_alias_collisions);
    RUN(test_fat_mount_geometry_validation);
    return 0;
}
