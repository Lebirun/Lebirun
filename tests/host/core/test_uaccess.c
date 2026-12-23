#include <string.h>

#include <lebirun/mem_map.h>
#include <lebirun/task.h>
#include <lebirun/uaccess.h>

#include "host.h"

enum { USER_BASE = 0x400000, USER_PAGES = 2 };

static uint8_t bytes[USER_PAGES * PAGE_SIZE];
static uint64_t page_flags[USER_PAGES];
static unsigned copies;
static unsigned faults;
static unsigned locks;
static task_vm_t vm = {.protnone = 1};
static task_t user = {.is_user = 1, .pml4_phys = PAGE_SIZE, .vm = &vm};
int smap_enabled;

task_t *task_current(void)
{
    return &user;
}

void task_vm_lock(task_t *task)
{
    assert(task == &user && locks == 0);
    locks++;
}

void task_vm_unlock(task_t *task)
{
    assert(task == &user && locks == 1);
    locks--;
}

uint64_t vmm_get_flags_in_pml4(uint64_t pml4, uint64_t addr)
{
    assert(pml4 == user.pml4_phys && addr >= USER_BASE && addr < USER_BASE + sizeof(bytes));
    return page_flags[(addr - USER_BASE) / PAGE_SIZE];
}

int vmm_copy_user_page(uint64_t pml4, uint64_t addr, void *buffer,
                       uint64_t size, int write)
{
    uint64_t flags = vmm_get_flags_in_pml4(pml4, addr);
    uint8_t *page = bytes + (addr - USER_BASE);

    assert(size <= PAGE_SIZE - addr % PAGE_SIZE);
    copies++;
    if (!(flags & VMM_PTE_PRESENT) || !(flags & VMM_PTE_USER)) return -1;
    if (write && !(flags & VMM_PTE_WRITE)) return -1;
    if (write) memcpy(page, buffer, size);
    else memcpy(buffer, page, size);
    return 0;
}

int vmm_clear_user_page(uint64_t pml4, uint64_t addr, uint64_t size)
{
    uint64_t flags = vmm_get_flags_in_pml4(pml4, addr);

    assert(size <= PAGE_SIZE - addr % PAGE_SIZE);
    if (!(flags & VMM_PTE_PRESENT) || !(flags & VMM_PTE_USER) || !(flags & VMM_PTE_WRITE)) return -1;
    memset(bytes + (addr - USER_BASE), 0, size);
    return 0;
}

int task_handle_file_page_fault(task_t *task, uint64_t addr)
{
    assert(task == &user && locks == 1);
    (void)addr;
    return 0;
}

int task_handle_anon_page_fault(task_t *task, uint64_t addr, int write)
{
    assert(task == &user && locks == 1 && addr == USER_BASE + PAGE_SIZE);
    faults++;
    page_flags[1] = VMM_PTE_PRESENT | VMM_PTE_USER | (write ? VMM_PTE_WRITE : 0);
    return 1;
}

int task_map_stack_fault(task_t *task, uint64_t addr, uint64_t page)
{
    (void)task;
    (void)addr;
    (void)page;
    assert(0);
    return 0;
}

int cow_handle_fault(uint64_t addr, uint64_t pml4)
{
    (void)addr;
    (void)pml4;
    assert(0);
    return 0;
}

int task_handle_file_write_fault(task_t *task, uint64_t addr)
{
    assert(task == &user && locks == 1);
    (void)addr;
    return 0;
}

static void test_user_copy_splits_at_page_boundary(void)
{
    const char input[] = "copy";
    const size_t start = PAGE_SIZE - 2;
    void *user_ptr = (void *)(uintptr_t)(USER_BASE + start);
    char output[sizeof(input)];

    page_flags[0] = page_flags[1] = VMM_PTE_PRESENT | VMM_PTE_USER | VMM_PTE_WRITE;
    copies = 0;
    assert(copy_to_user(user_ptr, input, sizeof(input)) == 0 && copies == 2);
    assert(memcmp(bytes + start, input, sizeof(input)) == 0);
    assert(copy_from_user(output, user_ptr, sizeof(output)) == 0 && copies == 4);
    assert(memcmp(output, input, sizeof(output)) == 0);
    assert(clear_user(user_ptr, sizeof(input)) == 0);
    assert(memcmp(bytes + start, (char[sizeof(input)]){0}, sizeof(input)) == 0);
}

static void test_nofault_copy_and_page_fault_retry(void)
{
    const char *user_ptr = (const char *)(uintptr_t)(USER_BASE + PAGE_SIZE);
    char output = 0;

    bytes[PAGE_SIZE] = 'x';
    page_flags[1] = 0;
    faults = 0;
    assert(copy_from_user_nofault(&output, user_ptr, 1) == -1);
    assert(output == 0 && faults == 0 && page_flags[1] == 0);
    assert(copy_from_user(&output, user_ptr, 1) == 0 && output == 'x');
    assert(faults == 1 && locks == 0);
    assert(copy_to_user((void *)user_ptr, "y", 1) == -1);
    assert(bytes[PAGE_SIZE] == 'x' && locks == 0);
}

static void test_user_strings_span_pages(void)
{
    const size_t start = PAGE_SIZE - 3;
    const char *user_ptr = (const char *)(uintptr_t)(USER_BASE + start);
    const char input[] = "across pages";
    char output[sizeof(input)];
    size_t length;
    char *copy;

    page_flags[0] = page_flags[1] = VMM_PTE_PRESENT | VMM_PTE_USER;
    memcpy(bytes + start, input, sizeof(input));
    assert(strnlen_user(user_ptr, sizeof(input) - 1, &length) == -1);
    assert(strnlen_user(user_ptr, sizeof(input), &length) == 0 && length == sizeof(input) - 1);
    assert(copy_string_from_user(output, user_ptr, sizeof(output)) == 0);
    assert(strcmp(output, input) == 0);
    copy = copy_string_from_user_alloc_len(user_ptr, &length);
    assert(copy && length == sizeof(input) - 1 && strcmp(copy, input) == 0);
    kfree(copy);
}

int main(void)
{
    RUN(test_user_copy_splits_at_page_boundary);
    RUN(test_nofault_copy_and_page_fault_retry);
    RUN(test_user_strings_span_pages);
    return 0;
}
