#include <lebirun/mem_map.h>
#include <lebirun/common.h>
#include <lebirun/smp.h>
#include <lebirun/pit.h>
#include <lebirun/vring.h>
#include <lebirun/vfs.h>
#include <string.h>
#include <errno.h>

extern uint64_t total_pages_managed;
extern uint64_t kernel_reserved_frames;
extern int scheduler_initialized;
extern void task_memory_pressure_request(void);
extern int pt_direct_map_ok(uint64_t phys_addr);
extern void *pt_direct_ptr(uint64_t phys_addr);

uint8_t *pfa_bitmap = 0;
static uint32_t pfa_inline_directory[PFA_INLINE_DIRECTORY_ENTRIES];
static uint32_t *pfa_directory_extension = NULL;
static uint64_t pfa_directory_entries = 0;
static uint64_t bitmap_entries_used = 0;
static uint64_t bitmap_leaf_pages = 0;

static volatile int pfa_lock = 0;

static uint64_t last_alloc_hint = 0;

static volatile uint64_t pfa_cached_free = 0;
static uint64_t kernel_reclaimed_pages = 0;

#define REFHT_MIN_BITS 6
#define REFHT_MAX_REF ((1ULL << 24) - 1)
#define FILE_PAGE_MIN_CAPACITY 16

typedef struct refht_node {
    struct refht_node *next;
    uint64_t page_idx : 40;
    uint64_t refcount : 24;
} refht_node_t;

typedef struct file_page {
    uint64_t inode;
    uint64_t offset;
    uint64_t phys;
    struct file_page *file_next;
    struct file_page *phys_next;
} file_page_t;

typedef struct {
    file_page_t *file;
    file_page_t *phys;
} file_page_bucket_t;

static file_page_bucket_t *file_page_table;
static file_page_t *file_page_retired;
static size_t file_page_capacity;
static size_t file_page_count;
static size_t mapped_file_pages;

static refht_node_t **refht_buckets;
static int refht_bits;
static refht_node_t *refht_deferred_free;
static uint64_t refht_active_node_count = 0;
static uint64_t refht_deferred_free_count = 0;
static volatile int refht_lock_val = 0;

static int low_exhausted = 0;
static uint64_t low_page_limit = 0x00400000;
static uint64_t cold_low_start_frame = 0;
static uint64_t cold_low_end_frame = 0;
static uint64_t kernel_reclaim_lo = 0;
static uint64_t kernel_reclaim_hi = 0;

extern mem_region_t *memory_map;
extern uint64_t num_regions;
extern uint64_t bump_current;
extern uint64_t low_bump;

extern void temp_map_raw(uint64_t temp_virt, uint64_t phys_addr);
extern void temp_unmap_raw(uint64_t temp_virt);

bool test_bit(uint64_t frame_idx);

typedef uint64_t __attribute__((may_alias)) pfa_word_t;

void pfa_lock_acquire(uint64_t *eflags_out) {
    __asm__ volatile ("pushf; pop %0" : "=r"(*eflags_out));
    __asm__ volatile ("cli");
    while (__sync_lock_test_and_set(&pfa_lock, 1)) {
        do {
            smp_tlb_flush_poll();
            __asm__ volatile ("pause" ::: "memory");
        } while (pfa_lock);
    }
}

void pfa_lock_release(uint64_t eflags) {
    __sync_lock_release(&pfa_lock);
    if (eflags & (1 << 9)) __asm__ volatile ("sti");
}

void *pmm_alloc_early_page(void) {
    uint64_t addr;
    uint64_t i;
    uint64_t rend;

    bump_current = (bump_current + 0xFFF) & ~0xFFFULL;
    for (i = 0; i < num_regions; i++) {
        rend = memory_map[i].base + memory_map[i].length;
        if (bump_current < memory_map[i].base) bump_current = memory_map[i].base;
        if (bump_current >= rend) continue;
        if (bump_current + PAGE_SIZE > rend) continue;
        addr = bump_current;
        bump_current += PAGE_SIZE;
        return (void *)addr;
    }
    return NULL;
}

void *pmm_alloc_early_pages(uint64_t num) {
    uint64_t addr;
    uint64_t i;
    uint64_t rend;
    uint64_t bytes;

    if (num == 0) return NULL;
    if (pfa_bitmap) return (void *)pfa_alloc_contiguous(num);
    bytes = num * PAGE_SIZE;
    bump_current = (bump_current + 0xFFF) & ~0xFFFULL;
    for (i = 0; i < num_regions; i++) {
        rend = memory_map[i].base + memory_map[i].length;
        if (bump_current < memory_map[i].base) bump_current = memory_map[i].base;
        if (bump_current >= rend) continue;
        if (bump_current + bytes > rend) continue;
        addr = bump_current;
        bump_current += bytes;
        return (void *)addr;
    }
    return NULL;
}

static int frame_is_usable(uint64_t frame_idx) {
    uint64_t phys;
    uint64_t region_start;
    uint64_t region_end;
    uint64_t i;

    phys = frame_idx * PAGE_SIZE;
    for (i = 0; i < num_regions; i++) {
        region_start = memory_map[i].base;
        region_end = region_start + memory_map[i].length;
        if (phys >= region_start && phys + PAGE_SIZE <= region_end) return 1;
    }
    return 0;
}

static int frame_is_reserved(uint64_t frame_idx) {
    uint64_t phys;
    uint64_t i;

    phys = frame_idx * PAGE_SIZE;
    for (i = 0; i < num_reserved_regions; i++) {
        if (phys >= RESERVED_REGION_START(reserved_regions[i]) &&
            phys < reserved_regions[i].end_phys) return 1;
    }
    return 0;
}

static uint32_t bitmap_directory_get(uint64_t chunk) {
    if (chunk >= pfa_directory_entries) return 0;
    if (chunk < PFA_INLINE_DIRECTORY_ENTRIES)
        return pfa_inline_directory[chunk];
    if (!pfa_directory_extension) return 0;
    return pfa_directory_extension[chunk - PFA_INLINE_DIRECTORY_ENTRIES];
}

static void bitmap_directory_set(uint64_t chunk, uint32_t frame) {
    if (chunk >= pfa_directory_entries) return;
    if (chunk < PFA_INLINE_DIRECTORY_ENTRIES) {
        pfa_inline_directory[chunk] = frame;
        return;
    }
    if (!pfa_directory_extension) return;
    pfa_directory_extension[chunk - PFA_INLINE_DIRECTORY_ENTRIES] = frame;
}

static uint8_t *bitmap_get_leaf(uint64_t frame_idx) {
    uint64_t chunk;
    uint32_t leaf_frame;

    if (!pfa_bitmap || frame_idx >= bitmap_entries_used) return NULL;
    chunk = frame_idx / PFA_SPARSE_CHUNK_FRAMES;
    leaf_frame = bitmap_directory_get(chunk);
    if (leaf_frame == 0) return NULL;
    return (uint8_t *)((uint64_t)leaf_frame * PAGE_SIZE + KERNEL_VMA);
}

