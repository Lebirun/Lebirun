#include <errno.h>
#include <string.h>

#include <lebirun/initrd.h>
#include <lebirun/mem_map.h>
#include <lebirun/mutex.h>
#include <lebirun/ramfs.h>
#include <lebirun/smp.h>
#include <lebirun/timekeeping.h>
#include <lebirun/uaccess.h>
#include <lebirun/vfs.h>

#include "host.h"
#include "syscall_defs.h"

static const char payload[] = "Lebirun initrd payload";
static struct {
    initrd_header_t header;
    initrd_file_header_t entries[2];
    char data[sizeof(payload) - 1];
} archive;
static unsigned pages_in_use;
static int copy_fails;
static task_t owner;
static task_t other;
static task_t *running_task;
static vfs_fs_type_t *ramfs_type;
int scheduler_initialized;
static int (*archive_count)(int, const char *, int);
static int (*archive_stat)(int, const char *, uint64_t);
static int (*archive_read)(int, const char *, int);
static int64_t (*clock_time)(uint64_t, const char *, int);
static int (*clock_ticks)(int, const char *, int);
volatile uint64_t tick_count;

void syscall_table_set(int number, void *handler)
{
    switch (number) {
    case SYSCALL_INITRD_COUNT: archive_count = handler; break;
    case SYSCALL_INITRD_STAT: archive_stat = handler; break;
    case SYSCALL_INITRD_READ: archive_read = handler; break;
    case SYSCALL_TIME: clock_time = handler; break;
    case SYSCALL_GETTICKS: clock_ticks = handler; break;
    default: assert(0);
    }
}

task_t *task_current(void)
{
    return running_task;
}

void vmm_map_page(uint64_t virt, uint64_t phys, uint64_t flags)
{
    assert(virt == phys + KERNEL_VMA && phys % PAGE_SIZE == 0 && flags == 3);
}

int copy_to_user(void *dest, const void *src, size_t size)
{
    if (copy_fails) return -1;
    memcpy(dest, src, size);
    return 0;
}

int __wrap_vfs_register_fs(vfs_fs_type_t *fs)
{
    assert(fs && fs->mount);
    if (strcmp(fs->name, "ramfs") == 0) ramfs_type = fs;
    return 0;
}

uint64_t timekeeping_realtime_ns(void)
{
    return 1700000000000000000ULL;
}

uint64_t pfa_get_usable_ram_kb(void)
{
    return 64 * 1024;
}

uint64_t pfa_alloc(void)
{
    void *page = kmalloc(PAGE_SIZE);

    if (page) pages_in_use++;
    return (uint64_t)(uintptr_t)page;
}

void pfa_free(uint64_t phys)
{
    assert(phys && pages_in_use > 0);
    pages_in_use--;
    kfree((void *)(uintptr_t)phys);
}

uint8_t *pmm_map_page(uint64_t phys, uint64_t *flags)
{
    assert(phys);
    *flags = 0;
    return (uint8_t *)(uintptr_t)phys;
}

void pmm_unmap_page(uint8_t *page, uint64_t flags)
{
    assert(page && flags == 0);
}

cpu_info_t *smp_this_cpu(void)
{
    return NULL;
}

void smp_tlb_flush_poll(void)
{
    assert(0);
}

void lock_scheduler(void)
{
    assert(0);
}

void unlock_scheduler(void)
{
    assert(0);
}

void schedule(void)
{
    assert(0);
}

void waitq_init(wait_queue_t *queue)
{
    memset(queue, 0, sizeof(*queue));
}

void waitq_add(wait_queue_t *queue, task_t *task)
{
    (void)queue;
    (void)task;
    assert(0);
}

void waitq_remove(wait_queue_t *queue, task_t *task)
{
    (void)queue;
    (void)task;
    assert(0);
}

void waitq_wake_one(wait_queue_t *queue)
{
    (void)queue;
    assert(0);
}

static void prepare_archive(void)
{
    memset(&archive, 0, sizeof(archive));
    archive.header.magic = INITRD_MAGIC;
    archive.header.version = INITRD_VERSION;
    archive.header.num_entries = 2;
    strcpy(archive.entries[0].name, "docs");
    archive.entries[0].type = INITRD_TYPE_DIR;
    archive.entries[0].parent_index = UINT16_MAX;
    archive.entries[0].reserved = UINT16_MAX;
    strcpy(archive.entries[1].name, "hello");
    archive.entries[1].type = INITRD_TYPE_FILE;
    archive.entries[1].permissions = INITRD_PERM_READ;
    archive.entries[1].uid = 123;
    archive.entries[1].offset = (uintptr_t)archive.data - (uintptr_t)&archive;
    archive.entries[1].length = sizeof(archive.data);
    memcpy(archive.data, payload, sizeof(archive.data));
}

