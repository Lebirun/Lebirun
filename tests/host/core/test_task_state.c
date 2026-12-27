#include <stdlib.h>
#include <string.h>

#include <lebirun/mem_map.h>
#include <lebirun/smp.h>
#include <lebirun/task.h>
#include <lebirun/timekeeping.h>

#include "host.h"
#include "task_priv.h"

enum { BASE = 0x400000, PAGE_A = 0x5000, PAGE_B = 0x6000 };
static uint64_t page_a[PAGE_SIZE / sizeof(uint64_t)];
static uint64_t page_b[PAGE_SIZE / sizeof(uint64_t)];
static uint64_t pages[2];
static uint64_t flags[2];
static uint64_t earliest;
static unsigned scheduler_depth;
static unsigned shares;
static unsigned releases;
static task_t first;
static task_t second;
task_t *dead_queue_head;

task_t *task_current(void)
{
    return &first;
}

int __wrap_task_ptr_valid(task_t *task)
{
    return task == &first || task == &second;
}

void lock_scheduler(void)
{
    scheduler_depth++;
}

void unlock_scheduler(void)
{
    assert(scheduler_depth);
    scheduler_depth--;
}

void kernel_panic_custom(const char *category, const char *format, ...)
{
    (void)category;
    (void)format;
    assert(0);
}

void mutex_init(mutex_t *mutex)
{
    memset(mutex, 0, sizeof(*mutex));
}

int mutex_trylock(mutex_t *mutex)
{
    if (mutex->locked) return 0;
    mutex->locked = 1;
    return 1;
}

void mutex_unlock(mutex_t *mutex)
{
    assert(mutex->locked);
    mutex->locked = 0;
}

void *kmalloc_aligned(size_t size, uint64_t alignment)
{
    return aligned_alloc(alignment, size);
}

void kfree_aligned(void *ptr)
{
    free(ptr);
}

void smp_tick_deadline(uint64_t deadline)
{
    earliest = deadline;
}

uint64_t timekeeping_monotonic_ns(void)
{
    return 100;
}

uint64_t timekeeping_realtime_ns(void)
{
    return 100;
}

uint64_t pit_get_frequency(void)
{
    return 3000;
}

int copy_from_user(void *dest, const void *src, size_t size)
{
    (void)dest;
    (void)src;
    (void)size;
    return -1;
}

uint64_t vmm_get_flags_and_next(uint64_t pml4, uint64_t address, uint64_t *next)
{
    assert(pml4 == PAGE_SIZE);
    if (next) *next = address + PAGE_SIZE;
    if (address < BASE || address >= BASE + 2 * PAGE_SIZE) return 0;
    return flags[(address - BASE) / PAGE_SIZE];
}

uint64_t vmm_get_flags_in_pml4(uint64_t pml4, uint64_t address)
{
    return vmm_get_flags_and_next(pml4, address, NULL);
}

uint64_t vmm_get_phys_in_pml4(uint64_t pml4, uint64_t address)
{
    assert(pml4 == PAGE_SIZE && address >= BASE && address < BASE + 2 * PAGE_SIZE);
    return pages[(address - BASE) / PAGE_SIZE];
}

int vmm_map_page_in_pml4(uint64_t pml4, uint64_t address, uint64_t physical, uint64_t mode)
{
    assert(pml4 == PAGE_SIZE && address >= BASE && address < BASE + 2 * PAGE_SIZE);
    pages[(address - BASE) / PAGE_SIZE] = physical;
    flags[(address - BASE) / PAGE_SIZE] = mode;
    return 0;
}

void *pt_direct_ptr(uint64_t physical)
{
    if (physical == PAGE_A) return page_a;
    assert(physical == PAGE_B);
    return page_b;
}

int pfa_ref_share(uint64_t physical, const char **failure)
{
    assert(physical == PAGE_A && !failure);
    shares++;
    return 0;
}

void pfa_cow_release64(uint64_t physical)
{
    assert(physical == PAGE_B);
    releases++;
}

int task_pml4_is_current_on_any_cpu(uint64_t pml4)
{
    assert(pml4 == PAGE_SIZE);
    return 0;
}

uint64_t vmm_count_user_page_tables(uint64_t pml4)
{
    assert(pml4 == PAGE_SIZE);
    return 3;
}

uint64_t vmm_count_present_pages_in_range(uint64_t pml4, uint64_t start, uint64_t end)
{
    assert(pml4 == PAGE_SIZE && end >= start);
    return (end - start) / PAGE_SIZE;
}

void exec_cleanup_stats(uint64_t *entries, uint64_t *pages)
{
    *entries = 1;
    *pages = 2;
}

static void test_task_cwd_is_relative_to_root_and_copied(void)
{
    char *file;

    assert(task_set_root(&first, "/sandbox") == 0);
    assert(task_set_root(&first, "relative") == -1);
    assert(task_set_cwd(&first, "/sandbox/docs") == 0);
    assert(strcmp(first.cwd, "/docs") == 0);
    assert(task_copy_cwd(&second, &first) == 0);
    assert(task_set_cwd(&first, "/sandbox") == 0 && !first.cwd);
    file = task_cwd_path(&second, "note");
    assert(file && strcmp(file, "/docs/note") == 0);
    kfree(file);
    task_free_cwd(&first);
    task_free_cwd(&second);
    assert(!first.cwd && !second.root && scheduler_depth == 0);
}

