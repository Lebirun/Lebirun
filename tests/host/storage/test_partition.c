#include <string.h>

#include <lebirun/blkdev.h>
#include <lebirun/partition.h>

#include "host.h"

enum { DISK_SECTORS = 128, DEVICE_INDEX = 7 };

static uint8_t disk[DISK_SECTORS * BLKDEV_SECTOR_SIZE];
static blkdev_t device = {.sectors = DISK_SECTORS, .block_size = BLKDEV_SECTOR_SIZE};

blkdev_t *blkdev_get(uint64_t index)
{
    if (index != DEVICE_INDEX) return NULL;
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

int blkdev_read(blkdev_t *dev, uint64_t lba, uint64_t count, void *buf)
{
    assert(dev == &device && dev->refs > 0);
    if (lba >= dev->sectors || count > dev->sectors - lba) return -1;
    memcpy(buf, disk + lba * BLKDEV_SECTOR_SIZE, count * BLKDEV_SECTOR_SIZE);
    return 0;
}

static void mbr_entry(int sector, int slot, uint8_t type, uint32_t start,
                      uint32_t length)
{
    mbr_partition_entry_t entry = {.type = type, .lba_start = start, .sector_count = length};
    uint8_t *data;

    data = disk + sector * BLKDEV_SECTOR_SIZE;
    memcpy(data + MBR_PART_OFFSET + slot * sizeof(entry), &entry, sizeof(entry));
    data[510] = 0x55;
    data[511] = 0xaa;
}

static void test_primary_partitions(void)
{
    partition_table_t table;

    memset(disk, 0, sizeof(disk));
    mbr_entry(0, 0, PART_TYPE_FAT32_LBA, 8, 24);
    mbr_entry(0, 1, PART_TYPE_LINUX, 125, 4);
    mbr_entry(0, 3, PART_TYPE_LINUX, 64, 64);
    assert(partition_scan(DEVICE_INDEX, &table) == 0);
    assert(!table.is_gpt && table.count == 2);
    assert(table.parts[0].valid && table.parts[0].port_index == DEVICE_INDEX);
    assert(table.parts[0].part_number == 1 && table.parts[0].start_lba == 8);
    assert(table.parts[0].sector_count == 24 && table.parts[0].mbr_type == PART_TYPE_FAT32_LBA);
    assert(table.parts[1].part_number == 4 && table.parts[1].start_lba == 64);
    assert(table.parts[1].sector_count == 64);
    partition_table_free(&table);
    assert(!table.parts && table.count == 0 && table.capacity == 0);
    assert(device.refs == 0);
}

static void test_extended_partitions(void)
{
    partition_table_t table;
    int i;

    memset(disk, 0, sizeof(disk));
    mbr_entry(0, 0, PART_TYPE_EXTENDED_LBA, 16, 100);
    for (i = 0; i < 10; i++) {
        mbr_entry(16 + 4 * i, 0, PART_TYPE_LINUX, 1, 3);
        mbr_entry(16 + 4 * i, 1, PART_TYPE_EXTENDED_LBA, i == 9 ? 4 : 4 * (i + 1), 4);
    }
    assert(partition_scan(DEVICE_INDEX, &table) == 0);
    assert(!table.is_gpt && table.count == 10);
    for (i = 0; i < table.count; i++) {
        assert(table.parts[i].part_number == 5 + i);
        assert(table.parts[i].start_lba == (uint64_t)(17 + 4 * i));
        assert(table.parts[i].sector_count == 3);
    }
    partition_table_free(&table);
    assert(device.refs == 0);
}

static void test_gpt_partitions(void)
{
    gpt_header_t header = {
        .signature = GPT_SIGNATURE, .revision = GPT_REVISION_1_0,
        .partition_entry_lba = 2, .num_partition_entries = 4,
        .partition_entry_size = 168
    };
    gpt_partition_entry_t entry = {.starting_lba = 40, .ending_lba = 73};
    partition_table_t table;

    memset(disk, 0, sizeof(disk));
    mbr_entry(0, 0, PART_TYPE_GPT_PROTECT, 1, DISK_SECTORS - 1);
    memcpy(disk + BLKDEV_SECTOR_SIZE, &header, sizeof(header));
    memcpy(entry.type_guid, GPT_TYPE_LINUX_FS, sizeof(entry.type_guid));
    memcpy(disk + 2 * BLKDEV_SECTOR_SIZE + 3 * header.partition_entry_size,
           &entry, sizeof(entry));
    assert(partition_scan(DEVICE_INDEX, &table) == 0);
    assert(table.is_gpt && table.count == 1 && table.parts[0].is_gpt);
    assert(table.parts[0].part_number == 4 && table.parts[0].start_lba == 40);
    assert(table.parts[0].sector_count == 34);
    assert(memcmp(table.parts[0].gpt_type_guid, GPT_TYPE_LINUX_FS, 16) == 0);
    partition_table_free(&table);
    assert(device.refs == 0);
}

static void test_missing_device_and_partition_table(void)
{
    partition_table_t table;

    memset(disk, 0, sizeof(disk));
    assert(partition_scan(0, &table) == -1);
    assert(partition_scan(DEVICE_INDEX, &table) == -1);
    mbr_entry(0, 0, PART_TYPE_GPT_PROTECT, 1, DISK_SECTORS - 1);
    assert(partition_scan(DEVICE_INDEX, &table) == -1);
    assert(table.parts == NULL && table.count == 0 && device.refs == 0);
}

static void test_gpt_native_sector_units(void)
{
    gpt_header_t header = {
        .signature = GPT_SIGNATURE, .revision = GPT_REVISION_1_0,
        .partition_entry_lba = 2, .num_partition_entries = 4,
        .partition_entry_size = sizeof(gpt_partition_entry_t)
    };
    gpt_partition_entry_t entry = {.starting_lba = 3, .ending_lba = 7};
    partition_table_t table;

    memset(disk, 0, sizeof(disk));
    device.block_size = 4096;
    mbr_entry(0, 0, PART_TYPE_GPT_PROTECT, 1, 15);
    memcpy(disk + 4096, &header, sizeof(header));
    memcpy(entry.type_guid, GPT_TYPE_LINUX_FS, sizeof(entry.type_guid));
    memcpy(disk + 8192, &entry, sizeof(entry));
    assert(partition_scan(DEVICE_INDEX, &table) == 0);
    assert(table.is_gpt && table.count == 1);
    assert(table.parts[0].start_lba == 24 && table.parts[0].sector_count == 40);
    partition_table_free(&table);
    device.block_size = BLKDEV_SECTOR_SIZE;
}

int main(void)
{
    RUN(test_primary_partitions);
    RUN(test_extended_partitions);
    RUN(test_gpt_partitions);
    RUN(test_gpt_native_sector_units);
    RUN(test_missing_device_and_partition_table);
    return 0;
}
