#include <lebirun/mem_map.h>
#include <string.h>

#include "host.h"

enum { PHYSICAL_FRAMES = 16 };

unsigned char host_phys_memory[PHYSICAL_FRAMES * PAGE_SIZE]
    __attribute__((aligned(PAGE_SIZE)));
int scheduler_initialized;
reserved_region_t reserved_regions[1];
uint64_t num_reserved_regions;

extern uint64_t bump_current;
extern uint64_t kernel_reserved_frames;
void *pmm_alloc_early_page(void);
void pfa_init_internal_setup(uint64_t directory_entries, uint64_t bitmap_entries,
                             uint64_t total_pages, uint64_t extension_phys,
                             uint64_t extension_pages);
uint64_t pfa_init_ram_stats(uint64_t total_kb, uint64_t usable_kb, uint64_t init_free_frames);

int pt_direct_map_ok(uint64_t phys)
{
    return phys < sizeof(host_phys_memory);
}

void smp_tlb_flush_poll(void)
{
    assert(0);
}

void task_memory_pressure_request(void)
{
    assert(0);
}

static void test_shared_frame_lifetime(void)
{
    mem_region_t range = {PAGE_SIZE, sizeof(host_phys_memory) - PAGE_SIZE};
    uint64_t original;
    uint64_t replacement;
    uint64_t free_pages;
    const char *failure;

    memory_map = &range;
    num_regions = 1;
    pfa_init_internal_setup(1, PHYSICAL_FRAMES, PHYSICAL_FRAMES, 0, 0);
    kernel_reserved_frames = 1;
    pfa_init_ram_stats(64, 60, PHYSICAL_FRAMES - 1);
    original = pfa_alloc();
    assert(original != 0);
    free_pages = pfa_count_free();
    assert(pfa_ref_share(original, &failure) == 0 && failure == NULL);
    assert(pfa_ref_share(original, &failure) == 0 && failure == NULL);
    assert(pfa_ref_get(original) == 3);

    replacement = pfa_alloc();
    assert(replacement != 0 && replacement != original);
    pfa_cow_release64(original);
    pfa_cow_release64(original);
    assert(pfa_ref_get(original) == 1);
    assert(pfa_count_free() == free_pages - 1);

    assert(pfa_ref_share(original, &failure) == 0 && failure == NULL);
    pfa_cow_release64(original);
    pfa_cow_release64(original);
    assert(pfa_ref_get(original) == 0 && pfa_count_free() == free_pages);
    assert(pfa_ref_share(original, &failure) == -1);
    assert(failure && strcmp(failure, "mapped frame marked free") == 0);
    assert(pfa_alloc() == original);
    pfa_free(original);
    pfa_free(replacement);
    memory_map = NULL;
    num_regions = 0;
}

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
    RUN(test_shared_frame_lifetime);
    return 0;
}