static bool bitmap_test_raw(uint64_t frame_idx) {
    uint64_t bit_idx;
    uint8_t *leaf;

    leaf = bitmap_get_leaf(frame_idx);
    if (!leaf) return false;
    bit_idx = frame_idx % PFA_SPARSE_CHUNK_FRAMES;
    return (leaf[bit_idx / 8] & (1u << (bit_idx % 8))) != 0;
}

static int bitmap_leaf_candidate(uint64_t chunk, uint64_t exclude_start,
                                 uint64_t exclude_end, uint64_t *frame_out) {
    uint64_t start;
    uint64_t end;
    uint64_t frame;

    start = kernel_reserved_frames;
    end = 0x40000000ULL / PAGE_SIZE;
    if (end > bitmap_entries_used) end = bitmap_entries_used;
    for (frame = start; frame < end; frame++) {
        if (frame >= exclude_start && frame < exclude_end) continue;
        if (!frame_is_usable(frame) || frame_is_reserved(frame)) continue;
        if (frame / PFA_SPARSE_CHUNK_FRAMES != chunk && !bitmap_get_leaf(frame))
            continue;
        if (bitmap_test_raw(frame)) continue;
        if (!pt_direct_map_ok(frame * PAGE_SIZE)) continue;
        *frame_out = frame;
        return 0;
    }
    return -1;
}

static int bitmap_ensure_leaf(uint64_t frame_idx, uint64_t exclude_start,
                              uint64_t exclude_end) {
    uint64_t chunk;
    uint64_t leaf_frame;
    uint64_t leaf_phys;
    uint64_t leaf_bit;
    uint8_t *storage_leaf;
    uint8_t *leaf;

    if (!pfa_bitmap || frame_idx >= bitmap_entries_used) return -1;
    chunk = frame_idx / PFA_SPARSE_CHUNK_FRAMES;
    if (bitmap_directory_get(chunk) != 0) return 0;
    if (bitmap_leaf_candidate(chunk, exclude_start, exclude_end,
                              &leaf_frame) != 0)
        return -1;
    leaf_phys = leaf_frame * PAGE_SIZE;
    leaf = (uint8_t *)(leaf_phys + KERNEL_VMA);
    memset(leaf, 0, PAGE_SIZE);
    bitmap_directory_set(chunk, (uint32_t)leaf_frame);
    leaf_bit = leaf_frame % PFA_SPARSE_CHUNK_FRAMES;
    storage_leaf = bitmap_get_leaf(leaf_frame);
    if (!storage_leaf) {
        bitmap_directory_set(chunk, 0);
        return -1;
    }
    storage_leaf[leaf_bit / 8] |= (uint8_t)(1u << (leaf_bit % 8));
    bitmap_leaf_pages++;
    if (pfa_cached_free != 0) __sync_fetch_and_sub(&pfa_cached_free, 1);
    return 0;
}

static int bitmap_prepare_range(uint64_t start, uint64_t count) {
    uint64_t frame;
    uint64_t end;
    uint64_t chunk_end;

    if (count == 0 || start > UINT64_MAX - count) return -1;
    end = start + count;
    frame = start;
    while (frame < end) {
        if (bitmap_ensure_leaf(frame, start, end) != 0) return -1;
        chunk_end = ((frame / PFA_SPARSE_CHUNK_FRAMES) + 1) *
                    PFA_SPARSE_CHUNK_FRAMES;
        frame = chunk_end < end ? chunk_end : end;
    }
    return 0;
}

void set_bit(uint64_t frame_idx) {
    uint64_t bit_idx;
    uint8_t *leaf;

    if (frame_idx >= bitmap_entries_used) return;
    if (bitmap_ensure_leaf(frame_idx, frame_idx, frame_idx + 1) != 0) return;
    leaf = bitmap_get_leaf(frame_idx);
    if (!leaf) return;
    bit_idx = frame_idx % PFA_SPARSE_CHUNK_FRAMES;
    leaf[bit_idx / 8] |= (uint8_t)(1u << (bit_idx % 8));
}

void clear_bit(uint64_t frame_idx) {
    uint64_t bit_idx;
    uint8_t *leaf;

    leaf = bitmap_get_leaf(frame_idx);
    if (!leaf) return;
    bit_idx = frame_idx % PFA_SPARSE_CHUNK_FRAMES;
    leaf[bit_idx / 8] &= (uint8_t)~(1u << (bit_idx % 8));
}

bool test_bit(uint64_t frame_idx) {
    if (frame_idx >= bitmap_entries_used) return true;
    if (!frame_is_usable(frame_idx)) return true;
    return bitmap_test_raw(frame_idx);
}

static uint64_t leaf_find_free(const uint8_t *leaf, uint64_t from,
                               uint64_t to) {
    const pfa_word_t *words;
    uint64_t base;
    uint64_t bit;
    uint64_t end;
    uint64_t w;

    words = (const pfa_word_t *)leaf;
    base = from - from % PFA_SPARSE_CHUNK_FRAMES;
    bit = from - base;
    end = to - base;
    while (bit < end) {
        w = ~words[bit / 64] & (~0ULL << (bit % 64));
        if (w) {
            bit = (bit & ~63ULL) + (uint64_t)__builtin_ctzll(w);
            return bit < end ? base + bit : to;
        }
        bit = (bit | 63) + 1;
    }
    return to;
}

static uint64_t frame_usable_span(uint64_t frame, uint64_t to,
                                  uint64_t *end_out) {
    uint64_t next;
    uint64_t start;
    uint64_t end;
    uint64_t i;

    next = to;
    for (i = 0; i < num_regions; i++) {
        start = (memory_map[i].base + PAGE_SIZE - 1) / PAGE_SIZE;
        end = (memory_map[i].base + memory_map[i].length) / PAGE_SIZE;
        if (frame >= start && frame < end) {
            *end_out = end;
            return frame;
        }
        if (start > frame && start < next) next = start;
    }
    return next;
}