static void load_archive(void)
{
    multiboot_module_t module = {
        .mod_start = (uint64_t)(uintptr_t)&archive - KERNEL_VMA,
        .mod_end = (uint64_t)(uintptr_t)(archive.data + sizeof(archive.data)) - KERNEL_VMA
    };

    initrd_init(1, (uint64_t)(uintptr_t)&module - KERNEL_VMA);
}

static void test_initrd_rejects_bad_entries(void)
{
    prepare_archive();
    archive.entries[0].parent_index = 1;
    archive.entries[0].reserved = 0;
    load_archive();
    assert(initrd_get_file_count() == 0 && !initrd_get_file(0));

    prepare_archive();
    archive.entries[1].length++;
    load_archive();
    assert(initrd_get_file_count() == 0 && !initrd_find_path("/docs/hello"));
}

static void test_initrd_paths_and_vfs_reads(void)
{
    vfs_node_t *root;
    vfs_node_t *dir;
    vfs_node_t *file;
    dirent_t *entry;
    uint8_t output[sizeof(payload)];

    prepare_archive();
    load_archive();
    assert(initrd_get_file_count() == 2 && !initrd_get_file(2));
    assert(initrd_find_path("/docs//hello") == initrd_get_file(1));
    assert(!initrd_find_path("/hello") && !initrd_find_path("/docs/hello/child"));
    root = initrd_get_vfs_root();
    assert(root && !root->finddir(root, "hello"));
    dir = root->finddir(root, "docs");
    assert(dir && dir->parent == root);
    entry = dir->readdir(dir, 0);
    assert(entry && entry->type == VFS_FILE && strcmp(entry->name, "hello") == 0);
    assert(!dir->readdir(dir, 1));
    file = dir->finddir(dir, "hello");
    assert(file && file->parent == dir && file->uid == 123 && file->mask == INITRD_PERM_READ);
    assert(file->read(file, 8, sizeof(output), output) == sizeof(archive.data) - 8);
    assert(memcmp(output, payload + 8, sizeof(archive.data) - 8) == 0);
    assert(file->read(file, sizeof(archive.data), 1, output) == 0);
}

static void test_initrd_descriptor_growth_and_failed_copy(void)
{
    enum { DESCRIPTORS = 12 };
    int fds[DESCRIPTORS];
    unsigned i;
    char output[sizeof(payload)] = {0};

    for (i = 0; i < DESCRIPTORS; i++) {
        fds[i] = initrd_open("/docs/hello", 0);
        assert(fds[i] >= 3 && (!i || fds[i] != fds[i - 1]));
    }
    assert(initrd_read(fds[0], output, 3) == 3 && memcmp(output, payload, 3) == 0);
    copy_fails = 1;
    assert(initrd_read(fds[0], output, sizeof(output)) == -EFAULT);
    copy_fails = 0;
    assert(initrd_read(fds[0], output, sizeof(output)) == sizeof(archive.data) - 3);
    assert(memcmp(output, payload + 3, sizeof(archive.data) - 3) == 0);
    assert(initrd_read(fds[0], output, sizeof(output)) == 0);
    assert(initrd_read(fds[DESCRIPTORS - 1], output, 1) == 1 && output[0] == payload[0]);
    for (i = 0; i < DESCRIPTORS; i++) assert(initrd_close(fds[i]) == 0);
    assert(initrd_read(fds[0], output, 1) == -EBADF);
    assert(initrd_open("/docs/hello", 0) == fds[0]);
    assert(initrd_close(fds[0]) == 0);
}

static void test_initrd_syscall_metadata_and_partial_read(void)
{
    uint64_t size;
    char name[64];
    char output[5];

    syscalls_initrd_init();
    assert(archive_count(0, NULL, 0) == 2);
    assert(archive_stat(1, name, (uintptr_t)&size) == 0);
    assert(strcmp(name, "hello") == 0 && size == sizeof(archive.data));
    assert(archive_read(1, output, sizeof(output)) == sizeof(output));
    assert(memcmp(output, payload, sizeof(output)) == 0);
    assert(archive_stat(2, name, 0) == -ENOENT);
}

