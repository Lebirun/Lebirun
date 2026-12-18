#include <string.h>

#include <lebirun/iso9660.h>
#include <lebirun/mem_map.h>

#include "host.h"

enum { SECTORS = 24, PVD_SECTOR = 17, ROOT_SECTOR = 18, FILE_SECTOR = 20 };

static uint8_t disk[SECTORS][ISO9660_SECTOR_SIZE];
static vfs_node_t device;
static vfs_fs_type_t *iso;

int vfs_register_fs(vfs_fs_type_t *fs)
{
    assert(fs && !strcmp(fs->name, "iso9660"));
    iso = fs;
    return 0;
}

uint64_t vfs_readonly_mount_flags(vfs_node_t *root)
{
    (void)root;
    return VFS_MS_RDONLY;
}

vfs_node_t *vfs_namei(const char *path)
{
    return strcmp(path, "/dev/test-cd") == 0 ? &device : NULL;
}

uint64_t vfs_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer)
{
    assert(node == &device);
    if (offset > sizeof(disk) || size > sizeof(disk) - offset) return 0;
    memcpy(buffer, (const uint8_t *)disk + offset, size);
    return size;
}

int vfs_node_set_name(vfs_node_t *node, const char *name)
{
    assert(strlen(name) < sizeof(node->name));
    strcpy(node->name, name);
    return 0;
}

int vfs_dirent_set_name(dirent_t *entry, const char *name)
{
    assert(strlen(name) < sizeof(entry->name));
    strcpy(entry->name, name);
    return 0;
}

static void directory_record(uint8_t *buffer, uint8_t flags, uint8_t start, uint16_t size,
                             const char *name, uint8_t name_length)
{
    buffer[0] = 33 + name_length + (name_length % 2 == 0);
    buffer[2] = start;
    buffer[9] = start;
    buffer[10] = (uint8_t)size;
    buffer[11] = (uint8_t)(size >> 8);
    buffer[16] = (uint8_t)(size >> 8);
    buffer[17] = (uint8_t)size;
    buffer[25] = flags;
    buffer[28] = 1;
    buffer[31] = 1;
    buffer[32] = name_length;
    memcpy(buffer + 33, name, name_length);
}

static void make_iso(void)
{
    iso9660_pvd_t *pvd = (void *)disk[PVD_SECTOR];
    const char name[] = "PROBE.TXT;1";

    memset(disk, 0, sizeof(disk));
    memcpy(disk[16] + 1, "CD001", 5);
    pvd->type = ISO9660_VD_PRIMARY;
    memcpy(pvd->id, "CD001", sizeof(pvd->id));
    pvd->logical_block_size[1] = ISO9660_SECTOR_SIZE >> 8;
    pvd->logical_block_size[2] = ISO9660_SECTOR_SIZE >> 8;
    directory_record(pvd->root_dir_entry, ISO9660_DE_FLAG_DIRECTORY, ROOT_SECTOR,
                     2 * ISO9660_SECTOR_SIZE, "", 1);
    directory_record(disk[ROOT_SECTOR], ISO9660_DE_FLAG_DIRECTORY, ROOT_SECTOR,
                     2 * ISO9660_SECTOR_SIZE, "", 1);
    directory_record(disk[ROOT_SECTOR + 1], 0, FILE_SECTOR, ISO9660_SECTOR_SIZE + 2,
                     name, sizeof(name) - 1);
    memcpy(disk[FILE_SECTOR] + ISO9660_SECTOR_SIZE - 2, "ab", 2);
    memcpy(disk[FILE_SECTOR + 1], "cd", 2);
}

static void test_iso_directory_padding_and_cross_sector_read(void)
{
    vfs_node_t *root;
    vfs_node_t *file;
    dirent_t *entry;
    uint8_t output[8] = {0};

    make_iso();
    root = iso->mount("/dev/test-cd", "/cd");
    assert(root && root->length == 2 * ISO9660_SECTOR_SIZE);
    assert(iso->mount_flags && iso->mount_flags(root) == VFS_MS_RDONLY);
    entry = root->readdir(root, 0);
    assert(entry && entry->type == VFS_FILE && strcmp(entry->name, "probe.txt") == 0);
    assert(!root->readdir(root, 1));
    assert(!root->finddir(root, "missing.txt"));
    file = root->finddir(root, "probe.txt");
    assert(file && file->inode == FILE_SECTOR);
    assert(file->read(file, ISO9660_SECTOR_SIZE - 2, sizeof(output), output) == 4);
    assert(memcmp(output, "abcd", 4) == 0 && output[4] == 0);
    assert(file->read(file, ISO9660_SECTOR_SIZE + 2, 1, output) == 0);
    kfree(file->private_data);
    assert(iso->unmount(root) == 0);
}

static void test_iso_rejects_missing_descriptor(void)
{
    make_iso();
    disk[PVD_SECTOR][0] = ISO9660_VD_TERMINATOR;
    assert(iso->mount("/dev/test-cd", "/cd") == NULL);
    assert(iso->mount("/dev/missing", "/cd") == NULL);
}

int main(void)
{
    iso9660_vfs_register();
    RUN(test_iso_directory_padding_and_cross_sector_read);
    RUN(test_iso_rejects_missing_descriptor);
    return 0;
}