static uint64_t find_free_frames_bitmap(uint64_t from, uint64_t to,
                                        uint64_t num) {
    uint64_t frame_idx;
    uint64_t frame_end;
    uint64_t region_idx;
    uint64_t region_start;
    uint64_t region_end;
    uint64_t region_phys_end;
    uint64_t chunk_end;
    uint64_t next;
    uint64_t j;
    uint64_t run;
    uint64_t run_start;
    uint8_t *leaf;

    if (to <= from || num == 0) return 0;
    if (num != 1) {
        run = 0;
        run_start = from;
        region_end = from;
        frame_idx = from;
        while (frame_idx < to) {
            if (frame_idx >= region_end) {
                next = frame_usable_span(frame_idx, to, &region_end);
                if (next != frame_idx) {
                    run = 0;
                    frame_idx = next;
                    continue;
                }
            }
            if (frame_idx >= bitmap_entries_used) return 0;
            chunk_end = frame_idx - frame_idx % PFA_SPARSE_CHUNK_FRAMES +
                        PFA_SPARSE_CHUNK_FRAMES;
            if (chunk_end > region_end) chunk_end = region_end;
            if (chunk_end > to) chunk_end = to;
            if (chunk_end > bitmap_entries_used) chunk_end = bitmap_entries_used;
            leaf = bitmap_get_leaf(frame_idx);
            if (leaf && bitmap_test_raw(frame_idx)) {
                run = 0;
                frame_idx = leaf_find_free(leaf, frame_idx, chunk_end);
                continue;
            }
            if (run == 0) run_start = frame_idx;
            next = leaf ? 1 : chunk_end - frame_idx;
            if (next > num - run) next = num - run;
            run += next;
            frame_idx += next;
            if (run < num) continue;
            if (bitmap_prepare_range(run_start, num) != 0) return 0;
            for (j = 0; j < num; j++) set_bit(run_start + j);
            last_alloc_hint = run_start + num;
            __sync_fetch_and_sub(&pfa_cached_free, num);
            return run_start * PAGE_SIZE;
        }
        return 0;
    }
    for (region_idx = 0; region_idx < num_regions; region_idx++) {
        region_start = memory_map[region_idx].base / PAGE_SIZE;
        if (memory_map[region_idx].base & (PAGE_SIZE - 1)) region_start++;
        if (memory_map[region_idx].length >
            UINT64_MAX - memory_map[region_idx].base)
            region_phys_end = UINT64_MAX;
        else
            region_phys_end = memory_map[region_idx].base +
                              memory_map[region_idx].length;
        region_end = region_phys_end / PAGE_SIZE;
        frame_idx = region_start > from ? region_start : from;
        frame_end = region_end < to ? region_end : to;
        if (frame_end <= frame_idx) continue;
        while (frame_idx < frame_end) {
            chunk_end = frame_idx + (PFA_SPARSE_CHUNK_FRAMES -
                                     frame_idx % PFA_SPARSE_CHUNK_FRAMES);
            if (chunk_end > frame_end) chunk_end = frame_end;
            leaf = bitmap_get_leaf(frame_idx);
            if (!leaf) {
                run_start = frame_idx;
            } else {
                run_start = leaf_find_free(leaf, frame_idx, chunk_end);
                if (run_start >= chunk_end) {
                    frame_idx = chunk_end;
                    continue;
                }
            }
            if (bitmap_prepare_range(run_start, 1) != 0) return 0;
            set_bit(run_start);
            last_alloc_hint = run_start + 1;
            __sync_fetch_and_sub(&pfa_cached_free, 1);
            return run_start * PAGE_SIZE;
        }
    }
    return 0;
}

static uint64_t find_free_frames_range(uint64_t from, uint64_t to, uint64_t num) {
    if (to <= from || num == 0) return 0;
    return find_free_frames_bitmap(from, to, num);
}

static uint64_t find_free_frames(uint64_t num) {
    uint64_t start;
    uint64_t eflags;
    uint64_t result;
    uint64_t limit;

    if (num == 0) return 0;

    pfa_lock_acquire(&eflags);

    limit = total_pages_managed;

    start = last_alloc_hint;
    if (start < kernel_reserved_frames) start = kernel_reserved_frames;
    if (start >= limit) start = kernel_reserved_frames;

    result = find_free_frames_range(start, limit, num);
    if (!result && start > kernel_reserved_frames) {
        result = find_free_frames_range(kernel_reserved_frames, start, num);
    }
    if (!result && cold_low_end_frame > cold_low_start_frame) {
        result = find_free_frames_range(cold_low_start_frame,
                                        cold_low_end_frame, num);
    }
    if (!result && kernel_reclaim_hi > kernel_reclaim_lo) {
        result = find_free_frames_range(kernel_reclaim_lo,
                                        kernel_reclaim_hi, num);
    }

    pfa_lock_release(eflags);
    return result;
}

uint64_t pfa_alloc(void) {
    uint64_t result;

    result = find_free_frames(1);
    if (!result && scheduler_initialized) task_memory_pressure_request();
    return result;
}

static void refht_lock_acquire(uint64_t *eflags_out);
static void refht_lock_release(uint64_t eflags);
static int refht_release_locked(uint64_t phys_addr);

void pfa_free(uint64_t phys_addr) {
    uint64_t idx;
    uint64_t eflags;
    uint64_t ref_flags;

    if (!phys_addr || phys_addr % PAGE_SIZE != 0) {
        return;
    }

    idx = phys_addr / PAGE_SIZE;
    if (idx >= (uint64_t)total_pages_managed) {
        return;
    }
    if (idx < kernel_reserved_frames &&
        (idx < cold_low_start_frame || idx >= cold_low_end_frame) &&
        (idx < kernel_reclaim_lo || idx >= kernel_reclaim_hi)) {
        return;
    }
    if (!frame_is_usable(idx) || frame_is_reserved(idx)) return;

    refht_lock_acquire(&ref_flags);
    if (refht_release_locked(phys_addr)) {
        pfa_lock_acquire(&eflags);
        if (test_bit(idx)) {
            clear_bit(idx);
            __sync_fetch_and_add(&pfa_cached_free, 1);
            if (idx < last_alloc_hint) last_alloc_hint = idx;
        }
        pfa_lock_release(eflags);
    }
    refht_lock_release(ref_flags);
}

uint64_t KERNEL_INIT pfa_release_multiboot_range(uint64_t phys_start,
                                                 uint64_t phys_end) {
    uint64_t start_frame;
    uint64_t end_frame;
    uint64_t frame;
    uint64_t region;
    uint64_t freed;
    uint64_t eflags;
    uint64_t i;

    if ((phys_start & (PAGE_SIZE - 1)) != 0) return 0;
    if ((phys_end & (PAGE_SIZE - 1)) != 0) return 0;
    if (phys_end <= phys_start) return 0;

    region = num_reserved_regions;
    for (i = 0; i < num_reserved_regions; i++) {
        if (RESERVED_REGION_KIND(reserved_regions[i]) !=
            RESERVED_REGION_MULTIBOOT_INFO)
            continue;
        if (RESERVED_REGION_START(reserved_regions[i]) == phys_start &&
            reserved_regions[i].end_phys == phys_end) {
            region = i;
            break;
        }
    }
    if (region == num_reserved_regions) return 0;

    start_frame = phys_start / PAGE_SIZE;
    end_frame = phys_end / PAGE_SIZE;
    if (end_frame > total_pages_managed) return 0;
    for (frame = start_frame; frame < end_frame; frame++) {
        if (!frame_is_usable(frame)) return 0;
    }

    freed = 0;
    pfa_lock_acquire(&eflags);
    for (frame = start_frame; frame < end_frame; frame++) {
        if (bitmap_test_raw(frame)) {
            clear_bit(frame);
            freed++;
        }
    }
    reserved_regions[0].start_phys = 0;
    reserved_regions[0].end_phys = 0;
    num_reserved_regions = 0;
    if (freed != 0) {
        __sync_fetch_and_add(&pfa_cached_free, freed);
        if (start_frame < last_alloc_hint) last_alloc_hint = start_frame;
    }
    pfa_lock_release(eflags);
    return freed;
}

