#include <lebirun/blkdev.h>
#include <lebirun/common.h>
#include <lebirun/mem_map.h>
#include <lebirun/mutex.h>
#include <lebirun/smp.h>
#include <limits.h>
#include <string.h>
#include <stdio.h>

static blkdev_t **blkdevs;
static uint64_t blkdev_total;
static uint64_t blkdev_capacity;
static uint64_t blkdev_next_id;
static mutex_t blkdev_lock;

typedef struct blkdev_write_range {
    blkdev_t *dev;
    uint64_t first;
    uint64_t last;
    struct blkdev_write_range *next;
    struct blkdev_write_range *prev;
    wait_queue_t waiters;
} blkdev_write_range_t;

static int BLKDEV_HOTPLUG blkdev_name_used(const char *name) {
    uint64_t i;

    for (i = 0; i < blkdev_total; i++) {
        if (blkdevs[i] && !strcmp(blkdevs[i]->name, name)) return 1;
    }
    return 0;
}

int BLKDEV_HOTPLUG blkdev_register(blkdev_t *dev) {
    blkdev_t **list;
    uint64_t capacity;
    uint32_t n;
    int id;

    if (!dev || !dev->ops || dev->block_size < BLKDEV_SECTOR_SIZE ||
        (dev->block_size & (dev->block_size - 1)))
        return -1;
    mutex_lock(&blkdev_lock);
    if (blkdev_next_id > INT_MAX) {
        mutex_unlock(&blkdev_lock);
        return -1;
    }
    if (blkdev_total == blkdev_capacity) {
        capacity = blkdev_capacity ? blkdev_capacity * 2 : 4;
        list = krealloc(blkdevs, capacity * sizeof(*list));
        if (!list) {
            mutex_unlock(&blkdev_lock);
            return -1;
        }
        blkdevs = list;
        blkdev_capacity = capacity;
    }
    for (n = 0; !dev->name[0] || blkdev_name_used(dev->name); n++) {
        if (dev->type == BLKDEV_CDROM)
            snprintf(dev->name, sizeof(dev->name), "sr%u", n);
        else if (n < 26)
            snprintf(dev->name, sizeof(dev->name), "sd%c", 'a' + n);
        else
            snprintf(dev->name, sizeof(dev->name), "sd%c%c",
                     'a' + n / 26 - 1, 'a' + n % 26);
    }
    spinlock_init(&dev->write_lock);
    dev->writes = NULL;
    dev->write_tail = NULL;
    dev->refs = 1;
    id = (int)blkdev_next_id++;
    dev->id = (uint64_t)id;
    blkdevs[blkdev_total++] = dev;
    mutex_unlock(&blkdev_lock);
    return id;
}

static uint64_t blkdev_slot(uint64_t id) {
    uint64_t low;
    uint64_t high;
    uint64_t mid;

    low = 0;
    high = blkdev_total;
    while (low < high) {
        mid = low + (high - low) / 2;
        if (blkdevs[mid]->id < id) low = mid + 1;
        else high = mid;
    }
    return low;
}

void blkdev_put(blkdev_t *dev) {
    if (dev && dev->release &&
        __atomic_sub_fetch(&dev->refs, 1, __ATOMIC_ACQ_REL) == 0)
        dev->release(dev);
}

void blkdev_unregister(uint64_t index) {
    blkdev_t *dev;
    blkdev_t **smaller;
    uint64_t slot;

    dev = NULL;
    mutex_lock(&blkdev_lock);
    slot = blkdev_slot(index);
    if (slot < blkdev_total && blkdevs[slot]->id == index) {
        dev = blkdevs[slot];
        blkdev_total--;
        memmove(blkdevs + slot, blkdevs + slot + 1,
                (blkdev_total - slot) * sizeof(*blkdevs));
        if (!blkdev_total) {
            kfree(blkdevs);
            blkdevs = NULL;
            blkdev_capacity = 0;
        } else if (blkdev_total <= blkdev_capacity / 4) {
            smaller = krealloc(blkdevs, blkdev_total * sizeof(*blkdevs));
            if (smaller) {
                blkdevs = smaller;
                blkdev_capacity = blkdev_total;
            }
        }
    }
    mutex_unlock(&blkdev_lock);
    blkdev_put(dev);
}

