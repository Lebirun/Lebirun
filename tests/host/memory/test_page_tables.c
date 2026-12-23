#include <string.h>

#include <lebirun/kstack.h>
#include <lebirun/mem_map.h>
#include <lebirun/smp.h>

#include "host.h"

enum { ROOT = PAGE_SIZE, PDPT = 2 * PAGE_SIZE, PD = 3 * PAGE_SIZE,
       PT = 4 * PAGE_SIZE, DATA = 5 * PAGE_SIZE, NEW = 6 * PAGE_SIZE,
       ADDRESS = 0x400000, TRACKED_PAGES = 7 };

uint8_t host_temp_pages[TEMP_MAP_PAGES_PER_CPU][PAGE_SIZE];
static uint64_t ram[TRACKED_PAGES][PAGE_SIZE / sizeof(uint64_t)];
static uint64_t views[TEMP_MAP_PAGES_PER_CPU];
uint64_t boot_pml4[512] __attribute__((aligned(4096)));
heap_t kernel_heap;

static uint64_t permissions = VMM_PTE_PRESENT | VMM_PTE_WRITE | VMM_PTE_USER;
static unsigned releases;
static unsigned mappings;
static unsigned frees;

int smp_processor_id(void)
{
    return 0;
}

void smp_tlb_flush_poll(void)
{
    assert(0);
}

int task_pml4_live_elsewhere(uint64_t pml4)
{
    assert(pml4 == ROOT);
    return 0;
}

int smp_tlb_flush_sync(uint64_t pml4)
{
    (void)pml4;
    assert(0);
    return 0;
}

int smp_tlb_flush_all_sync(void)
{
    assert(0);
    return -1;
}

void *__wrap_pt_direct_ptr(uint64_t phys)
{
    assert(phys && phys < TRACKED_PAGES * PAGE_SIZE && phys % PAGE_SIZE == 0);
    return ram[phys / PAGE_SIZE];
}

void temp_map_raw(uint64_t address, uint64_t phys)
{
    size_t index = (address - TEMP_MAP_BASE) / PAGE_SIZE;
    void *page = __wrap_pt_direct_ptr(phys);
    size_t i;

    assert(index < TEMP_MAP_PAGES_PER_CPU && !views[index]);
    for (i = 0; i < TEMP_MAP_PAGES_PER_CPU; i++) assert(views[i] != phys);
    views[index] = phys;
    memcpy(host_temp_pages[index], page, PAGE_SIZE);
}

void temp_unmap_raw(uint64_t address)
{
    size_t index = (address - TEMP_MAP_BASE) / PAGE_SIZE;

    assert(index < TEMP_MAP_PAGES_PER_CPU && views[index]);
    memcpy(__wrap_pt_direct_ptr(views[index]), host_temp_pages[index], PAGE_SIZE);
    views[index] = 0;
}

uint64_t pfa_alloc(void)
{
    return NEW;
}

void *pmm_alloc_page(void)
{
    return (void *)(uintptr_t)NEW;
}

void *pmm_alloc_low_page(void)
{
    return (void *)(uintptr_t)NEW;
}

void pfa_free(uint64_t phys)
{
    assert(phys == NEW);
    frees++;
}

uint64_t pfa_ref_get(uint64_t phys)
{
    assert(phys == DATA);
    return 2;
}

void pfa_cow_release64(uint64_t phys)
{
    assert(phys == DATA);
    releases++;
}

int __wrap_pt_ensure_phys_mapped(uint64_t phys)
{
    (void)phys;
    assert(0);
    return -1;
}

void pmm_zero_page_phys(uint64_t phys)
{
    memset(__wrap_pt_direct_ptr(phys), 0, PAGE_SIZE);
}

void pfa_mark_mapped_file_dirty(uint64_t phys)
{
    assert(phys == NEW);
}

void __wrap_vmm_map_page_pae(uint64_t virt, uint64_t phys, uint64_t flags)
{
    assert(kstack_is_in_region(virt) && phys == NEW);
    assert(flags == (VMM_PTE_PRESENT | VMM_PTE_WRITE | VMM_PTE_NX));
    mappings++;
}

void __wrap_vmm_unmap_page_pae(uint64_t virt)
{
    (void)virt;
    assert(0);
}