uint64_t KERNEL_INIT pfa_release_cold_low_memory(uint64_t phys_end) {
    uint64_t start_frame;
    uint64_t end_frame;
    uint64_t frame;
    uint64_t freed;
    uint64_t eflags;

    if ((phys_end & (PAGE_SIZE - 1)) != 0) return 0;
    start_frame = 1;
    end_frame = phys_end / PAGE_SIZE;
    if (end_frame > kernel_reserved_frames)
        end_frame = kernel_reserved_frames;
    if (end_frame <= start_frame) return 0;

    freed = 0;
    pfa_lock_acquire(&eflags);
    for (frame = start_frame; frame < end_frame; frame++) {
        if (!frame_is_usable(frame) || frame_is_reserved(frame)) continue;
        if (bitmap_test_raw(frame)) {
            clear_bit(frame);
            freed++;
        }
    }
    cold_low_start_frame = start_frame;
    cold_low_end_frame = end_frame;
    if (freed != 0) {
        __sync_fetch_and_add(&pfa_cached_free, freed);
        kernel_reclaimed_pages += freed;
    }
    pfa_lock_release(eflags);
    return freed;
}

static void pfa_reclaim_kernel_range_internal(uint64_t phys_start,
                                              uint64_t phys_end,
                                              int report) {
    uint64_t eflags;
    uint64_t start_frame;
    uint64_t end_frame;
    uint64_t f;
    uint64_t count;
    uint64_t us;
    uint32_t secs;
    uint32_t frac;

    phys_start = (phys_start + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    phys_end = phys_end & ~(PAGE_SIZE - 1);
    if (phys_end <= phys_start) return;

    start_frame = phys_start / PAGE_SIZE;
    end_frame = phys_end / PAGE_SIZE;
    count = 0;

    pfa_lock_acquire(&eflags);
    for (f = start_frame; f < end_frame && f < total_pages_managed; f++) {
        if (test_bit(f)) {
            clear_bit(f);
            count++;
            if (f < kernel_reserved_frames) {
                if (kernel_reclaim_hi == 0 || f < kernel_reclaim_lo)
                    kernel_reclaim_lo = f;
                if (f >= kernel_reclaim_hi) kernel_reclaim_hi = f + 1;
            }
        }
    }
    __sync_fetch_and_add(&pfa_cached_free, count);
    kernel_reclaimed_pages += count;
    pfa_lock_release(eflags);

    if (report) {
        us = pit_get_uptime_us();
        secs = (uint32_t)(us / 1000000);
        frac = (uint32_t)(us % 1000000);
        klog_printf(0,
                    "[%5u.%06u] PFA: Reclaimed %u kernel pages (%u KB) from 0x%08X-0x%08X\n",
                    secs, frac, count, count * 4, phys_start, phys_end);
    }
}

void pfa_reclaim_kernel_range(uint64_t phys_start, uint64_t phys_end) {
    pfa_reclaim_kernel_range_internal(phys_start, phys_end, 1);
}

void pfa_reclaim_kernel_range_quiet(uint64_t phys_start, uint64_t phys_end) {
    pfa_reclaim_kernel_range_internal(phys_start, phys_end, 0);
}

static uint64_t find_direct_frames(uint64_t end, uint64_t num) {
    uint64_t start;
    uint64_t result;
    uint64_t saved_hint;
    uint64_t bad;
    uint64_t i;

    if (end > 0x40000000ULL / PAGE_SIZE) end = 0x40000000ULL / PAGE_SIZE;
    if (end > total_pages_managed) end = total_pages_managed;
    saved_hint = last_alloc_hint;
    start = kernel_reserved_frames;
    result = 0;
    while (start < end) {
        result = find_free_frames_range(start, end, num);
        if (!result) break;
        for (bad = 0; bad < num &&
             pt_direct_map_ok(result + bad * PAGE_SIZE); bad++) ;
        if (bad == num) break;
        for (i = 0; i < num; i++) clear_bit(result / PAGE_SIZE + i);
        __sync_fetch_and_add(&pfa_cached_free, num);
        start = result / PAGE_SIZE + bad + 1;
        result = 0;
    }
    last_alloc_hint = saved_hint;
    return result;
}

uint64_t pfa_alloc_contiguous(uint64_t num_frames) {
    return pfa_alloc_contiguous_below(num_frames, 0x40000000ULL);
}

uint64_t pfa_alloc_contiguous_below(uint64_t num_frames, uint64_t max_phys) {
    uint64_t result;
    uint64_t eflags;

    if (num_frames == 0 || max_phys == 0) return 0;
    pfa_lock_acquire(&eflags);
    result = find_direct_frames(max_phys / PAGE_SIZE, num_frames);
    pfa_lock_release(eflags);
    if (!result && scheduler_initialized) task_memory_pressure_request();
    return result;
}

void pfa_free_contiguous(uint64_t phys_addr, uint64_t num_frames) {
    uint64_t eflags;
    uint64_t i;
    uint64_t idx;
    uint64_t start_idx;
    uint64_t freed;
    
    if (phys_addr % PAGE_SIZE != 0 || num_frames == 0) return;
    start_idx = phys_addr / PAGE_SIZE;
    freed = 0;
    
    pfa_lock_acquire(&eflags);
    for (i = 0; i < num_frames; i++) {
        idx = start_idx + i;
        if (idx >= total_pages_managed) break;
        if (idx < kernel_reserved_frames &&
            (idx < cold_low_start_frame || idx >= cold_low_end_frame))
            continue;
        if (!frame_is_usable(idx) || frame_is_reserved(idx)) continue;
        if (test_bit(idx)) {
            clear_bit(idx);
            __sync_fetch_and_add(&pfa_cached_free, 1);
            freed++;
        }
    }
    if (freed != 0 && start_idx < last_alloc_hint) {
        last_alloc_hint = start_idx;
    }
    pfa_lock_release(eflags);
}

uint64_t pfa_count_free(void) {
    return pfa_cached_free;
}

static uint64_t system_total_ram_kb = 0;
static uint64_t system_usable_ram_kb = 0;
static uint64_t initial_free_frames = 0;
static uint64_t kernel_binary_kb = 0;
static uint64_t bitmap_alloc_kb = 0;

uint64_t pfa_get_total_ram_kb(void) {
    return system_total_ram_kb;
}

uint64_t pfa_get_usable_ram_kb(void) {
    return system_usable_ram_kb;
}

uint64_t pfa_get_kernel_used_kb(void) {
    uint64_t free_frames;

    free_frames = pfa_cached_free;
    if (free_frames >= initial_free_frames) return 0;
    return (initial_free_frames - free_frames) * 4;
}

uint64_t pfa_get_kernel_binary_kb(void) {
    return kernel_binary_kb;
}

uint64_t pfa_get_bitmap_kb(void) {
    return bitmap_alloc_kb + bitmap_leaf_pages * (PAGE_SIZE / 1024);
}

uint64_t pfa_get_kernel_reclaimed_pages(void) {
    return kernel_reclaimed_pages;
}

void KERNEL_INIT pfa_set_reserved_stats(uint64_t kern_bin_kb,
                                        uint64_t bmp_kb) {
    kernel_binary_kb = kern_bin_kb;
    bitmap_alloc_kb = bmp_kb;
}

void *pmm_alloc_page(void) {
    return (void *)find_free_frames(1);
}

void *pmm_alloc_pages(uint64_t num) {
    uint64_t addr;

    if (num == 0) return NULL;
    addr = find_free_frames(num);
    if (!addr) return NULL;
    return (void *)(uint64_t)addr;
}

void *pmm_alloc_mapped_page(void) {
    uint64_t eflags;
    uint64_t start;
    uint64_t end;
    uint64_t phys;
    uint64_t saved_hint;
    int cold;

    pfa_lock_acquire(&eflags);
    saved_hint = last_alloc_hint;
    start = kernel_reserved_frames;
    end = (HEAP_START - KERNEL_VMA) / PAGE_SIZE;
    if (end > total_pages_managed) end = total_pages_managed;
    phys = 0;
    cold = 0;
    for (;;) {
        phys = find_free_frames_range(start, end, 1);
        if (!phys) {
            if (cold) break;
            start = cold_low_start_frame;
            end = cold_low_end_frame;
            cold = 1;
            continue;
        }
        if (pt_direct_map_ok(phys)) break;
        clear_bit(phys / PAGE_SIZE);
        __sync_fetch_and_add(&pfa_cached_free, 1);
        start = phys / PAGE_SIZE + 1;
    }
    last_alloc_hint = saved_hint;
    pfa_lock_release(eflags);
    return (void *)phys;
}

void *pmm_alloc_low_page(void) {
    uint64_t eflags;
    uint64_t try_addr;
    int in_region;
    uint64_t i;
    uint64_t rstart;
    uint64_t rend;
    uint64_t idx_alloc;
    void *page;
    uint64_t next_start;

    if (num_regions == 0) return NULL;
    if (low_bump == 0) return NULL;
    if (low_exhausted) return NULL;

    pfa_lock_acquire(&eflags);

    try_addr = (low_bump + 0xFFF) & ~0xFFF;

    while (try_addr < low_page_limit) {
        in_region = 0;
        for (i = 0; i < num_regions; i++) {
            rstart = memory_map[i].base;
            rend = rstart + memory_map[i].length;
            if (try_addr >= rstart && try_addr + PAGE_SIZE <= rend && try_addr < low_page_limit) {
                in_region = 1;
                idx_alloc = (uint64_t)(try_addr / PAGE_SIZE);
                if (idx_alloc < total_pages_managed && !test_bit(idx_alloc)) {
                    if (bitmap_prepare_range(idx_alloc, 1) != 0) {
                        pfa_lock_release(eflags);
                        return NULL;
                    }
                    low_bump = try_addr + PAGE_SIZE;
                    set_bit(idx_alloc);
                    __sync_fetch_and_sub(&pfa_cached_free, 1);
                    page = (void *)(uint64_t)try_addr;
                    pfa_lock_release(eflags);
                    pmm_zero_page_phys((uint64_t)page);
                    return page;
                } else {
                    try_addr += PAGE_SIZE;
                    low_bump = try_addr;
                    break;
                }
            }
        }

        if (!in_region) {
            next_start = 0;
            for (i = 0; i < num_regions; i++) {
                rstart = memory_map[i].base;
                if (rstart > try_addr && rstart < low_page_limit) {
                    if (next_start == 0 || rstart < next_start) next_start = rstart;
                }
            }
            if (next_start == 0) {
                low_exhausted = 1;
                pfa_lock_release(eflags);
                return NULL;
            }
            try_addr = next_start;
            low_bump = try_addr;
        }
    }

    low_exhausted = 1;
    pfa_lock_release(eflags);
    return NULL;
}

uint8_t *pmm_map_page(uint64_t phys, uint64_t *flags) {
    uint8_t *page;
    uint64_t address;

    page = pt_direct_ptr(phys);
    *flags = 0;
    if (page) return page;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(*flags) :: "memory");
    address = TEMP_SLOT(5);
    temp_map_raw(address, phys);
    return (uint8_t *)address;
}

