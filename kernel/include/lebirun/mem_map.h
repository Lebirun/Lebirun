#ifndef MEM_MAP_H
#define MEM_MAP_H

#include <stdint.h>
#include <stddef.h>

#define PAGE_SIZE 0x1000UL
#define VMM_HUGE_PAGE_SIZE 0x200000ULL

#define KERNEL_VMA 0xFFFFFFFF80000000ULL

#define TEMP_MAP_BASE          (KERNEL_VMA + 0x38000000ULL)
#define TEMP_MAP_END           (KERNEL_VMA + 0x3C000000ULL)
#define TEMP_MAP_PAGES_PER_CPU 8
int smp_processor_id(void);
#define TEMP_SLOT(n) (TEMP_MAP_BASE + ((uint64_t)smp_processor_id() * TEMP_MAP_PAGES_PER_CPU + (n)) * PAGE_SIZE)

#define PHYSICAL_ADDRESS_LIMIT 0x0010000000000000ULL
#define PFA_SPARSE_CHUNK_FRAMES (PAGE_SIZE * 8)
#define PFA_INLINE_DIRECTORY_ENTRIES 64
#define VMM_PTE_COW 0x200ULL
#define VMM_PTE_NOFREE 0x400ULL
#define VMM_PTE_SHARED 0x800ULL
#define VMM_PTE_PRESENT 0x001ULL
#define VMM_PTE_WRITE 0x002ULL
#define VMM_PTE_USER 0x004ULL
#define VMM_PTE_PWT 0x008ULL
#define VMM_PTE_PCD 0x010ULL
#define VMM_PTE_DIRTY 0x040ULL
#define VMM_PTE_NX 0x8000000000000000ULL

extern uint64_t total_pages_managed;

#define HEAP_START       0xFFFFFFFFC0000000ULL
#define HEAP_INITIAL_SIZE 0x10000
#define HEAP_VIRTUAL_END 0xFFFFFFFFD4000000ULL
#define HEAP_MAGIC 0xDEADBEEF
#define HEAP_MIN_BLOCK 16

#define HEAP_CANARY_HEAD 0xCAFEBABE
#define HEAP_CANARY_TAIL 0xDEADC0DE
#define HEAP_POISON_FREED 0xFE
#define HEAP_POISON_ALLOC 0xCD
#define HEAP_POISON_REDZONE 0xFD

#define KMALLOC_ZERO      0x01
#define KMALLOC_NO_POISON 0x02
#define KMALLOC_SECURE    0x04

typedef struct {
    uint64_t base;
    uint64_t length;
} mem_region_t;

typedef struct heap_block {
    uint64_t size;
    uint64_t alloc_size;
    struct heap_block *next;
    struct heap_block *prev;
    uint32_t magic;
    uint8_t flags;
    uint8_t is_free;
} heap_block_t;

typedef struct {
    uint64_t start_addr;
    uint64_t end_addr;
    uint64_t max_addr;
    heap_block_t *free_list;
    uint64_t total_size;
    uint64_t used_size;
} heap_t;

extern mem_region_t *memory_map;
extern uint64_t num_regions;
extern uint8_t *pfa_bitmap;
extern heap_t kernel_heap;

#define RESERVED_REGION_MULTIBOOT_INFO 1
typedef struct {
    uint64_t start_phys;
    uint64_t end_phys;
} reserved_region_t;
#define RESERVED_REGION_START(region) \
    ((region).start_phys & ~(uint64_t)(PAGE_SIZE - 1))
#define RESERVED_REGION_KIND(region) \
    ((uint32_t)((region).start_phys & (PAGE_SIZE - 1)))
#define RESERVED_REGION_SET(region, start, end, value) do { \
    (region).start_phys = (start) | (uint64_t)(value); \
    (region).end_phys = (end); \
} while (0)
extern reserved_region_t reserved_regions[1];
extern uint64_t num_reserved_regions;

void vmm_map_page(uint64_t virt_addr, uint64_t phys_addr, uint64_t flags);
int vmm_map_huge_page(uint64_t virt_addr, uint64_t phys_addr,
                      uint64_t flags);
void vmm_map_page_early_avail(uint64_t virt_addr, uint64_t phys_addr, uint64_t flags);
void vmm_map_range_alloc(uint64_t virt_addr, uint64_t size, uint64_t flags);

uint64_t vmm_create_pml4(void);
uint64_t vmm_create_vring_pml4(void);
void vmm_free_vring_pml4(uint64_t pml4_phys);
uint64_t vmm_clone_pml4(uint64_t src_pml4_phys, uint64_t *out_user_pages_count, int *out_error);
void vmm_free_pml4(uint64_t pml4_phys);
void vmm_set_cr3(uint64_t pml4_phys);
uint64_t vmm_get_cr3(void);
void vmm_prune_user_range(uint64_t pml4_phys, uint64_t virt_addr, uint64_t size);
void vmm_user_tlb_sync(uint64_t pml4_phys);
uint64_t vmm_count_user_page_tables(uint64_t pml4_phys);
uint64_t vmm_count_present_pages_in_range(uint64_t pml4_phys, uint64_t start, uint64_t end);

