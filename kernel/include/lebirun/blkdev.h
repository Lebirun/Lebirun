#ifndef LEBIRUN_BLKDEV_H
#define LEBIRUN_BLKDEV_H

#include <stdint.h>
#include <lebirun/common.h>
#include <lebirun/spinlock.h>
#include <lebirun/task.h>

#define BLKDEV_SECTOR_SIZE 512

#if CONFIG_DRIVER_USB_HOTPLUG && CONFIG_DRIVER_USB_STORAGE
#define BLKDEV_HOTPLUG
#define BLKDEV_LOG(...) printf(__VA_ARGS__)
#else
#define BLKDEV_HOTPLUG KERNEL_INIT
#define BLKDEV_LOG KERNEL_INIT_LOG
#endif

enum {
    BLKDEV_DISK,
    BLKDEV_CDROM,
};

typedef struct blkdev blkdev_t;

typedef struct {
    int (*read)(blkdev_t *dev, uint64_t lba, uint64_t count, void *buf);
    int (*write)(blkdev_t *dev, uint64_t lba, uint64_t count, const void *buf);
    int (*writev)(blkdev_t *dev, uint64_t lba, uint64_t sectors,
                  const void *const *bufs, uint32_t count, uint64_t bytes);
    int (*flush)(blkdev_t *dev);
} blkdev_ops_t;

struct blkdev {
    const blkdev_ops_t *ops;
    void *priv;
    uint64_t sectors;
    uint32_t block_size;
    uint8_t type;
    char name[16];
    struct blkdev_write_range *writes;
    wait_queue_t write_waiters;
    spinlock_t write_lock;
    unsigned int write_waiting;
    uint64_t id;
    uint64_t refs;
    void (*release)(blkdev_t *dev);
};

int blkdev_register(blkdev_t *dev);
void blkdev_unregister(uint64_t index);
blkdev_t *blkdev_get(uint64_t index);
blkdev_t *blkdev_next(uint64_t *index);
void blkdev_put(blkdev_t *dev);
int blkdev_exists(uint64_t index);

static inline void blkdev_put_scope(blkdev_t **dev) {
    blkdev_put(*dev);
}

#define BLKDEV_REF __attribute__((cleanup(blkdev_put_scope)))
uint64_t blkdev_count(void);
uint64_t blkdev_phys(const void *addr);
int blkdev_read(blkdev_t *dev, uint64_t lba, uint64_t count, void *buf);
int blkdev_write(blkdev_t *dev, uint64_t lba, uint64_t count, const void *buf);
int blkdev_write_bytes(blkdev_t *dev, uint64_t lba, uint64_t skip,
                       uint64_t bytes, const void *buf);
int blkdev_writev(blkdev_t *dev, uint64_t lba, uint64_t sectors,
                  const void *const *bufs, uint32_t count, uint64_t bytes);
int blkdev_flush(blkdev_t *dev);

#endif