void pmm_unmap_page(uint8_t *page, uint64_t flags) {
    if (!flags) return;
    temp_unmap_raw((uint64_t)page);
    if (flags & (1ULL << 9)) __asm__ volatile("sti" ::: "memory");
}

void pmm_zero_page_phys(uint64_t phys_addr) {
    uint8_t *page;
    uint64_t saved_flags;
    extern uint64_t pt_temp_pt_ready_check(void);

    if (!pt_temp_pt_ready_check()) {
        if (phys_addr < low_page_limit) {
            memset((void *)(phys_addr + KERNEL_VMA), 0, PAGE_SIZE);
        }
        return;
    }

    page = pt_direct_ptr(phys_addr);
    if (page) {
        memset(page, 0, PAGE_SIZE);
        return;
    }
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(saved_flags) :: "memory");
    page = (uint8_t *)TEMP_SLOT(6);
    temp_map_raw((uint64_t)page, phys_addr);
    memset(page, 0, PAGE_SIZE);
    temp_unmap_raw((uint64_t)page);
    if (saved_flags & (1 << 9)) __asm__ volatile ("sti" ::: "memory");
}

void pmm_copy_to_page_phys(uint64_t phys_addr, uint64_t offset,
                           const void *source, uint64_t size) {
    uint8_t *page;
    uint64_t saved_flags;

    if (!source || offset > PAGE_SIZE || size > PAGE_SIZE - offset) return;
    if (size == 0) return;

    page = pmm_map_page(phys_addr, &saved_flags);
    memcpy(page + offset, source, (size_t)size);
    pmm_unmap_page(page, saved_flags);
}

void KERNEL_EARLY_INIT pfa_init_internal_setup(
        uint64_t directory_entries, uint64_t bitmap_entries,
        uint64_t total_pages, uint64_t extension_phys,
        uint64_t extension_pages) {
    uint64_t extension_bytes;

    memset(pfa_inline_directory, 0, sizeof(pfa_inline_directory));
    pfa_directory_entries = directory_entries;
    pfa_directory_extension = NULL;
    extension_bytes = extension_pages * PAGE_SIZE;
    if (extension_phys != 0 && extension_bytes != 0) {
        pfa_directory_extension =
            (uint32_t *)(extension_phys + KERNEL_VMA);
        memset(pfa_directory_extension, 0, extension_bytes);
    }
    pfa_bitmap = (uint8_t *)(void *)pfa_inline_directory;
    bitmap_entries_used = bitmap_entries;
    bitmap_leaf_pages = 0;
    total_pages_managed = total_pages;
    kernel_reserved_frames = 0;
    low_page_limit = 0x00800000;
}