static void prepare_tables(void)
{
    memset(ram, 0, sizeof(ram));
    ram[ROOT / PAGE_SIZE][0] = PDPT | permissions;
    ram[PDPT / PAGE_SIZE][0] = PD | permissions;
    ram[PD / PAGE_SIZE][ADDRESS >> 21] = PT | permissions;
    ram[PT / PAGE_SIZE][(ADDRESS >> 12) & 511] = DATA | permissions;
}

static void test_page_walk_respects_parent_permissions_and_huge_offsets(void)
{
    uint64_t next;
    uint64_t mode;

    prepare_tables();
    assert(vmm_get_user_page_in_pml4(ROOT, ADDRESS, 1) == DATA);
    ram[PDPT / PAGE_SIZE][0] &= ~VMM_PTE_WRITE;
    assert(vmm_get_user_page_in_pml4(ROOT, ADDRESS, 1) == 0);
    assert(vmm_get_user_page_in_pml4(ROOT, ADDRESS, 0) == DATA);
    assert(vmm_get_page_and_next(ROOT, ADDRESS + (1ULL << 30), &mode, &next) == 0);
    assert(next == (2ULL << 30) && mode == 0);
    ram[PD / PAGE_SIZE][ADDRESS >> 21] = 0x200000 | permissions | 0x80;
    assert(vmm_get_phys_in_pml4(ROOT, ADDRESS + PAGE_SIZE + 123) == 0x20107b);
    assert(vmm_get_user_page_in_pml4(ROOT, ADDRESS + PAGE_SIZE + 123, 0) == 0x201000);
}

static void test_cow_copies_shared_page_and_releases_old_reference(void)
{
    uint8_t value = 0x66;

    prepare_tables();
    memset(ram[DATA / PAGE_SIZE], 0x5a, PAGE_SIZE);
    assert(vmm_copy_user_page(ROOT, ADDRESS, &value, 1, 0) == 0 && value == 0x5a);
    ram[PT / PAGE_SIZE][0] = DATA | (permissions & ~VMM_PTE_WRITE) | VMM_PTE_COW;
    assert(cow_handle_fault(ADDRESS, ROOT) == 1 && releases == 1);
    assert(vmm_get_user_page_in_pml4(ROOT, ADDRESS, 1) == NEW);
    assert(memcmp(ram[DATA / PAGE_SIZE], ram[NEW / PAGE_SIZE], PAGE_SIZE) == 0);
    value = 0x66;
    assert(vmm_copy_user_page(ROOT, ADDRESS, &value, 1, 1) == 0);
    assert(((uint8_t *)ram[DATA / PAGE_SIZE])[0] == 0x5a);
    assert(((uint8_t *)ram[NEW / PAGE_SIZE])[0] == 0x66);
}

static void test_demand_reservations_track_rounding_and_gaps(void)
{
    kernel_heap.start_addr = HEAP_START;
    kernel_heap.max_addr = HEAP_START + 8 * PAGE_SIZE;
    demand_paging_init();
    assert(demand_reserve_range(HEAP_START + PAGE_SIZE, PAGE_SIZE) == -1);
    assert(demand_reserve_range(HEAP_START, PAGE_SIZE + 1) == 0);
    assert(demand_get_reserved_pages() == 2 && demand_get_committed_pages() == 0);
    demand_mark_committed(HEAP_START + PAGE_SIZE + 1);
    assert(demand_get_committed_pages() == 1);
    assert(demand_count_uncommitted(HEAP_START, HEAP_START + 2 * PAGE_SIZE) == 1);
    assert(demand_reserve_range(HEAP_START + 2 * PAGE_SIZE, 7 * PAGE_SIZE) == -1);
}

static void test_kstack_rolls_back_failed_mapping(void)
{
    uint64_t slots;
    uint64_t pages;

    kstack_init();
    vmm_register_kernel_cr3(ROOT + 7);
    assert(vmm_get_kernel_cr3() == ROOT);
    memset(ram, 0, sizeof(ram));
    assert(!kstack_alloc());
    kstack_memory_stats(&slots, &pages);
    assert(slots == 0 && pages == 0 && mappings == 1 && frees == 1);
    assert(!kstack_alloc());
    kstack_memory_stats(&slots, &pages);
    assert(slots == 0 && pages == 0 && mappings == 2 && frees == 2);
}

int main(void)
{
    RUN(test_page_walk_respects_parent_permissions_and_huge_offsets);
    RUN(test_cow_copies_shared_page_and_releases_old_reference);
    RUN(test_demand_reservations_track_rounding_and_gaps);
    RUN(test_kstack_rolls_back_failed_mapping);
    return 0;
}