static void test_sleep_deadlines_sort_and_remove(void)
{
    first.wake_deadline_ns = sleepq_deadline_after_ticks(2);
    second.wake_deadline_ns = sleepq_deadline_after_ticks(1);
    assert(first.wake_deadline_ns == 666767 && second.wake_deadline_ns == 333434);
    assert(sleepq_deadline_after_ticks(UINT64_MAX) == UINT64_MAX);
    sleepq_insert(&first);
    sleepq_insert(&second);
    assert(earliest == second.wake_deadline_ns && task_next_wake_ns() == earliest);
    sleepq_remove(&second);
    assert(!second.in_sleep_queue && !second.sleep_next);
    assert(task_next_wake_ns() == first.wake_deadline_ns);
    sleepq_remove(&first);
    assert(task_next_wake_ns() == UINT64_MAX);
}

static void test_wait_queue_appends_in_order(void)
{
    wait_queue_t queue = {0};

    waitq_add(&queue, &first);
    waitq_add(&queue, &second);
    assert(queue.head == &first && first.wait_next == &second && !second.wait_next);
    assert(first.waiting_queue == &queue && second.waiting_queue == &queue);
    waitq_remove(&queue, &first);
    assert(queue.head == &second && !first.waiting_queue);
    waitq_remove(&queue, &second);
    assert(!queue.head && !second.waiting_queue && scheduler_depth == 0);
}

static void test_fpu_state_has_hardware_defaults(void)
{
    uint16_t control;
    uint32_t mxcsr;

    assert(task_fpu_frame_size(&first) == 0);
    assert(task_init_fpu_state(&first) == 0 && (uintptr_t)first.fpu_state % 64 == 0);
    assert(task_fpu_frame_size(&first) == 512);
    memcpy(&control, first.fpu_state, sizeof(control));
    memcpy(&mxcsr, first.fpu_state + 24, sizeof(mxcsr));
    assert(control == 0x37f && mxcsr == 0x1f80);
    task_free_fpu_state(&first);
    assert(task_fpu_frame_size(&first) == 0 && !first.fpu_state);
}

static void test_futex_keys_track_shared_pages_and_offsets(void)
{
    const int *address = (const int *)(uintptr_t)(BASE + 12);
    uint64_t private_key;

    first.pml4_phys = PAGE_SIZE;
    second.cr3 = PAGE_SIZE;
    pages[0] = PAGE_A;
    flags[0] = VMM_PTE_PRESENT | VMM_PTE_USER;
    private_key = task_futex_key(&first, address, 1);
    assert(private_key && task_futex_key(&first, address, 0) == private_key);
    flags[0] |= VMM_PTE_SHARED;
    assert(task_futex_key(&first, address, 0) == PAGE_A + 12);
    assert(task_futex_key(&second, address, 0) == PAGE_A + 12);
    assert(task_futex_key(&first, (const int *)(uintptr_t)(BASE + 1), 0) == 0);
}

static void test_ksm_merges_equal_pages_and_keeps_cow(void)
{
    task_file_map_t area = {.vaddr = BASE, .memsz = 2 * PAGE_SIZE, .map_flags = TASK_VMA_ANONYMOUS};
    task_vm_t vm = {.file_maps = &area, .file_map_count = 1, .file_map_capacity = 1};
    uint64_t mode = VMM_PTE_PRESENT | VMM_PTE_USER | VMM_PTE_WRITE;

    first.is_user = 1;
    first.vm = &vm;
    first.pml4_phys = PAGE_SIZE;
    all_tasks_head = &first;
    pages[0] = PAGE_A;
    pages[1] = PAGE_B;
    flags[0] = flags[1] = mode;
    page_a[2] = page_b[2] = 123;
    assert(task_ksm_merge(3) == 1 && shares == 1 && releases == 1);
    assert(pages[0] == PAGE_A && pages[1] == PAGE_A);
    assert(flags[0] == ((mode & ~VMM_PTE_WRITE) | VMM_PTE_COW) && flags[1] == flags[0]);
    assert(!vm.lock.locked && scheduler_depth == 0);
    all_tasks_head = NULL;
    first.vm = NULL;
}

static void test_memory_accounting_distinguishes_live_and_dead_tasks(void)
{
    task_vm_t live = {.user_pages_count = 4};
    task_vm_t dead = {.user_pages_count = 6};
    task_mem_stats_t stats;

    first.vm = &live;
    first.is_user = 1;
    first.pml4_phys = PAGE_SIZE;
    second.vm = &dead;
    second.is_user = 1;
    second.exec_old_pages_count = 2;
    all_tasks_head = &first;
    dead_queue_head = &second;
    task_get_memory_stats_for_pml4(&stats, PAGE_SIZE);
    assert(stats.task_count == 1 && stats.task_struct_bytes == sizeof(first));
    assert(stats.active_user_pages == 4 && stats.current_user_pages == 4 && stats.dead_user_pages == 6);
    assert(stats.active_user_pt_pages == 3 && stats.current_pd_pages == 1);
    assert(stats.dead_exec_old_pages == 2 && stats.exec_cleanup_user_pages == 2);
    all_tasks_head = dead_queue_head = NULL;
    first.vm = second.vm = NULL;
}

int main(void)
{
    RUN(test_task_cwd_is_relative_to_root_and_copied);
    RUN(test_sleep_deadlines_sort_and_remove);
    RUN(test_wait_queue_appends_in_order);
    RUN(test_fpu_state_has_hardware_defaults);
    RUN(test_futex_keys_track_shared_pages_and_offsets);
    RUN(test_ksm_merges_equal_pages_and_keeps_cow);
    RUN(test_memory_accounting_distinguishes_live_and_dead_tasks);
    return 0;
}