uint64_t KERNEL_EARLY_INIT pfa_init_ram_stats(uint64_t total_kb,
                                              uint64_t usable_kb,
                                              uint64_t init_free_frames) {
    if (init_free_frames >= bitmap_leaf_pages)
        init_free_frames -= bitmap_leaf_pages;
    else
        init_free_frames = 0;
    system_total_ram_kb = total_kb;
    system_usable_ram_kb = usable_kb;
    initial_free_frames = init_free_frames;
    pfa_cached_free = init_free_frames;
    return init_free_frames;
}

static void refht_lock_acquire(uint64_t *eflags_out) {
    uint64_t ef;

    __asm__ volatile("pushf; pop %0; cli" : "=r"(ef));
    while (__sync_lock_test_and_set(&refht_lock_val, 1)) {
        do {
            smp_tlb_flush_poll();
            __asm__ volatile("pause" ::: "memory");
        } while (refht_lock_val);
    }
    *eflags_out = ef;
}

static void refht_lock_release(uint64_t eflags) {
    __sync_lock_release(&refht_lock_val);
    if (eflags & 0x200)
        __asm__ volatile("sti");
}

static refht_node_t **refht_bucket(uint64_t page_idx) {
    return &refht_buckets[(page_idx * 0x9E3779B97F4A7C15ULL) >>
                          (64 - refht_bits)];
}

static refht_node_t **refht_link(uint64_t page_idx) {
    refht_node_t **link;

    if (!refht_buckets) return NULL;
    link = refht_bucket(page_idx);
    while (*link && (*link)->page_idx != page_idx) link = &(*link)->next;
    return link;
}

static int refht_target_bits(uint64_t count) {
    int bits;

    if (!count && !refht_buckets) return 0;
    bits = refht_bits ? refht_bits : REFHT_MIN_BITS;
    while ((4ULL << bits) < count) bits++;
    while (bits > REFHT_MIN_BITS && count < (1ULL << bits)) bits--;
    return bits;
}

static void refht_resize(uint64_t extra) {
    refht_node_t **table;
    refht_node_t **old;
    refht_node_t **link;
    refht_node_t *n;
    uint64_t eflags;
    uint64_t i;
    int old_bits;
    int bits;

    refht_lock_acquire(&eflags);
    bits = refht_target_bits(refht_active_node_count + extra);
    refht_lock_release(eflags);
    if (bits == refht_bits) return;
    table = bits ? kcalloc(1ULL << bits, sizeof(*table)) : NULL;
    if (bits && !table) return;
    refht_lock_acquire(&eflags);
    if (refht_target_bits(refht_active_node_count + extra) != bits ||
        bits == refht_bits) {
        refht_lock_release(eflags);
        kfree(table);
        return;
    }
    old = refht_buckets;
    old_bits = refht_bits;
    refht_buckets = table;
    refht_bits = bits;
    for (i = 0; old && i < (1ULL << old_bits); i++) {
        while ((n = old[i])) {
            old[i] = n->next;
            link = refht_bucket(n->page_idx);
            n->next = *link;
            *link = n;
        }
    }
    refht_lock_release(eflags);
    kfree(old);
}

static refht_node_t *refht_alloc_node(void) {
    refht_node_t *n;
    uint64_t eflags;

    refht_lock_acquire(&eflags);
    n = refht_deferred_free;
    if (n) {
        refht_deferred_free = n->next;
        refht_deferred_free_count--;
    }
    refht_lock_release(eflags);
    return n ? n : (refht_node_t *)kmalloc(sizeof(refht_node_t));
}

static size_t file_page_hash(uint64_t key, size_t capacity) {
    key ^= key >> 33;
    key *= 0xff51afd7ed558ccdULL;
    return (key ^ (key >> 33)) & (capacity - 1);
}

static size_t file_page_bucket(uint64_t inode, uint64_t offset) {
    return file_page_hash(inode * 0x9e3779b97f4a7c15ULL ^ (offset / PAGE_SIZE),
                          file_page_capacity);
}

static file_page_t **file_page_link(uint64_t inode, uint64_t offset) {
    file_page_t **link;

    link = &file_page_table[file_page_bucket(inode, offset)].file;
    while (*link && ((*link)->inode != inode || (*link)->offset != offset))
        link = &(*link)->file_next;
    return link;
}

static file_page_t **file_page_phys_link(uint64_t phys) {
    file_page_t **link;

    link = &file_page_table[file_page_hash(phys / PAGE_SIZE,
                                          file_page_capacity)].phys;
    while (*link && ((*link)->phys & ~(PAGE_SIZE - 1)) != phys) link = &(*link)->phys_next;
    return link;
}

static void file_page_resize(int grow) {
    file_page_bucket_t *fresh;
    file_page_bucket_t *old;
    file_page_t *page;
    file_page_t **link;
    uint64_t flags;
    size_t capacity;
    size_t old_capacity;
    size_t i;

    refht_lock_acquire(&flags);
    old_capacity = file_page_capacity;
    capacity = old_capacity;
    if (grow && capacity && file_page_count / 2 >= capacity)
        capacity *= 2;
    else if (!grow && !file_page_count)
        capacity = 0;
    else if (!grow && capacity > FILE_PAGE_MIN_CAPACITY &&
             file_page_count <= capacity / 4)
        capacity /= 2;
    refht_lock_release(flags);
    if (capacity == old_capacity || (grow && capacity < old_capacity)) return;
    fresh = capacity ? kcalloc(capacity, sizeof(*fresh)) : NULL;
    if (capacity && !fresh) return;
    refht_lock_acquire(&flags);
    if (old_capacity != file_page_capacity || (!capacity && file_page_count)) {
        refht_lock_release(flags);
        kfree(fresh);
        return;
    }
    old = file_page_table;
    file_page_table = fresh;
    file_page_capacity = capacity;
    for (i = 0; i < old_capacity; i++) {
        while ((page = old[i].file)) {
            old[i].file = page->file_next;
            link = &fresh[file_page_bucket(page->inode, page->offset)].file;
            page->file_next = *link;
            *link = page;
            link = &fresh[file_page_hash(page->phys / PAGE_SIZE, capacity)].phys;
            page->phys_next = *link;
            *link = page;
        }
    }
    refht_lock_release(flags);
    kfree(old);
}

