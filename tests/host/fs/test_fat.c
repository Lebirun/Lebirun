#include <errno.h>
#include <string.h>

#include <lebirun/vfs.h>

#include "fat.h"
#include "host.h"

enum { SECTORS = 200, PARTITION_START = 4, DISK_INDEX = 9 };

static uint8_t disk[SECTORS][BLKDEV_SECTOR_SIZE];
static blkdev_t device = {.sectors = SECTORS, .block_size = BLKDEV_SECTOR_SIZE};
static vfs_node_t device_node = {.flags = VFS_BLOCKDEVICE, .inode = DISK_INDEX};
static vfs_fs_type_t *registered;

void fat_vfs_register(void);

int __wrap_vfs_register_fs(vfs_fs_type_t *fs)
{
    assert(!registered && strcmp(fs->name, "fat") == 0);
    registered = fs;
    return 0;
}

vfs_node_t *__wrap_vfs_namei(const char *path)
{
    return strcmp(path, "/dev/test") == 0 ? &device_node : NULL;
}

void __wrap_vfs_release(vfs_node_t *node)
{
    if (node != &device_node && node->ref_count == 0) node->close(node);
}

void __wrap_vfs_close(vfs_node_t *node)
{
    if (node) {
        assert(node->ref_count > 0);
        node->ref_count--;
        __wrap_vfs_release(node);
    }
}

uint64_t devfs_get_partition_start(vfs_node_t *node)
{
    assert(node == &device_node);
    return PARTITION_START;
}

uint64_t ramfs_get_time(void)
{
    return 1700000000;
}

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
    assert(fat_dir_create(&fs, 0, 1, name, entry.raw, NULL) == 0);
    assert(fat_dir_create(&fs, 0, 1, other, entry.raw, NULL) == 0);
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

static void test_fat_vfs_write_truncate_and_remount(void)
{
    const char *name = "Cross-cluster file.txt";
    uint8_t data[2 * BLKDEV_SECTOR_SIZE + 17];
    uint8_t output[sizeof(data)];
    vfs_node_t *root;
    vfs_node_t *file;
    dirent_t entry = {0};
    uint64_t cookie = 0;
    size_t i;

    reset_fat12();
    assert(!registered->mount("/dev/missing", "/disk"));
    root = registered->mount("/dev/test", "/disk");
    assert(root && VFS_GET_TYPE(root->flags) == VFS_DIRECTORY);
    assert(root->ops->create(root, name, 0644) == 0);
    file = root->finddir(root, name);
    assert(file && file->length == 0);
    for (i = 0; i < sizeof(data); i++) data[i] = (uint8_t)(i % 251);
    assert(file->write(file, 0, sizeof(data), data) == sizeof(data));
    assert(file->read(file, 3, sizeof(output), output) == sizeof(data) - 3);
    assert(memcmp(output, data + 3, sizeof(data) - 3) == 0);
    assert(file->ops->truncate(file, BLKDEV_SECTOR_SIZE - 3) == 0);
    assert(file->ops->truncate(file, sizeof(data)) == 0);
    file->close(file);
    assert(registered->unmount(root) == 0);

    root = registered->mount("/dev/test", "/disk");
    assert(root && root->ops->readdir_next(root, &cookie, &entry) == 0);
    assert(entry.type == VFS_FILE && strcmp(vfs_dirent_name(&entry), name) == 0);
    assert(root->ops->readdir_next(root, &cookie, &entry) == VFS_READDIR_END);
    vfs_dirent_release_name(&entry);
    file = root->finddir(root, name);
    assert(file && file->length == sizeof(data));
    assert(file->read(file, 0, sizeof(output), output) == sizeof(output));
    assert(memcmp(output, data, BLKDEV_SECTOR_SIZE - 3) == 0);
    for (i = BLKDEV_SECTOR_SIZE - 3; i < sizeof(output); i++) assert(output[i] == 0);
    assert(file->read(file, sizeof(output), 1, output) == 0);
    file->close(file);
    assert(registered->unmount(root) == 0);
}

static void test_fat_vfs_rename_into_directory(void)
{
    vfs_node_t *root;
    vfs_node_t *dir;
    vfs_node_t *file;
    vfs_node_t *replaced;
    uint8_t prior = 0x31;
    uint8_t value = 0x5a;
    uint8_t output;

    reset_fat12();
    root = registered->mount("/dev/test", "/disk");
    assert(root && root->ops->mkdir(root, "docs", 0755) == 0);
    dir = root->finddir(root, "docs");
    assert(dir && dir->parent == root);
    assert(root->ops->create(root, "one.txt", 0644) == 0);
    file = root->finddir(root, "one.txt");
    assert(file && file->write(file, 0, 1, &value) == 1);
    file->close(file);
    assert(dir->ops->create(dir, "two.txt", 0644) == 0);
    replaced = dir->finddir(dir, "two.txt");
    assert(replaced && replaced->write(replaced, 0, 1, &prior) == 1);
    assert(root->ops->rename(root, "one.txt", dir, "two.txt", VFS_RENAME_NOREPLACE) == -EEXIST);
    assert(root->ops->rename(root, "one.txt", dir, "two.txt", 0) == 0);
    assert(!root->finddir(root, "one.txt"));
    assert(replaced->read(replaced, 0, 1, &output) == 1 && output == prior);
    replaced->close(replaced);
    file = dir->finddir(dir, "two.txt");
    assert(file && file->read(file, 0, 1, &output) == 1 && output == value);
    assert(root->ops->unlink(root, "docs") == -ENOTEMPTY);
    assert(dir->ops->unlink(dir, "two.txt") == 0);
    assert(!dir->finddir(dir, "two.txt"));
    assert(file->read(file, 0, 1, &output) == 1 && output == value);
    assert(file->write(file, 10, 0, &value) == 0 && file->length == 1);
    file->close(file);
    dir->close(dir);
    assert(root->ops->unlink(root, "docs") == 0);
    assert(registered->unmount(root) == 0);
}

int main(void)
{
    RUN(test_fat12_cluster_chain_and_mirrors);
    RUN(test_fat_long_names_and_alias_collisions);
    RUN(test_fat_mount_geometry_validation);
    fat_vfs_register();
    assert(registered);
    RUN(test_fat_vfs_write_truncate_and_remount);
    RUN(test_fat_vfs_rename_into_directory);
    return 0;
}