static blkdev_t *blkdev_lookup(uint64_t *index, int next) {
    blkdev_t *dev;
    uint64_t slot;

    dev = NULL;
    mutex_lock(&blkdev_lock);
    slot = blkdev_slot(*index);
    if (slot < blkdev_total && (next || blkdevs[slot]->id == *index)) {
        dev = blkdevs[slot];
        *index = dev->id;
        if (dev->release)
            __atomic_add_fetch(&dev->refs, 1, __ATOMIC_RELAXED);
    }
    mutex_unlock(&blkdev_lock);
    return dev;
}

blkdev_t *blkdev_get(uint64_t index) {
    return blkdev_lookup(&index, 0);
}

blkdev_t *blkdev_next(uint64_t *index) {
    return blkdev_lookup(index, 1);
}

int blkdev_exists(uint64_t index) {
    uint64_t slot;
    int exists;

    mutex_lock(&blkdev_lock);
    slot = blkdev_slot(index);
    exists = slot < blkdev_total && blkdevs[slot]->id == index;
    mutex_unlock(&blkdev_lock);
    return exists;
}

uint64_t blkdev_count(void) {
    uint64_t count;

    mutex_lock(&blkdev_lock);
    count = blkdev_total;
    mutex_unlock(&blkdev_lock);
    return count;
}

uint64_t blkdev_phys(const void *addr) {
    uint64_t va = (uint64_t)(uintptr_t)addr;
    uint64_t pml4 = vmm_get_kernel_cr3();
    uint64_t phys;

    if (va < KERNEL_VMA || !pml4) return 0;
    phys = vmm_get_phys_in_pml4(pml4, va & ~(PAGE_SIZE - 1));
    if (!phys && demand_commit_page(va) == 0)
        phys = vmm_get_phys_in_pml4(pml4, va & ~(PAGE_SIZE - 1));
    return phys ? phys + (va & (PAGE_SIZE - 1)) : 0;
}

static int blkdev_direct(const void *buf) {
    uint64_t va = (uint64_t)(uintptr_t)buf;

    return va >= KERNEL_VMA && !(va & 3);
}