static uint64_t pfa_file_page_get(uint64_t inode, uint64_t offset,
                                  uint64_t new_phys, vfs_node_t *node) {
    file_page_bucket_t *buckets;
    file_page_t *fresh;
    file_page_t **link;
    refht_node_t *ref;
    refht_node_t **physical;
    uint64_t flags;
    uint64_t result;

    buckets = NULL;
    fresh = NULL;
    ref = NULL;
    if (new_phys) {
        file_page_resize(1);
        refht_resize(1);
        refht_lock_acquire(&flags);
        fresh = file_page_retired;
        if (fresh && (fresh->offset & 1)) fresh = NULL;
        if (fresh)
            __atomic_store_n(&file_page_retired, fresh->file_next,
                             __ATOMIC_RELEASE);
        refht_lock_release(flags);
        if (!fresh) fresh = kmalloc(sizeof(*fresh));
        ref = refht_alloc_node();
        if (fresh && ref && node) vfs_open(node, 0);
        else node = NULL;
    }
    result = 0;
    refht_lock_acquire(&flags);
    if (!file_page_capacity && fresh && ref) {
        refht_lock_release(flags);
        buckets = kcalloc(FILE_PAGE_MIN_CAPACITY, sizeof(*buckets));
        refht_lock_acquire(&flags);
        if (!file_page_capacity && buckets) {
            file_page_table = buckets;
            file_page_capacity = FILE_PAGE_MIN_CAPACITY;
            buckets = NULL;
        }
    }
    if (file_page_capacity) {
        link = file_page_link(inode, offset);
        if (*link) {
            physical = refht_link((*link)->phys / PAGE_SIZE);
            if ((*physical)->refcount < REFHT_MAX_REF) {
                (*physical)->refcount++;
                result = (*link)->phys & ~(PAGE_SIZE - 1);
            }
        } else if (fresh && ref && (physical = refht_link(new_phys / PAGE_SIZE)) &&
                   !*physical) {
            ref->page_idx = new_phys / PAGE_SIZE;
            ref->refcount = 2;
            ref->next = NULL;
            *physical = ref;
            ref = NULL;
            refht_active_node_count++;
            fresh->inode = inode;
            fresh->offset = offset;
            fresh->phys = new_phys;
            fresh->file_next = NULL;
            fresh->phys_next = NULL;
            *link = fresh;
            *file_page_phys_link(new_phys) = fresh;
            fresh = NULL;
            file_page_count++;
            if (node) __atomic_add_fetch(&mapped_file_pages, 1, __ATOMIC_RELAXED);
            result = new_phys;
            node = NULL;
        }
    }
    refht_lock_release(flags);
    if (buckets) kfree(buckets);
    if (new_phys && node) vfs_close(node);
    if (fresh) kfree(fresh);
    if (ref) kfree(ref);
    return result;
}

uint64_t pfa_file_page(uint64_t inode, uint64_t offset, uint64_t new_phys) {
    return pfa_file_page_get(inode, offset, new_phys, NULL);
}

uint64_t pfa_shared_file_page(vfs_node_t *node, uint64_t offset,
                              uint64_t new_phys) {
    if (!node || (offset & (PAGE_SIZE - 1))) return 0;
    return pfa_file_page_get((uint64_t)(uintptr_t)node, offset | 1,
                             new_phys, node);
}

int pfa_file_page_resident(vfs_node_t *node, uint64_t inode, uint64_t offset) {
    uint64_t flags;
    int resident;

    if (node) {
        inode = (uint64_t)(uintptr_t)node;
        offset |= 1;
    }
    refht_lock_acquire(&flags);
    resident = file_page_capacity && *file_page_link(inode, offset) != NULL;
    refht_lock_release(flags);
    return resident;
}

int pfa_has_mapped_files(void) {
    return __atomic_load_n(&mapped_file_pages, __ATOMIC_RELAXED) != 0;
}

void pfa_copy_mapped_file(vfs_node_t *node, uint64_t offset, uint64_t size,
                          uint8_t *buffer, int write) {
    uint64_t phys;
    uint64_t within;
    uint64_t chunk;
    uint64_t flags;
    uint8_t *page;

    if (!(__atomic_load_n(&node->flags, __ATOMIC_ACQUIRE) & VFS_MMAP) ||
        !pfa_has_mapped_files()) return;
    if ((int64_t)size < 0 || size > UINT64_MAX - offset) return;
    while (size) {
        within = offset & (PAGE_SIZE - 1);
        chunk = PAGE_SIZE - within;
        if (chunk > size) chunk = size;
        phys = pfa_shared_file_page(node, offset - within, 0);
        if (phys) {
            page = pmm_map_page(phys, &flags);
            if (!buffer) memset(page + within, 0, chunk);
            else if (write) memcpy(page + within, buffer, chunk);
            else memcpy(buffer, page + within, chunk);
            pmm_unmap_page(page, flags);
            pfa_cow_release64(phys);
        }
        if (buffer) buffer += chunk;
        offset += chunk;
        size -= chunk;
    }
}

void pfa_zero_mapped_file_tail(vfs_node_t *node, uint64_t size) {
    uint64_t offset;
    uint64_t phys;
    uint64_t flags;
    uint8_t *page;

    offset = size & (PAGE_SIZE - 1);
    if (!offset || !pfa_has_mapped_files()) return;
    phys = pfa_shared_file_page(node, size - offset, 0);
    if (!phys) return;
    page = pmm_map_page(phys, &flags);
    memset(page + offset, 0, PAGE_SIZE - offset);
    pmm_unmap_page(page, flags);
    pfa_cow_release64(phys);
}

void pfa_mark_mapped_file_dirty(uint64_t phys) {
    file_page_t **link;
    uint64_t flags;

    if (!pfa_has_mapped_files()) return;
    refht_lock_acquire(&flags);
    link = file_page_capacity ? file_page_phys_link(phys) : NULL;
    if (link && *link && ((*link)->offset & 1)) (*link)->phys |= 1;
    refht_lock_release(flags);
}

int pfa_mapped_file_dirty(uint64_t phys) {
    file_page_t **link;
    uint64_t flags;
    int dirty;

    if (!pfa_has_mapped_files()) return -1;
    refht_lock_acquire(&flags);
    link = file_page_capacity ? file_page_phys_link(phys) : NULL;
    dirty = link && *link && ((*link)->offset & 1) ?
            (int)((*link)->phys & 1) : -1;
    refht_lock_release(flags);
    return dirty;
}

uint64_t pfa_find_dirty_file_data(vfs_node_t *node, uint64_t start,
                                  uint64_t end) {
    file_page_t *page;
    uint64_t key;
    uint64_t flags;
    uint64_t first;
    uint64_t offset;
    size_t i;

    if (start >= end ||
        !(__atomic_load_n(&node->flags, __ATOMIC_ACQUIRE) & VFS_MMAP) ||
        !pfa_has_mapped_files())
        return end;
    first = start & ~(PAGE_SIZE - 1);
    key = (uint64_t)(uintptr_t)node;
    refht_lock_acquire(&flags);
    if (file_page_capacity && end - first <= PAGE_SIZE) {
        page = *file_page_link(key, first | 1);
        if (page && (page->phys & 1)) end = start;
    } else {
        for (i = 0; i < file_page_capacity && end != start; i++) {
            for (page = file_page_table[i].file; page; page = page->file_next) {
                if (page->inode != key || !(page->offset & 1) || !(page->phys & 1))
                    continue;
                offset = page->offset & ~(PAGE_SIZE - 1);
                if (offset >= first && offset < end)
                    end = offset < start ? start : offset;
            }
        }
    }
    refht_lock_release(flags);
    return end;
}

