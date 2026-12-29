#include <string.h>

#include <lebirun/blkdev.h>
#include <lebirun/fs/exfat.h>
#include <lebirun/mem_map.h>
#include <lebirun/mutex.h>
#include <lebirun/ramfs.h>
#include <lebirun/timekeeping.h>
#include <lebirun/vfs.h>

#include "host.h"

enum { FAT = 24, HEAP = 25, CLUSTERS = 16, SECTORS = HEAP + CLUSTERS };
static uint8_t disk[SECTORS][BLKDEV_SECTOR_SIZE];
static const blkdev_ops_t ops = {0};
static blkdev_t device = {.ops = &ops};
static vfs_node_t device_node = {.flags = VFS_BLOCKDEVICE};
static vfs_fs_type_t *exfat;

void mutex_init(mutex_t *mutex)
{
    memset(mutex, 0, sizeof(*mutex));
}

void mutex_lock(mutex_t *mutex)
{
    assert(mutex != NULL);
}

void mutex_unlock(mutex_t *mutex)
{
    assert(mutex != NULL);
}

int vfs_register_fs(vfs_fs_type_t *fs)
{
    assert(fs && strcmp(fs->name, "exfat") == 0);
    exfat = fs;
    return 0;
}

vfs_node_t *vfs_namei(const char *path)
{
    return strcmp(path, "/dev/test-disk") == 0 ? &device_node : NULL;
}

void vfs_release(vfs_node_t *node)
{
    if (node != &device_node) {
        assert(node->ref_count == 0);
        node->close(node);
    }
}

void vfs_close(vfs_node_t *node)
{
    if (!node) return;
    assert(node->ref_count > 0);
    if (--node->ref_count == 0) vfs_release(node);
}

int vfs_node_set_name(vfs_node_t *node, const char *name)
{
    size_t length = strlen(name);

    if (length < sizeof(node->name)) {
        strcpy(node->name, name);
    } else {
        node->dynamic_name = kmalloc(length + 1);
        assert(node->dynamic_name);
        strcpy(node->dynamic_name, name);
        node->flags |= VFS_NAME_DYNAMIC;
    }
    return 0;
}

int vfs_dirent_set_name(dirent_t *entry, const char *name)
{
    assert(strlen(name) < sizeof(entry->name));
    strcpy(entry->name, name);
    return 0;
}

void vfs_node_release_name(vfs_node_t *node)
{
    if (node->flags & VFS_NAME_DYNAMIC) kfree(node->dynamic_name);
}

uint64_t devfs_get_partition_start(vfs_node_t *node)
{
    assert(node == &device_node);
    return 0;
}

uint64_t ramfs_get_time(void)
{
    return 1735689600;
}

uint64_t timekeeping_realtime_ns(void)
{
    return ramfs_get_time() * 1000000000ULL + 370000000ULL;
}

blkdev_t *blkdev_get(uint64_t index)
{
    assert(index == device_node.inode);
    device.refs++;
    return &device;
}

void blkdev_put(blkdev_t *dev)
{
    if (dev) {
        assert(dev == &device && dev->refs > 0);
        dev->refs--;
    }
}

int blkdev_read(blkdev_t *dev, uint64_t lba, uint64_t count, void *buffer)
{
    assert(dev == &device);
    if (lba >= SECTORS || count > SECTORS - lba) return -1;
    memcpy(buffer, (const uint8_t *)disk + lba * BLKDEV_SECTOR_SIZE, count * BLKDEV_SECTOR_SIZE);
    return 0;
}

int blkdev_write(blkdev_t *dev, uint64_t lba, uint64_t count, const void *buffer)
{
    assert(dev == &device);
    if (lba >= SECTORS || count > SECTORS - lba) return -1;
    memcpy((uint8_t *)disk + lba * BLKDEV_SECTOR_SIZE, buffer, count * BLKDEV_SECTOR_SIZE);
    return 0;
}

int blkdev_flush(blkdev_t *dev)
{
    assert(dev == &device);
    return 0;
}