static int blkdev_write_claim(blkdev_write_range_t *range, task_t *waiter) {
    blkdev_write_range_t *prev;
    blkdev_write_range_t *active;
    blkdev_t *dev;
    uint64_t flags;
    int claimed;

    dev = range->dev;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    spin_lock(&dev->write_lock);
    prev = dev->write_tail;
    if (prev && prev->last < range->first) {
        active = NULL;
    } else {
        prev = NULL;
        active = dev->writes;
        while (active && active->last < range->first) {
            prev = active;
            active = active->next;
        }
    }
    claimed = !active || range->last < active->first;
    if (claimed) {
        range->next = active;
        range->prev = prev;
        if (prev) prev->next = range;
        else dev->writes = range;
        if (active) active->prev = range;
        else dev->write_tail = range;
    } else if (waiter) {
        waitq_add(&active->waiters, waiter);
    }
    spin_unlock(&dev->write_lock);
    __asm__ volatile("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
    return claimed;
}

static void blkdev_write_begin(blkdev_write_range_t *range, blkdev_t *dev,
                               uint64_t lba, uint64_t sectors) {
    extern int scheduler_initialized;
    cpu_info_t *cpu;
    task_t *task;
    uint64_t factor;
    uint64_t flags;
    int claimed;
    int queued;

    factor = dev->block_size / BLKDEV_SECTOR_SIZE;
    range->dev = dev;
    range->first = lba / factor;
    range->last = (lba + (sectors - 1)) / factor;
    waitq_init(&range->waiters);
    if (blkdev_write_claim(range, NULL)) return;
    __asm__ volatile("pushfq; popq %0" : "=r"(flags));
    cpu = smp_this_cpu();
    task = current_task;
    if (!scheduler_initialized || !smp_scheduling_enabled() || !task ||
        (task->id == 0 && !task->is_user) || !(flags & (1ULL << 9)) ||
        !cpu || cpu->scheduler_lock_depth) {
        while (!blkdev_write_claim(range, NULL)) cpu_relax();
        return;
    }
    for (;;) {
        lock_scheduler();
        claimed = blkdev_write_claim(range, task);
        queued = task->state == TASK_BLOCKED;
        unlock_scheduler();
        if (claimed) return;
        if (queued) {
            schedule();
            lock_scheduler();
            if (task->waiting_queue) waitq_remove(task->waiting_queue, task);
            unlock_scheduler();
        } else {
            cpu_relax();
        }
    }
}

static void blkdev_write_end(blkdev_write_range_t *range) {
    blkdev_t *dev;
    uint64_t flags;
    int waiting;

    dev = range->dev;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    spin_lock(&dev->write_lock);
    if (range->prev) range->prev->next = range->next;
    else dev->writes = range->next;
    if (range->next) range->next->prev = range->prev;
    else dev->write_tail = range->prev;
    waiting = __atomic_load_n(&range->waiters.head, __ATOMIC_RELAXED) != NULL;
    spin_unlock(&dev->write_lock);
    __asm__ volatile("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
    if (waiting) waitq_wake_all(&range->waiters);
}

static int blkdev_range_valid(blkdev_t *dev, uint64_t lba, uint64_t count) {
    return dev && count && count - 1 <= UINT64_MAX - lba &&
           (!dev->sectors ||
            (lba < dev->sectors && count <= dev->sectors - lba));
}

static int blkdev_io(blkdev_t *dev, uint64_t lba, uint64_t count,
                     void *buf, int wr) {
    uint64_t f;
    uint64_t first;
    uint64_t n;
    uint64_t off;
    uint8_t *tmp;
    int r;

    if (!buf || count > UINT64_MAX / BLKDEV_SECTOR_SIZE ||
        !blkdev_range_valid(dev, lba, count))
        return -1;
    if (wr ? !dev->ops->write : !dev->ops->read) return -1;
    f = dev->block_size / BLKDEV_SECTOR_SIZE;
    if (!(lba % f) && !(count % f)) {
        if (blkdev_direct(buf))
            return wr ? dev->ops->write(dev, lba / f, count / f, buf) :
                        dev->ops->read(dev, lba / f, count / f, buf);
    } else if (wr) {
        return -1;
    }
    first = lba / f;
    n = (lba + (count - 1)) / f - first + 1;
    if (n > UINT64_MAX / dev->block_size) return -1;
    tmp = (uint8_t *)kmalloc(n * dev->block_size);
    if (!tmp) return -1;
    off = (lba % f) * BLKDEV_SECTOR_SIZE;
    if (wr) {
        memcpy(tmp, buf, count * BLKDEV_SECTOR_SIZE);
        r = dev->ops->write(dev, first, n, tmp);
    } else {
        r = dev->ops->read(dev, first, n, tmp);
        if (!r) memcpy(buf, tmp + off, count * BLKDEV_SECTOR_SIZE);
    }
    kfree(tmp);
    return r;
}

int blkdev_read(blkdev_t *dev, uint64_t lba, uint64_t count, void *buf) {
    return blkdev_io(dev, lba, count, buf, 0);
}

int blkdev_write(blkdev_t *dev, uint64_t lba, uint64_t count,
                 const void *buf) {
    blkdev_write_range_t range;
    uint64_t factor;
    int result;

    if (!buf || count > UINT64_MAX / BLKDEV_SECTOR_SIZE ||
        !blkdev_range_valid(dev, lba, count) || !dev->ops->write) return -1;
    factor = dev->block_size / BLKDEV_SECTOR_SIZE;
    if (lba % factor || count % factor)
        return blkdev_write_bytes(dev, lba, 0, count * BLKDEV_SECTOR_SIZE, buf);
    blkdev_write_begin(&range, dev, lba, count);
    result = blkdev_io(dev, lba, count, (void *)buf, 1);
    blkdev_write_end(&range);
    return result;
}

int blkdev_write_bytes(blkdev_t *dev, uint64_t lba, uint64_t skip,
                       uint64_t bytes, const void *buf) {
    blkdev_write_range_t range;
    const uint8_t *src;
    uint8_t *tmp;
    uint64_t sectors;
    uint64_t factor;
    uint64_t block;
    uint64_t off;
    uint64_t chunk;
    int result;

    if (!bytes || !buf || skip >= BLKDEV_SECTOR_SIZE ||
        bytes > UINT64_MAX - skip) return -1;
    sectors = (skip + bytes - 1) / BLKDEV_SECTOR_SIZE + 1;
    if (!blkdev_range_valid(dev, lba, sectors) || !dev->ops->write) return -1;
    factor = dev->block_size / BLKDEV_SECTOR_SIZE;
    if (!skip && !(lba % factor) && !(bytes % dev->block_size))
        return blkdev_write(dev, lba, sectors, buf);
    if (!dev->ops->read) return -1;
    block = lba / factor;
    off = (lba % factor) * BLKDEV_SECTOR_SIZE + skip;
    src = buf;
    tmp = kmalloc(dev->block_size);
    if (!tmp) return -1;
    result = 0;
    blkdev_write_begin(&range, dev, lba, sectors);
    while (bytes) {
        if (!off && bytes >= dev->block_size) {
            chunk = bytes - bytes % dev->block_size;
            result = blkdev_io(dev, block * factor,
                               chunk / BLKDEV_SECTOR_SIZE, (void *)src, 1);
            block += chunk / dev->block_size;
        } else {
            chunk = dev->block_size - off;
            if (chunk > bytes) chunk = bytes;
            result = dev->ops->read(dev, block, 1, tmp);
            if (!result) {
                memcpy(tmp + off, src, chunk);
                result = dev->ops->write(dev, block, 1, tmp);
            }
            block++;
        }
        if (result) break;
        src += chunk;
        bytes -= chunk;
        off = 0;
    }
    blkdev_write_end(&range);
    kfree(tmp);
    return result;
}

int blkdev_writev(blkdev_t *dev, uint64_t lba, uint64_t sectors,
                  const void *const *bufs, uint32_t count, uint64_t bytes) {
    uint64_t per;
    uint32_t i;
    blkdev_write_range_t range;
    int result;

    if (!blkdev_range_valid(dev, lba, sectors) ||
        sectors > UINT64_MAX / BLKDEV_SECTOR_SIZE ||
        !bufs || !count || !bytes || bytes % BLKDEV_SECTOR_SIZE ||
        count > UINT64_MAX / bytes ||
        (uint64_t)count * bytes != sectors * BLKDEV_SECTOR_SIZE)
        return -1;
    if (dev->ops->writev && dev->block_size == BLKDEV_SECTOR_SIZE) {
        blkdev_write_begin(&range, dev, lba, sectors);
        result = dev->ops->writev(dev, lba, sectors, bufs, count, bytes);
        blkdev_write_end(&range);
        return result;
    }
    per = bytes / BLKDEV_SECTOR_SIZE;
    for (i = 0; i < count; i++) {
        if (blkdev_write(dev, lba + i * per, per, bufs[i]) != 0) return -1;
    }
    return 0;
}

int blkdev_flush(blkdev_t *dev) {
    if (!dev || !dev->ops->flush) return -1;
    return dev->ops->flush(dev);
}