int pfa_writeback_file_range(vfs_node_t *node, uint64_t start, uint64_t end) {
    uint8_t *buffer;
    uint8_t *page;
    uint64_t offset;
    uint64_t within;
    uint64_t length;
    uint64_t physical;
    uint64_t flags;
    uint64_t written;
    int result;

    buffer = NULL;
    result = 0;
    while ((offset = pfa_find_dirty_file_data(node, start, end)) < end) {
        within = offset & (PAGE_SIZE - 1);
        length = PAGE_SIZE - within;
        if (length > end - offset) length = end - offset;
        start = offset + length;
        physical = pfa_shared_file_page(node, offset - within, 0);
        if (!physical) continue;
        if (!buffer) buffer = slab_page_alloc(PAGE_SIZE);
        if (!buffer) {
            pfa_cow_release64(physical);
            return -ENOMEM;
        }
        page = pmm_map_page(physical, &flags);
        memcpy(buffer, page + within, length);
        pmm_unmap_page(page, flags);
        pfa_cow_release64(physical);
        written = vfs_writeback(node, offset, length, buffer);
        if (written != length && offset < node->length &&
            length <= node->length - offset) {
            result = -EIO;
            break;
        }
    }
    if (buffer) slab_page_free(buffer, PAGE_SIZE);
    return result;
}

void pfa_collect_file_pages(void) {
    file_page_t *pages;
    file_page_t *page;
    uint64_t eflags;

    if (!__atomic_load_n(&file_page_retired, __ATOMIC_ACQUIRE)) return;
    refht_lock_acquire(&eflags);
    pages = file_page_retired;
    __atomic_store_n(&file_page_retired, NULL, __ATOMIC_RELEASE);
    refht_lock_release(eflags);
    if (!pages) return;
    while ((page = pages)) {
        pages = page->file_next;
        if (page->offset & 1)
            vfs_close((vfs_node_t *)(uintptr_t)page->inode);
        kfree(page);
    }
    file_page_resize(0);
}

void pfa_ref_gc(void) {
    refht_node_t *list;
    refht_node_t *next;
    uint64_t eflags;

    refht_lock_acquire(&eflags);
    list = refht_deferred_free;
    refht_deferred_free = NULL;
    refht_deferred_free_count = 0;
    refht_lock_release(eflags);
    while (list) {
        next = list->next;
        kfree(list);
        list = next;
    }
    pfa_collect_file_pages();
    file_page_resize(0);
    refht_resize(0);
}

uint64_t pfa_ref_active_nodes(void) {
    uint64_t result;
    uint64_t eflags;

    result = 0;
    refht_lock_acquire(&eflags);
    result = refht_active_node_count;
    refht_lock_release(eflags);
    return result;
}

uint64_t pfa_ref_free_nodes(void) {
    uint64_t result;
    uint64_t eflags;

    result = 0;
    refht_lock_acquire(&eflags);
    result = refht_deferred_free_count;
    refht_lock_release(eflags);
    return result;
}

int pfa_ref_share(uint64_t phys_addr, const char **failure) {
    uint64_t idx;
    uint64_t eflags;
    uint64_t bitmap_flags;
    refht_node_t **link;
    refht_node_t *fresh;
    const char *reason;

    idx = phys_addr / PAGE_SIZE;
    if (!phys_addr || idx >= total_pages_managed) {
        if (failure) *failure = "frame outside managed memory";
        return -1;
    }
    refht_resize(1);
    fresh = refht_alloc_node();
    refht_lock_acquire(&eflags);
    link = refht_link(idx);
    if (!link) {
        reason = "reference table unavailable";
    } else if (*link) {
        reason = "reference count saturated";
        if ((*link)->refcount < REFHT_MAX_REF) {
            (*link)->refcount++;
            reason = NULL;
        }
    } else {
        pfa_lock_acquire(&bitmap_flags);
        if (!bitmap_test_raw(idx)) {
            reason = "mapped frame marked free";
        } else if (!fresh) {
            reason = "reference node allocation failed";
        } else {
            fresh->page_idx = idx;
            fresh->refcount = 2;
            fresh->next = NULL;
            *link = fresh;
            refht_active_node_count++;
            fresh = NULL;
            reason = NULL;
        }
        pfa_lock_release(bitmap_flags);
    }
    if (fresh) {
        fresh->next = refht_deferred_free;
        refht_deferred_free = fresh;
        refht_deferred_free_count++;
    }
    refht_lock_release(eflags);
    if (failure) *failure = reason;
    return reason ? -1 : 0;
}

static int refht_release_locked(uint64_t phys_addr) {
    refht_node_t **link;
    refht_node_t *n;
    file_page_t **cached;
    file_page_t *page;

    if (!refht_active_node_count) return 1;
    link = refht_link(phys_addr / PAGE_SIZE);
    if (!link || !*link) return 1;
    n = *link;
    cached = n->refcount == 2 && file_page_capacity ?
             file_page_phys_link(phys_addr) : NULL;
    if (cached && *cached) {
        page = *cached;
        *cached = page->phys_next;
        *file_page_link(page->inode, page->offset) = page->file_next;
        page->file_next = file_page_retired;
        __atomic_store_n(&file_page_retired, page, __ATOMIC_RELEASE);
        file_page_count--;
        if (page->offset & 1)
            __atomic_sub_fetch(&mapped_file_pages, 1, __ATOMIC_RELAXED);
    } else if (n->refcount > 1) {
        n->refcount--;
        return 0;
    }

    *link = n->next;
    refht_active_node_count--;
    n->next = refht_deferred_free;
    refht_deferred_free = n;
    refht_deferred_free_count++;
    return 1;
}

uint64_t pfa_ref_get(uint64_t phys_addr) {
    uint64_t idx;
    uint64_t eflags;
    refht_node_t **link;
    uint64_t result;

    idx = phys_addr / PAGE_SIZE;
    if (idx >= total_pages_managed) return 0;
    refht_lock_acquire(&eflags);
    link = refht_link(idx);
    result = link && *link ? (*link)->refcount : 0;
    refht_lock_release(eflags);
    return result;
}

uint64_t pfa_page_mapping_count(uint64_t phys_addr, int *dirty) {
    refht_node_t **ref;
    file_page_t **file;
    uint64_t flags;
    uint64_t count;

    refht_lock_acquire(&flags);
    ref = refht_link(phys_addr / PAGE_SIZE);
    count = ref && *ref ? (*ref)->refcount : 1;
    file = file_page_capacity ? file_page_phys_link(phys_addr) : NULL;
    if (file && *file) {
        if (count > 1) count--;
        if ((*file)->phys & 1) *dirty = 1;
    }
    refht_lock_release(flags);
    return count ? count : 1;
}

void pfa_cow_release64(uint64_t phys_addr) {
    pfa_free(phys_addr);
}
