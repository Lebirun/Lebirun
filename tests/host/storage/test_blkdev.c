#include <string.h>

#include <lebirun/blkdev.h>
#include <lebirun/mutex.h>

#include "host.h"

enum { PHYSICAL_BLOCK = 4096, BLOCKS = 3 };

struct backing_disk {
    uint8_t data[BLOCKS * PHYSICAL_BLOCK];
    uint64_t last_block;
    uint64_t last_count;
    unsigned reads;
    int error;
};

static unsigned releases;

void mutex_lock(mutex_t *mutex)
{
    assert(mutex != NULL);
}

void mutex_unlock(mutex_t *mutex)
{
    assert(mutex != NULL);
}

static int read_blocks(blkdev_t *dev, uint64_t block, uint64_t count, void *buf)
{
    struct backing_disk *disk = dev->priv;

    assert(block < BLOCKS && count <= BLOCKS - block);
    disk->last_block = block;
    disk->last_count = count;
    disk->reads++;
    memcpy(buf, disk->data + block * PHYSICAL_BLOCK, count * PHYSICAL_BLOCK);
    return disk->error;
}

static void release_device(blkdev_t *dev)
{
    assert(dev && dev->refs == 0);
    releases++;
}

static const blkdev_ops_t ops = {.read = read_blocks};

static void test_logical_read_crosses_physical_blocks(void)
{
    struct backing_disk backing = {0};
    blkdev_t dev = {.ops = &ops, .priv = &backing, .sectors = 24, .block_size = PHYSICAL_BLOCK};
    uint8_t buffer[3 * BLKDEV_SECTOR_SIZE + 2];
    unsigned i;

    for (i = 0; i < sizeof(backing.data); i++)
        backing.data[i] = (uint8_t)(i / BLKDEV_SECTOR_SIZE);
    memset(buffer, 0x7f, sizeof(buffer));
    assert(blkdev_read(&dev, 7, 3, buffer + 1) == 0);
    assert(backing.last_block == 0 && backing.last_count == 2);
    for (i = 0; i < sizeof(buffer) - 2; i++)
        assert(buffer[i + 1] == 7 + i / BLKDEV_SECTOR_SIZE);
    assert(buffer[0] == 0x7f && buffer[sizeof(buffer) - 1] == 0x7f);
}

static void test_failed_read_leaves_caller_buffer(void)
{
    struct backing_disk backing = {.error = -1};
    blkdev_t dev = {.ops = &ops, .priv = &backing, .sectors = 24, .block_size = PHYSICAL_BLOCK};
    uint8_t buffer[BLKDEV_SECTOR_SIZE];
    unsigned i;

    memset(buffer, 0x7f, sizeof(buffer));
    assert(blkdev_read(&dev, 24, 1, buffer) == -1);
    assert(blkdev_read(&dev, UINT64_MAX, 2, buffer) == -1);
    assert(backing.reads == 0);
    assert(blkdev_read(&dev, 8, 1, buffer) == -1);
    assert(backing.reads == 1 && backing.last_block == 1);
    for (i = 0; i < sizeof(buffer); i++) assert(buffer[i] == 0x7f);
}

static void test_unregister_preserves_held_device(void)
{
    blkdev_t first = {.ops = &ops, .block_size = 512, .release = release_device};
    blkdev_t optical = {.ops = &ops, .block_size = 2048, .type = BLKDEV_CDROM};
    blkdev_t *held;
    uint64_t next;
    int first_id;
    int optical_id;

    first_id = blkdev_register(&first);
    optical_id = blkdev_register(&optical);
    assert(first_id >= 0 && optical_id > first_id && blkdev_count() == 2);
    assert(strcmp(first.name, "sda") == 0 && strcmp(optical.name, "sr0") == 0);
    held = blkdev_get((uint64_t)first_id);
    assert(held == &first && first.refs == 2);
    blkdev_unregister((uint64_t)first_id);
    assert(blkdev_get((uint64_t)first_id) == NULL && releases == 0);
    next = (uint64_t)first_id;
    assert(blkdev_next(&next) == &optical && next == (uint64_t)optical_id);
    blkdev_put(held);
    assert(releases == 1);
    blkdev_unregister((uint64_t)optical_id);
    assert(blkdev_count() == 0);
}

int main(void)
{
    RUN(test_logical_read_crosses_physical_blocks);
    RUN(test_failed_read_leaves_caller_buffer);
    RUN(test_unregister_preserves_held_device);
    return 0;
}
