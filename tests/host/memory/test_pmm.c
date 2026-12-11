#include <lebirun/mem_map.h>

#include "host.h"

extern uint64_t bump_current;
void *pmm_alloc_early_page(void);
uint64_t pfa_init_ram_stats(uint64_t total_kb, uint64_t usable_kb, uint64_t init_free_frames);

static void test_boot_page_allocator_skips_holes(void)
{
    mem_region_t ranges[] = {
        {0x1000, 0x2100},
        {0x7000, 0x3000}
    };

    memory_map = ranges;
    num_regions = sizeof(ranges) / sizeof(*ranges);
    bump_current = 0x1001;
    assert((uintptr_t)pmm_alloc_early_page() == 0x2000);
    assert((uintptr_t)pmm_alloc_early_page() == 0x7000);
    assert((uintptr_t)pmm_alloc_early_page() == 0x8000);
    assert((uintptr_t)pmm_alloc_early_page() == 0x9000);
    assert(pmm_alloc_early_page() == NULL);
    assert(pmm_alloc_early_page() == NULL && bump_current == 0xa000);
    memory_map = NULL;
    num_regions = 0;
}

static void test_reported_initial_physical_memory(void)
{
    assert(pfa_init_ram_stats(16384, 6144, 1024) == 1024);
    assert(pfa_get_total_ram_kb() == 16384);
    assert(pfa_get_usable_ram_kb() == 6144);
    assert(pfa_count_free() == 1024 && pfa_get_kernel_used_kb() == 0);
    assert(pfa_init_ram_stats(4096, 2048, 0) == 0);
    assert(pfa_count_free() == 0 && pfa_get_kernel_used_kb() == 0);
}

int main(void)
{
    RUN(test_boot_page_allocator_skips_holes);
    RUN(test_reported_initial_physical_memory);
    return 0;
}