static void make_exfat(void)
{
    uint8_t *boot = disk[0];
    uint8_t *bitmap_entry = disk[HEAP];

    memset(disk, 0, sizeof(disk));
    memcpy(boot + 3, "EXFAT   ", 8);
    boot[72] = SECTORS;
    boot[80] = FAT;
    boot[84] = 1;
    boot[88] = HEAP;
    boot[92] = CLUSTERS;
    boot[96] = 2;
    boot[105] = 1;
    boot[108] = 9;
    boot[110] = 1;
    boot[510] = 0x55;
    boot[511] = 0xaa;
    memset(disk[FAT], 0xff, 16);
    bitmap_entry[0] = 0x81;
    bitmap_entry[20] = 3;
    bitmap_entry[24] = 2;
    disk[HEAP + 1][0] = 3;
}

static void test_exfat_write_truncate_and_remount(void)
{
    const char name[] = "Long payload name.txt";
    const char renamed[] = "renamed.txt";
    vfs_statfs_t space;
    vfs_node_t *root;
    vfs_node_t *file;
    dirent_t *entry;
    uint8_t input[] = {'t', 'e', 's', 't'};
    uint8_t data[8];
    size_t i;
    uint64_t offset = BLKDEV_SECTOR_SIZE - 2;

    make_exfat();
    root = exfat->mount("/dev/test-disk", "/exfat");
    assert(root && exfat->statfs(root, &space) == 0);
    assert(space.bsize == BLKDEV_SECTOR_SIZE && space.bfree == CLUSTERS - 2);
    assert(root->ops->create(root, name, VFS_CREATE_EXCL) == 0);
    assert(root->ops->create(root, "LONG PAYLOAD NAME.TXT", VFS_CREATE_EXCL) == -17);
    file = root->finddir(root, "long payload name.txt");
    assert(file && file->write(file, offset, sizeof(input), input) == sizeof(input));
    assert(file->length == offset + sizeof(input));
    memset(data, 0x7f, sizeof(data));
    assert(file->read(file, offset - 2, sizeof(data), data) == 6);
    assert(data[0] == 0 && data[1] == 0 && data[6] == 0x7f);
    assert(memcmp(data + 2, input, sizeof(input)) == 0);
    assert(file->ops->truncate(file, BLKDEV_SECTOR_SIZE) == 0);
    assert(file->ops->truncate(file, 2 * BLKDEV_SECTOR_SIZE) == 0);
    assert(root->ops->rename(root, name, root, renamed, 0) == 0);
    assert(file->read(file, offset, 2, data) == 2 && memcmp(data, input, 2) == 0);
    vfs_release(file);
    assert(!root->finddir(root, name));
    assert(disk[0][106] & 2);
    assert(exfat->unmount(root) == 0 && !(disk[0][106] & 2));
    assert(device.refs == 0);

    root = exfat->mount("/dev/test-disk", "/exfat");
    assert(root && exfat->statfs(root, &space) == 0 && space.bfree == CLUSTERS - 4);
    entry = root->readdir(root, 0);
    assert(entry && strcmp(entry->name, renamed) == 0 && !root->readdir(root, 1));
    file = root->finddir(root, renamed);
    assert(file && file->length == 2 * BLKDEV_SECTOR_SIZE);
    assert(file->read(file, offset, sizeof(data), data) == sizeof(data));
    assert(memcmp(data, input, 2) == 0);
    for (i = 2; i < sizeof(data); i++) assert(data[i] == 0);
    assert(root->ops->unlink(root, renamed) == 0 && !root->finddir(root, renamed));
    assert(file->read(file, offset, 2, data) == 2 && memcmp(data, input, 2) == 0);
    vfs_release(file);
    assert(exfat->statfs(root, &space) == 0 && space.bfree == CLUSTERS - 2);
    assert(exfat->unmount(root) == 0 && device.refs == 0);
}

static void test_exfat_rejects_invalid_boot_and_bitmap(void)
{
    make_exfat();
    disk[0][108] = 8;
    assert(!exfat->mount("/dev/test-disk", "/exfat"));
    make_exfat();
    disk[HEAP][24] = 1;
    assert(!exfat->mount("/dev/test-disk", "/exfat"));
    assert(device.refs == 0);
}

int main(void)
{
    exfat_vfs_register();
    RUN(test_exfat_write_truncate_and_remount);
    RUN(test_exfat_rejects_invalid_boot_and_bitmap);
    return 0;
}