void vmm_register_kernel_cr3(uint64_t pml4_phys);
uint64_t vmm_get_kernel_cr3(void);

void init_mem_map(uint64_t mb_magic, uint64_t mb_ptr);
int mem_map_relocate(void);
void *pmm_alloc_page(void);
void *pmm_alloc_pages(uint64_t num);
void *pmm_alloc_low_page(void);
void *pmm_alloc_mapped_page(void);
void *pmm_alloc_early_pages(uint64_t num);
void pfa_init(void);
void pfa_lock_acquire(uint64_t *eflags_out);
void pfa_lock_release(uint64_t eflags);
uint64_t pfa_alloc(void);
uint64_t pfa_alloc_contiguous(uint64_t num_frames);
uint64_t pfa_alloc_contiguous_below(uint64_t num_frames, uint64_t max_phys);
void pfa_free(uint64_t phys_addr);
uint64_t pfa_release_multiboot_range(uint64_t phys_start, uint64_t phys_end);
uint64_t pfa_release_cold_low_memory(uint64_t phys_end);
void pfa_reclaim_kernel_range(uint64_t phys_start, uint64_t phys_end);
void pfa_reclaim_kernel_range_quiet(uint64_t phys_start, uint64_t phys_end);
void pfa_free_contiguous(uint64_t phys_addr, uint64_t num_frames);
uint64_t pfa_count_free(void);
uint64_t pfa_get_total_ram_kb(void);

int pfa_ref_share(uint64_t phys_addr, const char **failure);
uint64_t pfa_file_page(uint64_t inode, uint64_t offset, uint64_t new_phys);
struct vfs_node;
int pfa_file_page_resident(struct vfs_node *node, uint64_t inode, uint64_t offset);
int pfa_writeback_file_range(struct vfs_node *node, uint64_t start, uint64_t end);
void pfa_copy_mapped_file(struct vfs_node *node, uint64_t offset,
                          uint64_t size, uint8_t *buffer, int write);
int pfa_has_mapped_files(void);
void pfa_zero_mapped_file_tail(struct vfs_node *node, uint64_t size);
void pfa_mark_mapped_file_dirty(uint64_t phys);
int pfa_mapped_file_dirty(uint64_t phys);
uint64_t pfa_find_dirty_file_data(struct vfs_node *node, uint64_t start,
                                  uint64_t end);
uint64_t pfa_shared_file_page(struct vfs_node *node, uint64_t offset,
                              uint64_t new_phys);
uint64_t pfa_ref_get(uint64_t phys_addr);
uint64_t pfa_page_mapping_count(uint64_t phys_addr, int *dirty);
void pfa_cow_release64(uint64_t phys_addr);
void pfa_ref_gc(void);
void pfa_collect_file_pages(void);
uint64_t pfa_ref_active_nodes(void);
uint64_t pfa_ref_free_nodes(void);

int cow_handle_fault(uint64_t fault_addr, uint64_t pml4_phys);

uint64_t pfa_get_total_ram_kb(void);
uint64_t pfa_get_usable_ram_kb(void);
uint64_t pfa_get_kernel_used_kb(void);
uint64_t pfa_get_kernel_binary_kb(void);
uint64_t pfa_get_bitmap_kb(void);
uint64_t pfa_get_kernel_reclaimed_pages(void);
void pfa_set_reserved_stats(uint64_t kern_bin_kb, uint64_t bmp_kb);
int heap_init(void);
int heap_allocator_locked(void);
void *kmalloc(size_t size);
void *kmalloc_aligned(size_t size, uint64_t alignment);
void kfree_aligned(void *ptr);
void kfree(void *ptr);
void *krealloc(void *ptr, size_t new_size);
void *krealloc_grow_array(void *array, int capacity, int *new_capacity_out,
                          int init_count, size_t elem_size);
void heap_dump(void);
uint64_t heap_free_space(void);
int is_early_heap_ptr(void *ptr);
void heap_reclaim_unused(void);

void *ksafe_alloc(size_t size, uint64_t flags);
void *kcalloc(size_t nmemb, size_t size);
void ksafe_free(void *ptr);
void kfree_secure(void *ptr);

int heap_check_canaries(void *ptr);
int heap_validate_ptr(void *ptr);

#define SAFE_MUL_SIZE(a, b, result) \
    (((b) != 0 && (a) > SIZE_MAX / (b)) ? 0 : (*(result) = (a) * (b), 1))

#define SAFE_ADD_SIZE(a, b, result) \
    (((a) > SIZE_MAX - (b)) ? 0 : (*(result) = (a) + (b), 1))