static void test_time_syscalls_return_seconds_and_ticks(void)
{
    uint64_t seconds = 0;

    syscalls_time_init();
    tick_count = 73;
    assert(clock_ticks(0, NULL, 0) == 73);
    assert(clock_time((uintptr_t)&seconds, NULL, 0) == 1700000000);
    assert(seconds == 1700000000);
    copy_fails = 1;
    assert(clock_time((uintptr_t)&seconds, NULL, 0) == -EFAULT);
    copy_fails = 0;
}

static void test_initrd_copy_to_ramfs(void)
{
    uint8_t output[sizeof(payload)];
    vfs_node_t *root;
    vfs_node_t *docs;
    vfs_node_t *tmp;

    ramfs_vfs_register();
    assert(ramfs_type);
    root = ramfs_type->mount(NULL, "/");
    assert(root);
    initrd_copy_to_root();
    assert(ramfs_find_node("/usr/bin") && ramfs_find_node("/docs"));
    assert(ramfs_read("/docs/hello", 0, output, sizeof(output)) == sizeof(archive.data));
    assert(memcmp(output, payload, sizeof(archive.data)) == 0);
    docs = root->finddir(root, "docs");
    tmp = root->finddir(root, "tmp");
    assert(docs && tmp);
    assert(docs->ops->rename(docs, "missing", tmp, "copied", 0) == -ENOENT);
    assert(docs->ops->rename(docs, "hello", tmp, "copied", 0) == 0);
    assert(!ramfs_find_node("/docs/hello"));
    assert(ramfs_read("/tmp/copied", 0, output, sizeof(output)) == sizeof(archive.data));
    assert(memcmp(output, payload, sizeof(archive.data)) == 0);
    assert(ramfs_unlink("/tmp/copied") == 0);
}

static void test_ramfs_sparse_write_and_truncate(void)
{
    const char *path = "/tmp/sparse";
    const uint64_t offset = 2 * PAGE_SIZE - 1;
    uint8_t data[] = {0x5a, 0xa5};
    uint8_t output[4];

    assert(pages_in_use == 0 && ramfs_create_file(path, 0644) == 0);
    assert(ramfs_write(path, offset, data, sizeof(data)) == sizeof(data));
    assert(pages_in_use == 2);
    memset(output, 0xff, sizeof(output));
    assert(ramfs_read(path, offset - 2, output, sizeof(output)) == sizeof(output));
    assert(output[0] == 0 && output[1] == 0 && memcmp(output + 2, data, sizeof(data)) == 0);
    assert(ramfs_read(path, 0, output, sizeof(output)) == sizeof(output));
    assert(!(output[0] | output[1] | output[2] | output[3]));
    assert(ramfs_truncate(path, offset) == 0 && pages_in_use == 1);
    assert(ramfs_truncate(path, offset + sizeof(data)) == 0 && pages_in_use == 1);
    assert(ramfs_read(path, offset, output, sizeof(output)) == sizeof(data));
    assert(output[0] == 0 && output[1] == 0);
    assert(ramfs_unlink(path) == 0 && pages_in_use == 0);
}

static void test_mutex_recursive_ownership(void)
{
    mutex_t mutex;

    scheduler_initialized = 1;
    running_task = &owner;
    mutex_init(&mutex);
    mutex_lock(&mutex);
    assert(mutex_trylock(&mutex) == 1 && mutex.depth == 2);

    running_task = &other;
    mutex_unlock(&mutex);
    assert(mutex_trylock(&mutex) == 0 && mutex.depth == 2);

    running_task = &owner;
    mutex_unlock(&mutex);
    assert(mutex.locked && mutex.depth == 1);
    mutex_unlock(&mutex);

    running_task = &other;
    assert(mutex_trylock(&mutex) == 1 && mutex.depth == 1);
    mutex_unlock(&mutex);
    assert(!mutex.locked && !mutex.depth && !mutex.owner);
    running_task = NULL;
    scheduler_initialized = 0;
}

int main(void)
{
    RUN(test_initrd_rejects_bad_entries);
    RUN(test_initrd_paths_and_vfs_reads);
    RUN(test_initrd_descriptor_growth_and_failed_copy);
    RUN(test_initrd_syscall_metadata_and_partial_read);
    RUN(test_time_syscalls_return_seconds_and_ticks);
    RUN(test_initrd_copy_to_ramfs);
    RUN(test_ramfs_sparse_write_and_truncate);
    RUN(test_mutex_recursive_ownership);
    return 0;
}