uint64_t heap_block_size_for_ptr(void *ptr);
uint64_t heap_get_early_total(void);
uint64_t heap_get_early_used(void);
void heap_verify(void);
void slab_init(void);
int slab_allocator_locked(void);
void *slab_alloc(size_t size);
int slab_free(void *ptr, void *caller);
void *slab_page_alloc(size_t size);
void slab_page_free(void *ptr, size_t size);
int slab_owns(void *ptr);
size_t slab_max_size(void);
size_t slab_alloc_size(void *ptr);
int slab_resize(void *ptr, size_t new_size);
void slab_stats(void);
uint64_t slab_get_total_pages(void);
int slab_flush_stale(void);

int demand_page_fault_handler(uint64_t fault_addr, uint64_t err_code);
void demand_paging_init(void);
uint64_t demand_get_committed_pages(void);
uint64_t demand_get_bitmap_bytes(void);
uint64_t demand_get_bitmap_extension_pages(void);
uint64_t demand_get_reserved_pages(void);
int demand_reserve_range(uint64_t virt_start, uint64_t size);
uint64_t demand_count_uncommitted(uint64_t virt_start, uint64_t virt_end);
int demand_is_reserved(uint64_t virt_addr);
int demand_commit_page(uint64_t virt_addr);
void demand_mark_committed(uint64_t virt_addr);
int demand_decommit_page(uint64_t virt_addr);
int demand_decommit_range(uint64_t virt_start, uint64_t virt_end);

typedef struct demand_decommit_batch {
    uint64_t eflags;
    uint64_t reserved_end;
    int active;
    int changed;
    int result;
} demand_decommit_batch_t;

int demand_decommit_batch_begin(demand_decommit_batch_t *batch);
int demand_decommit_batch_stage(demand_decommit_batch_t *batch,
                                uint64_t virt_start, uint64_t virt_end);
int demand_decommit_batch_flush(demand_decommit_batch_t *batch);
void demand_decommit_batch_finish(demand_decommit_batch_t *batch,
                                  uint64_t virt_start, uint64_t virt_end);
void demand_decommit_batch_end(demand_decommit_batch_t *batch);

void vmm_unmap_page(uint64_t virt_addr);
void vmm_map_temp(uint64_t virt_addr, uint64_t phys_addr, uint64_t flags);
void vmm_unmap_temp(uint64_t virt_addr);
int pt_ensure_phys_mapped(uint64_t phys_addr);
int pt_reclaim_low_identity(void);

int vmm_map_page_in_pml4(uint64_t pml4_phys, uint64_t virt_addr, uint64_t phys_addr, uint64_t flags);
uint64_t vmm_get_phys_in_pml4(uint64_t pml4_phys, uint64_t virt_addr);
uint64_t vmm_get_user_page_in_pml4(uint64_t pml4_phys, uint64_t virt_addr,
                                  int write);
uint64_t vmm_get_flags_in_pml4(uint64_t pml4_phys, uint64_t virt_addr);
uint64_t vmm_get_page_and_next(uint64_t pml4_phys, uint64_t virt_addr,
                               uint64_t *flags, uint64_t *next_address);
uint64_t vmm_get_flags_and_next(uint64_t pml4_phys, uint64_t virt_addr,
                                uint64_t *next_address);
int vmm_protect_page_in_pml4(uint64_t pml4_phys, uint64_t virt_addr,
                             uint64_t flags);
int vmm_protect_range_in_pml4(uint64_t pml4_phys, uint64_t virt_addr,
                              uint64_t size, uint64_t flags);
uint64_t vmm_unmap_page_in_pml4(uint64_t pml4_phys, uint64_t virt_addr);
uint64_t vmm_unmap_page_range_step(uint64_t pml4_phys, uint64_t virt_addr,
                                    uint64_t *flags_out, uint64_t *next_address);
uint64_t vmm_unmap_page_in_pml4_flags(uint64_t pml4_phys, uint64_t virt_addr,
                                    uint64_t *flags_out);
uint64_t vmm_map_range_in_pml4(uint64_t pml4_phys, uint64_t virt_addr, uint64_t size, uint64_t flags);
void vmm_copy_to_pml4(uint64_t pml4_phys, uint64_t dest_virt, const void *src, uint64_t size);
void vmm_read_from_pml4(uint64_t pml4_phys, uint64_t src_virt, void *dest, uint64_t size);
int vmm_access_user_in_pml4(uint64_t pml4_phys, uint64_t addr, void *buf,
                            uint64_t size, int write);
int vmm_cmpxchg_user_int(uint64_t pml4_phys, uint64_t address,
                         int *expected, int replacement);
int vmm_copy_user_page(uint64_t pml4_phys, uint64_t addr, void *buf,
                       uint64_t size, int write);
int vmm_clear_user_page(uint64_t pml4_phys, uint64_t addr, uint64_t size);

void vmm_temp_map_raw(uint64_t temp_virt, uint64_t phys_addr);
void vmm_temp_unmap_raw(uint64_t temp_virt);

uint8_t *pmm_map_page(uint64_t phys, uint64_t *flags);
void pmm_unmap_page(uint8_t *page, uint64_t flags);
void pmm_zero_page_phys(uint64_t phys_addr);
void pmm_copy_to_page_phys(uint64_t phys_addr, uint64_t offset,
                           const void *source, uint64_t size);

#endif
