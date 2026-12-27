#include <lebirun/squashfs.h>
#include <lebirun/mem_map.h>
#include <lebirun/common.h>
#include <lebirun/vfs.h>
#include <lebirun/mutex.h>
#include <lebirun/kstack.h>
#include <lebirun/task.h>
#include <string.h>
#include <stdio.h>

static squashfs_context_t squashfs_ctx;
static uint64_t squashfs_module_pages;
static int squashfs_initialized = 0;
static vfs_node_t *squashfs_vfs_root = NULL;
static vfs_fs_type_t squashfs_fs_type;
static mutex_t squashfs_lock;

static int squashfs_expand_syscall_stack(void) {
    task_t *task;

    task = current_task;
    if (!task || !task->syscall_frame) return 0;
    return kstack_expand_syscall();
}

#define SQFS_NODE_CACHE_INIT 0
#define SQFS_NODE_CACHE_MAX 0
#define SQFS_DECOMP_PAD 8192
#define SQFS_METADATA_ALLOC_PAD 128
static struct {
    uint64_t inode_ref;
    vfs_node_t *node;
} *sqfs_node_cache = NULL;
static uint64_t sqfs_node_cache_count = 0;
static uint64_t sqfs_node_cache_capacity = 0;
static uint64_t sqfs_decomp_failures = 0;
static uint64_t sqfs_decomp_oversize = 0;
static uint64_t sqfs_decomp_padded = 0;
static squashfs_vfs_node_t *sqfs_all_nodes = NULL;
static int sqfs_access_blocked = 0;
static squashfs_transfer_cache_t *sqfs_transfer_cache = NULL;
static uint8_t *sqfs_read_block;
static uint64_t sqfs_read_block_capacity;
static uint64_t sqfs_read_block_position = UINT64_MAX;
static uint64_t sqfs_read_block_stored;
static int sqfs_read_block_size;
static uint64_t sqfs_read_inode = UINT64_MAX;
static uint64_t sqfs_read_index;
static uint64_t sqfs_read_position;

static void sqfs_track_node(squashfs_vfs_node_t *snode) {
    if (!snode) return;
    snode->next_all = sqfs_all_nodes;
    sqfs_all_nodes = snode;
}

static void sqfs_untrack_node(squashfs_vfs_node_t *snode) {
    squashfs_vfs_node_t *cur;
    squashfs_vfs_node_t *prev;

    if (!snode) return;
    prev = NULL;
    cur = sqfs_all_nodes;
    while (cur) {
        if (cur == snode) {
            if (prev) {
                prev->next_all = cur->next_all;
            } else {
                sqfs_all_nodes = cur->next_all;
            }
            cur->next_all = NULL;
            return;
        }
        prev = cur;
        cur = cur->next_all;
    }
}

static int sqfs_node_live_locked(vfs_node_t *node) {
    squashfs_vfs_node_t *cur;

    if (!node) return 0;
    cur = sqfs_all_nodes;
    while (cur) {
        if (&cur->vfs == node) return 1;
        cur = cur->next_all;
    }
    return 0;
}

static void sqfs_free_node(squashfs_vfs_node_t *snode) {
    uint8_t *cached_data;

    if (!snode) return;
    sqfs_untrack_node(snode);
    cached_data = __atomic_exchange_n(&snode->rd_cached_data, NULL,
                                      __ATOMIC_ACQ_REL);
    if (cached_data) {
        kfree(cached_data);
        snode->rd_cached_size = 0;
    }
    vfs_dirent_release_name(&snode->rd_dirent);
    vfs_node_release_name(&snode->vfs);
    kfree(snode);
}

static uint8_t *sqfs_temp_alloc(uint64_t size, uint64_t *out_phys, uint64_t *out_pages) {
    uint8_t *buf;
    uint64_t pages;
    uint64_t phys;

    if (!out_phys || !out_pages) return NULL;
    if (size == 0) size = 1;
    pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages == 0) pages = 1;
    phys = pfa_alloc_contiguous(pages);
    if (phys && phys + pages * PAGE_SIZE <= 0x40000000ULL) {
        buf = (uint8_t *)(uintptr_t)(phys + KERNEL_VMA);
        memset(buf, 0, pages * PAGE_SIZE);
        *out_phys = phys;
        *out_pages = pages;
        return buf;
    }
    if (phys) pfa_free_contiguous(phys, pages);
    buf = (uint8_t *)kmalloc(size);
    if (!buf) return NULL;
    memset(buf, 0, size);
    *out_phys = 1;
    *out_pages = 0;
    return buf;
}

static void sqfs_temp_free(uint8_t *buf, uint64_t phys, uint64_t pages) {
    if (phys == 1) {
        if (buf) kfree(buf);
        return;
    }
    if (!phys) return;
    pfa_free_contiguous(phys, pages);
}

static void sqfs_cache_remove_at(uint64_t idx) {
    squashfs_vfs_node_t *snode;

    if (!sqfs_node_cache) return;
    if (idx >= sqfs_node_cache_count) return;
    if (sqfs_node_cache[idx].node) {
        snode = (squashfs_vfs_node_t *)sqfs_node_cache[idx].node->private_data;
        if (snode) {
            snode->cached = 0;
            sqfs_free_node(snode);
        }
    }
    if (idx + 1 < sqfs_node_cache_count) {
        memmove(&sqfs_node_cache[idx], &sqfs_node_cache[idx + 1],
                (sqfs_node_cache_count - idx - 1) * sizeof(sqfs_node_cache[0]));
    }
    sqfs_node_cache_count--;
}

static int sqfs_node_has_cached_child(vfs_node_t *node) {
    uint64_t i;

    if (!node) return 0;
    for (i = 0; i < sqfs_node_cache_count; i++) {
        if (!sqfs_node_cache[i].node) continue;
        if (sqfs_node_cache[i].node->parent == node) return 1;
    }
    return 0;
}

static void sqfs_cache_ensure(void) {
    if (SQFS_NODE_CACHE_INIT == 0) {
        sqfs_node_cache_capacity = 0;
        return;
    }
    if (!sqfs_node_cache) {
        sqfs_node_cache_capacity = SQFS_NODE_CACHE_INIT;
        sqfs_node_cache = kmalloc(sqfs_node_cache_capacity * sizeof(*sqfs_node_cache));
        if (!sqfs_node_cache) sqfs_node_cache_capacity = 0;
    }
}

uint64_t squashfs_reclaimable_pages(void) {
    return __atomic_load_n(&sqfs_read_block_capacity, __ATOMIC_RELAXED) / PAGE_SIZE;
}

KERNEL_RESIDENT void squashfs_flush_cache(void) {
    uint64_t i;
    squashfs_vfs_node_t *snode;
    uint8_t *cached_data;
    void *new_buf;
    int removed;

    if (!squashfs_initialized) return;
    mutex_lock(&squashfs_lock);
    kfree(sqfs_read_block);
    sqfs_read_block = NULL;
    __atomic_store_n(&sqfs_read_block_capacity, 0, __ATOMIC_RELAXED);
    sqfs_read_block_position = UINT64_MAX;
    do {
        removed = 0;
        i = 0;
        while (i < sqfs_node_cache_count) {
            if (!sqfs_node_cache[i].node) {
                i++;
                continue;
            }
            snode = (squashfs_vfs_node_t *)sqfs_node_cache[i].node->private_data;
            if (snode && sqfs_node_cache[i].node->ref_count == 0) {
                cached_data = __atomic_exchange_n(&snode->rd_cached_data, NULL,
                                                  __ATOMIC_ACQ_REL);
                if (cached_data) {
                    kfree(cached_data);
                    snode->rd_cached_size = 0;
                }
            }
            if (sqfs_access_blocked &&
                sqfs_node_cache[i].node != squashfs_vfs_root &&
                sqfs_node_cache[i].node->ref_count == 0 &&
                !sqfs_node_has_cached_child(sqfs_node_cache[i].node)) {
                sqfs_cache_remove_at(i);
                removed = 1;
                continue;
            }
            i++;
        }
    } while (sqfs_access_blocked && removed);
    if (sqfs_node_cache &&
        sqfs_node_cache_count <= SQFS_NODE_CACHE_INIT &&
        sqfs_node_cache_capacity > SQFS_NODE_CACHE_INIT) {
        new_buf = krealloc(sqfs_node_cache, SQFS_NODE_CACHE_INIT * sizeof(*sqfs_node_cache));
        if (new_buf) {
            sqfs_node_cache = new_buf;
            sqfs_node_cache_capacity = SQFS_NODE_CACHE_INIT;
        }
    }
    mutex_unlock(&squashfs_lock);
}

void KERNEL_INIT squashfs_set_access_blocked(int blocked) {
    sqfs_access_blocked = blocked ? 1 : 0;
}

KERNEL_RESIDENT void squashfs_cache_stats(uint64_t *nodes, uint64_t *capacity, uint64_t *bytes, uint64_t *data_bytes) {
    uint64_t i;
    uint64_t data;
    squashfs_vfs_node_t *snode;
    uint8_t *cached_data;

    data = __atomic_load_n(&sqfs_read_block_capacity, __ATOMIC_RELAXED);
    for (i = 0; i < sqfs_node_cache_count; i++) {
        if (!sqfs_node_cache[i].node) continue;
        snode = (squashfs_vfs_node_t *)sqfs_node_cache[i].node->private_data;
        cached_data = snode ? __atomic_load_n(&snode->rd_cached_data,
                                              __ATOMIC_ACQUIRE) : NULL;
        if (cached_data) {
            data += __atomic_load_n(&snode->rd_cached_size, __ATOMIC_ACQUIRE);
        }
    }
    if (nodes) *nodes = sqfs_node_cache_count;
    if (capacity) *capacity = sqfs_node_cache_capacity;
    if (bytes) {
        *bytes = sqfs_node_cache_capacity * sizeof(*sqfs_node_cache) +
                 sqfs_node_cache_count * (sizeof(vfs_node_t) + sizeof(squashfs_vfs_node_t));
    }
    if (data_bytes) *data_bytes = data;
}

KERNEL_RESIDENT void squashfs_decomp_stats(uint64_t *failures, uint64_t *oversize, uint64_t *padded) {
    if (failures) *failures = sqfs_decomp_failures;
    if (oversize) *oversize = sqfs_decomp_oversize;
    if (padded) *padded = sqfs_decomp_padded;
}

static int sqfs_cache_grow(void) {
    uint64_t new_cap;
    void *new_buf;

    if (SQFS_NODE_CACHE_MAX == 0) return -1;
    if (sqfs_node_cache_capacity == 0) return -1;
    new_cap = sqfs_node_cache_capacity * 2;
    if (new_cap > SQFS_NODE_CACHE_MAX) new_cap = SQFS_NODE_CACHE_MAX;
    if (new_cap <= sqfs_node_cache_capacity) return -1;
    new_buf = krealloc(sqfs_node_cache, new_cap * sizeof(*sqfs_node_cache));
    if (!new_buf) return -1;
    sqfs_node_cache = new_buf;
    sqfs_node_cache_capacity = new_cap;
    return 0;
}

static vfs_node_t *sqfs_cache_lookup(uint64_t inode_ref) {
    uint64_t i;
    for (i = 0; i < sqfs_node_cache_count; i++) {
        if (sqfs_node_cache[i].inode_ref == inode_ref)
            return sqfs_node_cache[i].node;
    }
    return NULL;
}

static int sqfs_cache_insert(uint64_t inode_ref, vfs_node_t *node) {
    sqfs_cache_ensure();
    if (!sqfs_node_cache) return -1;

    if (sqfs_node_cache_count < sqfs_node_cache_capacity) {
        sqfs_node_cache[sqfs_node_cache_count].inode_ref = inode_ref;
        sqfs_node_cache[sqfs_node_cache_count].node = node;
        sqfs_node_cache_count++;
        return 0;
    } else if (sqfs_cache_grow() == 0) {
        sqfs_node_cache[sqfs_node_cache_count].inode_ref = inode_ref;
        sqfs_node_cache[sqfs_node_cache_count].node = node;
        sqfs_node_cache_count++;
        return 0;
    } else {
        return -1;
    }
}

static uint64_t squashfs_vfs_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer);

KERNEL_RESIDENT int squashfs_file_identity(vfs_node_t *node, uint64_t *inode) {
    squashfs_vfs_node_t *snode;

    if (!node || node->read != squashfs_vfs_read ||
        VFS_GET_TYPE(node->flags) != VFS_FILE) return 0;
    snode = node->private_data;
    if (!snode || &snode->vfs != node) return 0;
    *inode = snode->inode_ref;
    return 1;
}
static void squashfs_vfs_open(vfs_node_t *node, uint64_t flags);
static void squashfs_vfs_close(vfs_node_t *node);
static dirent_t *squashfs_vfs_readdir(vfs_node_t *node, uint64_t index);
static vfs_node_t *squashfs_vfs_finddir(vfs_node_t *node, const char *name);
static int squashfs_load_inode_metadata(uint64_t inode_ref, uint8_t **out_meta, uint64_t *out_meta_size, uint64_t *out_offset, squashfs_base_inode_t **out_base, int *out_need_free);
static int squashfs_read_fragment_entry(uint64_t fragment_index, squashfs_fragment_entry_t *out_entry);

static uint16_t read_u16(uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint64_t read_u32(uint8_t *p) {
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | 
           ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24);
}

static uint64_t read_u64(uint8_t *p) {
    uint64_t lo;
    uint64_t hi;

    lo = read_u32(p);
    hi = read_u32(p + 4);
    return (uint64_t)lo | ((uint64_t)hi << 32);
}

int xz_decompress_xz(const uint8_t *src, uint64_t src_len, uint8_t *dst, uint64_t dst_len, uint64_t *out_len);

int squashfs_decompress(uint8_t *src, uint64_t src_len, uint8_t *dst, uint64_t dst_len, uint16_t comp_id) {
    uint64_t out_len;
    int ret;

    if (comp_id == SQUASHFS_XZ) {
        out_len = 0;
        ret = xz_decompress_xz(src, src_len, dst, dst_len, &out_len);
        if (ret < 0) return -1;
        return (int)out_len;
    }

    if (src_len > dst_len) {
        return -1;
    }
    memcpy(dst, src, src_len);
    return (int)src_len;
}

static uint8_t *squashfs_read_metadata_block(uint64_t block_offset, uint64_t *out_size) {
    uint8_t *base;
    uint16_t header;
    uint64_t data_size;
    int compressed;
    uint8_t *result;
    uint8_t *scratch;
    uint8_t *src;
    uint64_t scratch_size;
    uint64_t result_size;
    uint64_t scratch_phys;
    uint64_t scratch_pages;
    int decomp_ret;

    base = squashfs_ctx.base;
    if (block_offset + 2 > squashfs_ctx.size) {
        return NULL;
    }
    
    header = read_u16(base + block_offset);
    compressed = !(header & 0x8000);
    data_size = header & 0x7FFF;
    
    
    if (block_offset + 2 + data_size > squashfs_ctx.size) {
        return NULL;
    }
    
    src = base + block_offset + 2;
    if (!compressed) {
        if (out_size) *out_size = data_size;
        result_size = data_size;
        if (result_size == 0) result_size = 1;
        result_size += SQFS_METADATA_ALLOC_PAD;
        result = kmalloc(result_size);
        if (!result) return NULL;
        memset(result, 0, result_size);
        memcpy(result, src, data_size);
        return result;
    }

    scratch_size = 8192 + SQFS_DECOMP_PAD;
    scratch_phys = 0;
    scratch_pages = 0;
    scratch = sqfs_temp_alloc(scratch_size, &scratch_phys, &scratch_pages);
    if (!scratch) {
        return NULL;
    }
    
    decomp_ret = squashfs_decompress(src, data_size, scratch, scratch_size, squashfs_ctx.compression_id);
    if (decomp_ret < 0) {
        sqfs_decomp_failures++;
        sqfs_temp_free(scratch, scratch_phys, scratch_pages);
        return NULL;
    }
    if (decomp_ret > 8192) {
        sqfs_decomp_oversize++;
        sqfs_temp_free(scratch, scratch_phys, scratch_pages);
        return NULL;
    }
    if (decomp_ret > 8192 - (int)SQFS_DECOMP_PAD) {
        sqfs_decomp_padded++;
    }
    result_size = (uint64_t)decomp_ret;
    if (result_size == 0) result_size = 1;
    result_size += SQFS_METADATA_ALLOC_PAD;
    result = kmalloc(result_size);
    if (!result) {
        sqfs_temp_free(scratch, scratch_phys, scratch_pages);
        return NULL;
    }
    memset(result, 0, result_size);
    if (decomp_ret > 0) memcpy(result, scratch, (uint64_t)decomp_ret);
    sqfs_temp_free(scratch, scratch_phys, scratch_pages);
    if (out_size) *out_size = (uint64_t)decomp_ret;
    return result;
}

static uint8_t *squashfs_transfer_metadata_block(uint64_t block_offset,
                                                 uint64_t *out_size,
                                                 int *out_need_free) {
    squashfs_transfer_cache_t *cache;
    uint8_t *base;
    uint8_t *src;
    uint16_t header;
    uint64_t data_size;
    int decomp_ret;

    if (out_need_free) *out_need_free = 0;
    cache = sqfs_transfer_cache;
    base = squashfs_ctx.base;
    if (!cache || !cache->scratch || cache->scratch_capacity < 8192 ||
        block_offset + 2 > squashfs_ctx.size) {
        if (out_need_free) *out_need_free = 1;
        return squashfs_read_metadata_block(block_offset, out_size);
    }
    header = read_u16(base + block_offset);
    data_size = header & 0x7FFF;
    if (block_offset + 2 + data_size > squashfs_ctx.size) return NULL;
    if (header & 0x8000) {
        if (out_size) *out_size = data_size;
        return base + block_offset + 2;
    }
    if (cache->metadata_valid && cache->metadata_block == block_offset) {
        if (out_size) *out_size = cache->metadata_size;
        return cache->scratch;
    }
    src = base + block_offset + 2;
    decomp_ret = squashfs_decompress(src, data_size, cache->scratch,
                                     cache->scratch_capacity,
                                     squashfs_ctx.compression_id);
    if (decomp_ret < 0) {
        sqfs_decomp_failures++;
        cache->metadata_valid = 0;
        return NULL;
    }
    if (decomp_ret > 8192) {
        sqfs_decomp_oversize++;
        cache->metadata_valid = 0;
        return NULL;
    }
    if (decomp_ret > 8192 - (int)SQFS_DECOMP_PAD)
        sqfs_decomp_padded++;
    cache->metadata_block = block_offset;
    cache->metadata_size = (uint64_t)decomp_ret;
    cache->metadata_valid = 1;
    if (out_size) *out_size = cache->metadata_size;
    return cache->scratch;
}

static int squashfs_copy_metadata_stream(uint64_t block_offset,
                                         uint64_t metadata_offset,
                                         uint8_t *output, size_t length) {
    uint8_t *metadata;
    uint16_t header;
    uint64_t data_size;
    uint64_t metadata_size;
    size_t available;
    size_t chunk;
    size_t copied;
    int need_free;

    if (squashfs_ctx.size < 2) return -1;
    copied = 0;
    while (copied < length) {
        if (block_offset > squashfs_ctx.size - 2) return -1;
        header = read_u16(squashfs_ctx.base + block_offset);
        data_size = header & 0x7FFF;
        if (data_size > squashfs_ctx.size - block_offset - 2) return -1;
        need_free = 0;
        if (header & 0x8000) {
            metadata = squashfs_ctx.base + block_offset + 2;
            metadata_size = data_size;
        } else {
            metadata = squashfs_read_metadata_block(block_offset,
                                                     &metadata_size);
            if (!metadata) return -1;
            need_free = 1;
        }
        if (metadata_offset > metadata_size) {
            if (need_free) kfree(metadata);
            return -1;
        }
        available = (size_t)(metadata_size - metadata_offset);
        chunk = length - copied;
        if (chunk > available) chunk = available;
        if (chunk) memcpy(output + copied, metadata + metadata_offset, chunk);
        if (need_free) kfree(metadata);
        copied += chunk;
        if (copied == length) return 0;
        if (available == 0 || block_offset > UINT64_MAX - data_size - 2)
            return -1;
        block_offset += data_size + 2;
        metadata_offset = 0;
    }
    return 0;
}

static int squashfs_load_inode_metadata(uint64_t inode_ref, uint8_t **out_meta, uint64_t *out_meta_size, uint64_t *out_offset, squashfs_base_inode_t **out_base, int *out_need_free) {
    uint64_t block;
    uint16_t offset;
    uint64_t block_offset;
    uint8_t *metadata;
    uint64_t meta_size;
    squashfs_base_inode_t *base;
    int need_free;

    if (!out_meta || !out_meta_size || !out_offset || !out_base || !out_need_free) {
        return -1;
    }

    block = (uint64_t)(inode_ref >> 16);
    offset = (uint16_t)(inode_ref & 0xFFFF);
    block_offset = squashfs_ctx.inode_table_start + block;

    metadata = squashfs_transfer_metadata_block(block_offset, &meta_size,
                                                &need_free);
    if (!metadata) return -1;

    if (offset + sizeof(squashfs_reg_inode_t) > meta_size &&
        !need_free && sqfs_transfer_cache &&
        metadata == sqfs_transfer_cache->scratch) {
        metadata = squashfs_read_metadata_block(block_offset, &meta_size);
        if (!metadata) return -1;
        need_free = 1;
    }

    if (offset >= meta_size) {
        if (need_free) kfree(metadata);
        return -1;
    }

    if (offset + sizeof(squashfs_reg_inode_t) > meta_size) {
        uint64_t first_part;
        uint64_t next_block_offset;
        uint8_t *next_meta;
        uint64_t next_meta_size;
        uint16_t next_hdr;
        uint64_t on_disk_size;
        uint64_t combined_size;
        uint8_t *combined;
        int next_need_free;

        first_part = meta_size - offset;
        {
            uint16_t cur_hdr = read_u16(squashfs_ctx.base + block_offset);
            on_disk_size = cur_hdr & 0x7FFF;
        }
        next_block_offset = block_offset + 2 + on_disk_size;

        next_need_free = 0;
        next_meta = NULL;
        next_meta_size = 0;
        if (next_block_offset + 2 <= squashfs_ctx.size) {
            next_hdr = read_u16(squashfs_ctx.base + next_block_offset);
            if (next_hdr & 0x8000) {
                next_meta_size = next_hdr & 0x7FFF;
                if (next_block_offset + 2 + next_meta_size <= squashfs_ctx.size) {
                    next_meta = squashfs_ctx.base + next_block_offset + 2;
                }
            } else {
                next_meta = squashfs_read_metadata_block(next_block_offset, &next_meta_size);
                if (next_meta) next_need_free = 1;
            }
        }

        if (next_meta) {
            combined_size = first_part + next_meta_size;
            combined = (uint8_t *)kmalloc(combined_size);
            if (combined) {
                memcpy(combined, metadata + offset, first_part);
                memcpy(combined + first_part, next_meta, next_meta_size);
                if (need_free) kfree(metadata);
                if (next_need_free) kfree(next_meta);
                *out_meta = combined;
                *out_meta_size = combined_size;
                *out_offset = 0;
                *out_base = (squashfs_base_inode_t *)combined;
                *out_need_free = 1;
                return 0;
            }
        }
        if (next_need_free) kfree(next_meta);
    }

    base = (squashfs_base_inode_t *)(metadata + offset);
    *out_meta = metadata;
    *out_meta_size = meta_size;
    *out_offset = offset;
    *out_base = base;
    *out_need_free = need_free;
    return 0;
}

static int squashfs_read_fragment_entry(uint64_t fragment_index, squashfs_fragment_entry_t *out_entry) {
    uint64_t entries_per_block;
    uint64_t table_index;
    uint64_t entry_index;
    uint64_t table_offset;
    uint64_t block_offset;
    uint8_t *metadata;
    uint64_t meta_size;
    squashfs_fragment_entry_t *entry;
    int need_free;

    if (!out_entry) {
        return -1;
    }
    if (!squashfs_ctx.fragment_count || fragment_index >= squashfs_ctx.fragment_count) {
        return -1;
    }
    if (sqfs_transfer_cache &&
        sqfs_transfer_cache->fragment_entry_valid &&
        sqfs_transfer_cache->fragment_index == fragment_index) {
        out_entry->start_block = sqfs_transfer_cache->fragment_entry_start;
        out_entry->size = sqfs_transfer_cache->fragment_entry_size;
        return 0;
    }

    entries_per_block = 8192 / sizeof(squashfs_fragment_entry_t);
    table_index = fragment_index / entries_per_block;
    entry_index = fragment_index % entries_per_block;
    table_offset = squashfs_ctx.fragment_table_start + ((uint64_t)table_index * 8);

    if (table_offset + 8 > squashfs_ctx.size) {
        return -1;
    }

    block_offset = read_u64(squashfs_ctx.base + table_offset);
    if (block_offset == SQUASHFS_INVALID_BLK) {
        return -1;
    }

    metadata = squashfs_transfer_metadata_block(block_offset, &meta_size,
                                                &need_free);
    if (!metadata) return -1;

    if ((entry_index + 1) * sizeof(squashfs_fragment_entry_t) > meta_size) {
        if (need_free) kfree(metadata);
        return -1;
    }

    entry = (squashfs_fragment_entry_t *)(metadata + entry_index * sizeof(squashfs_fragment_entry_t));
    memcpy(out_entry, entry, sizeof(squashfs_fragment_entry_t));
    if (sqfs_transfer_cache) {
        sqfs_transfer_cache->fragment_index = fragment_index;
        sqfs_transfer_cache->fragment_entry_start = out_entry->start_block;
        sqfs_transfer_cache->fragment_entry_size = out_entry->size;
        sqfs_transfer_cache->fragment_entry_valid = 1;
    }
    if (need_free) kfree(metadata);
    return 0;
}

static void *squashfs_read_inode(uint64_t inode_ref) {
    uint64_t block;
    uint16_t offset;
    uint64_t block_offset;
    uint8_t *metadata;
    uint64_t meta_size;
    squashfs_base_inode_t *base;
    squashfs_symlink_inode_t *stmp;
    size_t inode_size;
    void *inode_copy;
    uint16_t meta_header;
    uint64_t meta_data_size;
    uint64_t loaded_offset;
    uint64_t stream_offset;
    int need_free;

    block = (uint64_t)(inode_ref >> 16);
    offset = (uint16_t)(inode_ref & 0xFFFF);
    stream_offset = offset;
    
    
    block_offset = squashfs_ctx.inode_table_start + block;

    need_free = 0;
    base = NULL;
    if (block_offset + 2 <= squashfs_ctx.size) {
        meta_header = read_u16(squashfs_ctx.base + block_offset);
        if (meta_header & 0x8000) {
            meta_data_size = meta_header & 0x7FFF;
            if (block_offset + 2 + meta_data_size <= squashfs_ctx.size) {
                metadata = squashfs_ctx.base + block_offset + 2;
                meta_size = meta_data_size;
            } else {
                metadata = squashfs_read_metadata_block(block_offset, &meta_size);
                if (!metadata) return NULL;
                need_free = 1;
            }
        } else {
            metadata = squashfs_read_metadata_block(block_offset, &meta_size);
            if (!metadata) return NULL;
            need_free = 1;
        }
    } else {
        metadata = squashfs_read_metadata_block(block_offset, &meta_size);
        if (!metadata) return NULL;
        need_free = 1;
    }
    
    if (offset >= meta_size) {
        if (need_free) kfree(metadata);
        return NULL;
    }

    if (offset + sizeof(squashfs_base_inode_t) > meta_size) {
        if (need_free) kfree(metadata);
        metadata = NULL;
        base = NULL;
        loaded_offset = 0;
        if (squashfs_load_inode_metadata(inode_ref, &metadata, &meta_size,
                                         &loaded_offset, &base,
                                         &need_free) < 0) {
            return NULL;
        }
        offset = (uint16_t)loaded_offset;
    }

    if (!base) base = (squashfs_base_inode_t *)(metadata + offset);
    
    switch (base->inode_type) {
        case SQUASHFS_DIR_TYPE:
            inode_size = sizeof(squashfs_dir_inode_t);
            break;
        case SQUASHFS_LDIR_TYPE:
            inode_size = sizeof(squashfs_ldir_inode_t);
            break;
        case SQUASHFS_REG_TYPE:
            inode_size = sizeof(squashfs_reg_inode_t);
            break;
        case SQUASHFS_LREG_TYPE:
            inode_size = sizeof(squashfs_lreg_inode_t);
            break;
        case SQUASHFS_SYMLINK_TYPE:
            if (offset + sizeof(squashfs_symlink_inode_t) > meta_size) {
                if (need_free) kfree(metadata);
                return NULL;
            }
            stmp = (squashfs_symlink_inode_t *)(metadata + offset);
            inode_size = sizeof(squashfs_symlink_inode_t) + stmp->symlink_size;
            break;
        case SQUASHFS_LSYMLINK_TYPE:
            if (offset + sizeof(squashfs_symlink_inode_t) > meta_size) {
                if (need_free) kfree(metadata);
                return NULL;
            }
            stmp = (squashfs_symlink_inode_t *)(metadata + offset);
            inode_size = sizeof(squashfs_symlink_inode_t) + stmp->symlink_size + 4;
            break;
        default:
            inode_size = sizeof(squashfs_base_inode_t);
            break;
    }
    
    inode_copy = kmalloc(inode_size);
    if (!inode_copy) {
        if (need_free) kfree(metadata);
        return NULL;
    }
    
    if ((uint64_t)offset > meta_size ||
        inode_size > (size_t)(meta_size - offset)) {
        if (need_free) kfree(metadata);
        if (squashfs_copy_metadata_stream(block_offset, stream_offset,
                                          (uint8_t *)inode_copy,
                                          inode_size) != 0) {
            kfree(inode_copy);
            return NULL;
        }
        return inode_copy;
    } else {
        memcpy(inode_copy, metadata + offset, inode_size);
    }
    
    if (need_free) {
        kfree(metadata);
    }
    return inode_copy;
}

static vfs_node_t *squashfs_create_vfs_node(uint64_t inode_ref, const char *name) {
    squashfs_vfs_node_t *snode;
    squashfs_base_inode_t *base;
    squashfs_dir_inode_t *dir;
    squashfs_ldir_inode_t *ldir;
    vfs_node_t *cached;
    squashfs_reg_inode_t *reg;
    squashfs_lreg_inode_t *lreg;
    squashfs_symlink_inode_t *sym;
    size_t name_len;

    cached = sqfs_cache_lookup(inode_ref);
    if (cached) return cached;

    snode = (squashfs_vfs_node_t *)kmalloc(sizeof(squashfs_vfs_node_t));
    if (!snode) {
        return NULL;
    }
    memset(snode, 0, sizeof(squashfs_vfs_node_t));
    
    snode->inode_ref = inode_ref;
    sqfs_track_node(snode);

    base = (squashfs_base_inode_t *)squashfs_read_inode(inode_ref);
    if (!base) {
        sqfs_free_node(snode);
        return NULL;
    }
    
    snode->vfs.mask = base->mode & 07777;
    snode->vfs.uid = base->uid_idx;
    snode->vfs.gid = base->gid_idx;
    snode->vfs.mtime = base->mtime;
    snode->vfs.inode = base->inode_number;
    snode->vfs.private_data = snode;
    
    switch (base->inode_type) {
        case SQUASHFS_DIR_TYPE:
            dir = (squashfs_dir_inode_t *)base;
            snode->vfs.flags = VFS_DIRECTORY;
            snode->vfs.length = dir->file_size;
            snode->start_block = dir->start_block;
            snode->dir_block_offset = dir->offset;
            snode->parent_inode = dir->parent_inode;
            snode->vfs.readdir = squashfs_vfs_readdir;
            snode->vfs.finddir = squashfs_vfs_finddir;
            break;
            
        case SQUASHFS_LDIR_TYPE:
            ldir = (squashfs_ldir_inode_t *)base;
            snode->vfs.flags = VFS_DIRECTORY;
            snode->vfs.length = ldir->file_size;
            snode->start_block = ldir->start_block;
            snode->dir_block_offset = ldir->offset;
            snode->parent_inode = ldir->parent_inode;
            snode->vfs.readdir = squashfs_vfs_readdir;
            snode->vfs.finddir = squashfs_vfs_finddir;
            break;
            
        case SQUASHFS_REG_TYPE:
            reg = (squashfs_reg_inode_t *)base;
            snode->vfs.flags = VFS_FILE;
            snode->vfs.length = reg->file_size;
            snode->start_block = reg->start_block;
            snode->vfs.read = squashfs_vfs_read;
            break;
            
        case SQUASHFS_LREG_TYPE:
            lreg = (squashfs_lreg_inode_t *)base;
            snode->vfs.flags = VFS_FILE;
            snode->vfs.length = (uint64_t)lreg->file_size;
            snode->start_block = (uint64_t)lreg->start_block;
            snode->vfs.read = squashfs_vfs_read;
            break;
            
        case SQUASHFS_SYMLINK_TYPE:
        case SQUASHFS_LSYMLINK_TYPE:
            sym = (squashfs_symlink_inode_t *)base;
            snode->vfs.flags = VFS_SYMLINK;
            snode->vfs.length = sym->symlink_size;
            snode->vfs.read = squashfs_vfs_read;
            break;
            
        default:
            snode->vfs.flags = VFS_FILE;
            snode->vfs.length = 0;
            break;
    }

    name_len = strlen(name);
    if (vfs_node_set_name_n(&snode->vfs, name, name_len) != 0) {
        kfree(base);
        sqfs_free_node(snode);
        return NULL;
    }
    
    snode->vfs.open = squashfs_vfs_open;
    snode->vfs.close = squashfs_vfs_close;
    
    kfree(base);
    if (sqfs_cache_insert(inode_ref, &snode->vfs) == 0) {
        snode->cached = 1;
    } else {
        snode->vfs.flags |= VFS_DYNAMIC | VFS_EMBEDDED;
    }
    return &snode->vfs;
}

static uint64_t squashfs_read_file_data(uint64_t inode_ref, uint64_t offset,
                                        uint64_t size, uint8_t *buffer,
                                        uint64_t buffer_capacity,
                                        uint8_t **out_view) {
    uint8_t *metadata;
    uint64_t meta_size;
    uint64_t inode_offset;
    squashfs_base_inode_t *base;
    squashfs_reg_inode_t *reg;
    squashfs_lreg_inode_t *lreg;
    uint64_t file_size;
    uint64_t start_block;
    uint64_t fragment;
    uint64_t frag_offset;
    uint64_t block_size;
    uint64_t block_count;
    uint64_t tail_size;
    uint64_t to_read;
    uint64_t bytes_read;
    uint64_t i;
    uint64_t first_block;
    uint64_t cur_offset;
    uint64_t data_pos;
    uint64_t entry_size;
    uint64_t stored_size;
    uint64_t uncompressed_size;
    uint64_t block_offset;
    uint64_t copy_len;
    uint64_t block_list_offset;
    uint8_t *block_list;
    int compressed;
    uint8_t *temp;
    int decomp_ret;
    squashfs_fragment_entry_t frag_entry;
    uint64_t frag_stored_size;
    uint64_t frag_size;
    int frag_compressed;
    uint64_t frag_file_offset;
    uint64_t frag_offset_in_file;
    uint64_t frag_copy_len;
    uint64_t temp_size;
    uint64_t temp_phys;
    uint64_t temp_pages;
    int meta_need_free;
    int direct_decomp;
    int block_cached;
    int fragment_cached;

    metadata = NULL;
    meta_size = 0;
    inode_offset = 0;
    base = NULL;
    block_size = squashfs_ctx.block_size;
    meta_need_free = 0;
    temp_phys = 0;
    temp_pages = 0;
    if (out_view) *out_view = buffer;


    if (squashfs_load_inode_metadata(inode_ref, &metadata, &meta_size, &inode_offset, &base, &meta_need_free) != 0) {
        return 0;
    }


    if (base->inode_type == SQUASHFS_REG_TYPE) {
        reg = (squashfs_reg_inode_t *)base;
        file_size = reg->file_size;
        start_block = reg->start_block;
        fragment = reg->fragment;
        frag_offset = reg->offset;
        block_list_offset = inode_offset + sizeof(squashfs_reg_inode_t);
    } else if (base->inode_type == SQUASHFS_LREG_TYPE) {
        lreg = (squashfs_lreg_inode_t *)base;
        file_size = (uint64_t)lreg->file_size;
        start_block = (uint64_t)lreg->start_block;
        fragment = lreg->fragment;
        frag_offset = lreg->offset;
        block_list_offset = inode_offset + sizeof(squashfs_lreg_inode_t);
    } else {
        if (meta_need_free) kfree(metadata);
        return 0;
    }

    if (offset >= file_size) {
        if (meta_need_free) kfree(metadata);
        return 0;
    }

    to_read = size;
    if (offset + to_read > file_size) {
        to_read = file_size - offset;
    }

    if (fragment == SQUASHFS_INVALID_FRAG) {
        block_count = (file_size + block_size - 1) / block_size;
    } else {
        block_count = file_size / block_size;
    }
    tail_size = file_size % block_size;


    if (block_count > 0) {
        if (block_list_offset + block_count * 4 > meta_size) {
            if (meta_need_free) kfree(metadata);
            return 0;
        }
        block_list = metadata + block_list_offset;
    } else {
        block_list = NULL;
    }

    bytes_read = 0;
    first_block = offset / block_size;
    if (first_block > block_count) first_block = block_count;
    cur_offset = first_block * block_size;
    data_pos = start_block;

    if (sqfs_transfer_cache && first_block < block_count)
        sqfs_transfer_cache->fragment_valid = 0;

    i = 0;
    if (sqfs_read_inode == inode_ref && sqfs_read_index <= first_block) {
        i = sqfs_read_index;
        data_pos = sqfs_read_position;
    }
    for (; i < first_block; i++) {
        entry_size = read_u32(block_list + i * 4);
        stored_size = entry_size & 0x00FFFFFF;
        if (stored_size == 0 || stored_size > block_size * 2) {
            if (meta_need_free) kfree(metadata);
            return 0;
        }
        if (data_pos + stored_size > squashfs_ctx.size) {
            if (meta_need_free) kfree(metadata);
            return 0;
        }
        data_pos += stored_size;
    }

    sqfs_read_inode = inode_ref;
    sqfs_read_index = first_block;
    sqfs_read_position = data_pos;

    for (i = first_block; i < block_count && bytes_read < to_read; i++) {
        entry_size = read_u32(block_list + i * 4);
        compressed = !(entry_size & 0x01000000);
        stored_size = entry_size & 0x00FFFFFF;
        uncompressed_size = block_size;

        if (stored_size == 0 || stored_size > block_size * 2) {
            break;
        }

        if (data_pos + stored_size > squashfs_ctx.size) {
            break;
        }

        if (fragment == SQUASHFS_INVALID_FRAG && tail_size && i == block_count - 1) {
            uncompressed_size = tail_size;
        }

        if (offset < cur_offset + uncompressed_size && offset + to_read > cur_offset) {
            if (offset > cur_offset) {
                block_offset = offset - cur_offset;
            } else {
                block_offset = 0;
            }

            copy_len = uncompressed_size - block_offset;
            if (copy_len > to_read - bytes_read) {
                copy_len = to_read - bytes_read;
            }

            if (compressed) {
                block_cached = sqfs_read_block_position == data_pos &&
                               sqfs_read_block_stored == stored_size;
                direct_decomp = !block_cached && block_offset == 0 &&
                                copy_len == uncompressed_size &&
                                bytes_read + uncompressed_size <=
                                    buffer_capacity;
                if (direct_decomp) {
                    temp = buffer + bytes_read;
                    temp_size = uncompressed_size;
                } else {
                    temp_size = uncompressed_size + SQFS_DECOMP_PAD;
                    if (!block_cached && temp_size > sqfs_read_block_capacity) {
                        temp = krealloc(sqfs_read_block, temp_size);
                        if (!temp) break;
                        sqfs_read_block = temp;
                        __atomic_store_n(&sqfs_read_block_capacity, temp_size,
                                         __ATOMIC_RELAXED);
                    }
                    temp = sqfs_read_block;
                }
                if (block_cached) {
                    decomp_ret = sqfs_read_block_size;
                } else {
                    if (!direct_decomp) sqfs_read_block_position = UINT64_MAX;
                    decomp_ret = squashfs_decompress(squashfs_ctx.base + data_pos,
                        stored_size, temp, temp_size, squashfs_ctx.compression_id);
                }
                if (decomp_ret < 0) {
                    sqfs_decomp_failures++;
                    printf("SQUASHFS: decompression failed for block[%u] stored=%u uncomp=%u\n", i, stored_size, uncompressed_size);
                    break;
                }
                if ((uint64_t)decomp_ret > uncompressed_size) {
                    sqfs_decomp_oversize++;
                    printf("SQUASHFS: decompression failed for block[%u] stored=%u uncomp=%u\n", i, stored_size, uncompressed_size);
                    break;
                }
                if (!direct_decomp && !block_cached) {
                    sqfs_read_block_size = decomp_ret;
                    sqfs_read_block_stored = stored_size;
                    sqfs_read_block_position = data_pos;
                }
                if ((uint64_t)decomp_ret > uncompressed_size - (uncompressed_size < SQFS_DECOMP_PAD ? uncompressed_size : SQFS_DECOMP_PAD)) {
                    sqfs_decomp_padded++;
                }
                if (block_offset + copy_len > (uint64_t)decomp_ret) {
                    if ((uint64_t)decomp_ret > block_offset) {
                        copy_len = (uint64_t)decomp_ret - block_offset;
                    } else {
                        copy_len = 0;
                    }
                }
                if (copy_len > 0 && !direct_decomp) {
                    memcpy(buffer + bytes_read, temp + block_offset, copy_len);
                }
            } else {
                if (data_pos + block_offset + copy_len > squashfs_ctx.size) {
                    printf("SQUASHFS: uncompressed read exceeds image\n");
                    break;
                }
                memcpy(buffer + bytes_read, squashfs_ctx.base + data_pos + block_offset, copy_len);
            }
            bytes_read += copy_len;
        }

        if (bytes_read < to_read) {
            sqfs_read_index = i + 1;
            sqfs_read_position = data_pos + stored_size;
        }
        data_pos += stored_size;
        cur_offset += uncompressed_size;
    }

    if (bytes_read < to_read && fragment != SQUASHFS_INVALID_FRAG && tail_size) {
        frag_file_offset = block_count * block_size;
        if (offset < frag_file_offset + tail_size && offset + to_read > frag_file_offset) {
            if (offset > frag_file_offset) {
                frag_offset_in_file = offset - frag_file_offset;
            } else {
                frag_offset_in_file = 0;
            }

            frag_copy_len = tail_size - frag_offset_in_file;
            if (frag_copy_len > to_read - bytes_read) {
                frag_copy_len = to_read - bytes_read;
            }

            if (squashfs_read_fragment_entry(fragment, &frag_entry) == 0) {
                frag_stored_size = frag_entry.size;
                frag_compressed = !(frag_stored_size & 0x01000000);
                frag_size = frag_stored_size & 0x00FFFFFF;

                if (frag_size == 0 || frag_size > block_size * 2) {
                    printf("SQUASHFS: invalid fragment size=%u (raw=0x%08X)\n", frag_size, frag_stored_size);
                } else if (frag_compressed) {
                    fragment_cached = 0;
                    if (sqfs_transfer_cache &&
                        sqfs_transfer_cache->fragment_valid &&
                        sqfs_transfer_cache->fragment_start ==
                            frag_entry.start_block &&
                        sqfs_transfer_cache->fragment_stored_size ==
                            frag_stored_size) {
                        temp = sqfs_transfer_cache->data;
                        temp_size = sqfs_transfer_cache->data_capacity;
                        temp_phys = 0;
                        temp_pages = 0;
                        decomp_ret = (int)sqfs_transfer_cache->fragment_size;
                        fragment_cached = 1;
                    } else if (sqfs_transfer_cache &&
                               sqfs_transfer_cache->data_capacity >=
                                   block_size) {
                        temp = sqfs_transfer_cache->data;
                        temp_size = sqfs_transfer_cache->data_capacity;
                        temp_phys = 0;
                        temp_pages = 0;
                    } else if (bytes_read + block_size <= buffer_capacity) {
                        temp = buffer + bytes_read;
                        temp_size = block_size;
                        temp_phys = 0;
                        temp_pages = 0;
                    } else {
                        temp_size = block_size + SQFS_DECOMP_PAD;
                        if (temp_size == 0) temp_size = 1;
                        temp = sqfs_temp_alloc(temp_size, &temp_phys,
                                               &temp_pages);
                    }
                    if (temp) {
                        if (!fragment_cached)
                            decomp_ret = squashfs_decompress(squashfs_ctx.base + (uint64_t)frag_entry.start_block, frag_size, temp, temp_size, squashfs_ctx.compression_id);
                        if (decomp_ret >= 0 && (uint64_t)decomp_ret <= block_size) {
                            if (sqfs_transfer_cache &&
                                temp == sqfs_transfer_cache->data) {
                                sqfs_transfer_cache->fragment_start =
                                    frag_entry.start_block;
                                sqfs_transfer_cache->fragment_stored_size =
                                    frag_stored_size;
                                sqfs_transfer_cache->fragment_size =
                                    (uint64_t)decomp_ret;
                                sqfs_transfer_cache->fragment_valid = 1;
                            }
                            if (!fragment_cached &&
                                (uint64_t)decomp_ret > block_size -
                                    (block_size < SQFS_DECOMP_PAD ?
                                     block_size : SQFS_DECOMP_PAD)) {
                                sqfs_decomp_padded++;
                            }
                            if ((uint64_t)decomp_ret >= frag_offset + frag_offset_in_file + frag_copy_len) {
                                if (out_view && bytes_read == 0) {
                                    *out_view = temp + frag_offset +
                                                frag_offset_in_file;
                                } else {
                                    memmove(buffer + bytes_read,
                                            temp + frag_offset +
                                                frag_offset_in_file,
                                            frag_copy_len);
                                }
                                bytes_read += frag_copy_len;
                            }
                        } else {
                            if (decomp_ret < 0) {
                                sqfs_decomp_failures++;
                            } else {
                                sqfs_decomp_oversize++;
                            }
                            printf("SQUASHFS: fragment decompression failed\n");
                        }
                        if (temp_phys) sqfs_temp_free(temp, temp_phys, temp_pages);
                    }
                } else {
                    if ((uint64_t)frag_entry.start_block + frag_offset + frag_offset_in_file + frag_copy_len <= squashfs_ctx.size) {
                        if (out_view && bytes_read == 0) {
                            *out_view = squashfs_ctx.base +
                                        (uint64_t)frag_entry.start_block +
                                        frag_offset + frag_offset_in_file;
                        } else {
                            memcpy(buffer + bytes_read, squashfs_ctx.base + (uint64_t)frag_entry.start_block + frag_offset + frag_offset_in_file, frag_copy_len);
                        }
                        bytes_read += frag_copy_len;
                    } else {
                        printf("SQUASHFS: fragment read exceeds image\n");
                    }
                }
            }
        }
    }

    if (bytes_read == 0 && to_read > 0 && file_size > 0) {
        printf("SQUASHFS: ERROR: 0-byte read for non-empty file (file_size=%u, requested=%u at offset=%u)\n", file_size, to_read, offset);
        printf("SQUASHFS: ERROR: start_block=0x%X block_count=%u frag=%u inode_type=%u\n", start_block, block_count, fragment, base->inode_type);
    }

    if (bytes_read < to_read && (offset + bytes_read) < file_size) {
        printf("SQUASHFS: WARNING: short read %u/%u at offset %u (file_size=%u, EOF not reached)\n", bytes_read, to_read, offset, file_size);
    }

    if (meta_need_free) kfree(metadata);
    return bytes_read;
}

static uint64_t squashfs_vfs_read_unlocked(vfs_node_t *node, uint64_t offset,
                                           uint64_t size, uint8_t *buffer,
                                           uint64_t buffer_capacity,
                                           uint8_t **out_view) {
    squashfs_vfs_node_t *snode;
    squashfs_symlink_inode_t *sym;
    char *symlink_target;
    uint64_t copy_len;

    if (!node || !buffer) return 0;
    
    snode = (squashfs_vfs_node_t *)node->private_data;
    if (!snode) return 0;
    
    if (VFS_GET_TYPE(node->flags) == VFS_SYMLINK) {
        sym = (squashfs_symlink_inode_t *)squashfs_read_inode(snode->inode_ref);
        if (!sym) return 0;
        
        symlink_target = (char *)((uint8_t *)sym + sizeof(squashfs_symlink_inode_t));
        copy_len = sym->symlink_size;
        if (offset >= copy_len) {
            kfree(sym);
            return 0;
        }
        copy_len -= offset;
        if (copy_len > size) copy_len = size;
        memcpy(buffer, symlink_target + offset, copy_len);
        kfree(sym);
        return copy_len;
    }
    
    return squashfs_read_file_data(snode->inode_ref, offset, size, buffer,
                                   buffer_capacity, out_view);
}

static uint64_t squashfs_vfs_read(vfs_node_t *node, uint64_t offset,
                                   uint64_t size, uint8_t *buffer) {
    uint64_t result;
    int pinned;

    if (squashfs_expand_syscall_stack() != 0) return 0;
    mutex_lock(&squashfs_lock);
    pinned = sqfs_node_live_locked(node);
    if (pinned)
        __atomic_add_fetch(&node->ref_count, 1, __ATOMIC_ACQ_REL);
    result = pinned ? squashfs_vfs_read_unlocked(node, offset, size,
                                                 buffer, size, NULL) : 0;
    if (pinned)
        __atomic_sub_fetch(&node->ref_count, 1, __ATOMIC_ACQ_REL);
    mutex_unlock(&squashfs_lock);
    return result;
}

KERNEL_RESIDENT uint64_t squashfs_transfer_window_size(vfs_node_t *node) {
    if (!node || node->read != squashfs_vfs_read) return 0;
    return squashfs_ctx.block_size;
}

KERNEL_RESIDENT uint64_t squashfs_transfer_read(vfs_node_t *node, uint64_t offset,
                                 uint64_t size, uint8_t *buffer,
                                 uint64_t capacity) {
    uint64_t result;
    int pinned;

    if (!node || node->read != squashfs_vfs_read || !buffer) return 0;
    if (size > capacity) size = capacity;
    if (squashfs_expand_syscall_stack() != 0) return 0;
    mutex_lock(&squashfs_lock);
    pinned = sqfs_node_live_locked(node);
    if (pinned)
        __atomic_add_fetch(&node->ref_count, 1, __ATOMIC_ACQ_REL);
    result = pinned ? squashfs_vfs_read_unlocked(node, offset, size,
                                                 buffer, capacity,
                                                 NULL) : 0;
    if (pinned)
        __atomic_sub_fetch(&node->ref_count, 1, __ATOMIC_ACQ_REL);
    mutex_unlock(&squashfs_lock);
    return result;
}

KERNEL_RESIDENT uint64_t squashfs_transfer_read_view(vfs_node_t *node, uint64_t offset,
                                      uint64_t size,
                                      squashfs_transfer_cache_t *cache,
                                      uint8_t **view) {
    uint64_t result;
    int pinned;

    if (!node || node->read != squashfs_vfs_read || !cache || !view)
        return 0;
    if (!cache->data || cache->data_capacity == 0) return 0;
    if (size > cache->data_capacity) size = cache->data_capacity;
    if (squashfs_expand_syscall_stack() != 0) return 0;
    mutex_lock(&squashfs_lock);
    pinned = sqfs_node_live_locked(node);
    if (pinned)
        __atomic_add_fetch(&node->ref_count, 1, __ATOMIC_ACQ_REL);
    sqfs_transfer_cache = pinned ? cache : NULL;
    *view = cache->data;
    result = pinned ? squashfs_vfs_read_unlocked(node, offset, size,
                                                 cache->data,
                                                 cache->data_capacity,
                                                 view) : 0;
    sqfs_transfer_cache = NULL;
    if (pinned)
        __atomic_sub_fetch(&node->ref_count, 1, __ATOMIC_ACQ_REL);
    mutex_unlock(&squashfs_lock);
    return result;
}

static void squashfs_vfs_open(vfs_node_t *node, uint64_t flags) {
    (void)node;
    (void)flags;
}

static void squashfs_vfs_close_unlocked(vfs_node_t *node) {
    squashfs_vfs_node_t *snode;
    uint8_t *cached_data;

    if (!node) return;
    if (!sqfs_node_live_locked(node)) return;
    snode = (squashfs_vfs_node_t *)node->private_data;
    if (!snode) return;
    if (node->ref_count > 0) return;
    if (!snode->cached) {
        sqfs_free_node(snode);
        return;
    }
    cached_data = __atomic_exchange_n(&snode->rd_cached_data, NULL,
                                      __ATOMIC_ACQ_REL);
    if (cached_data) {
        kfree(cached_data);
        snode->rd_cached_size = 0;
    }
}

static void squashfs_vfs_close(vfs_node_t *node) {
    mutex_lock(&squashfs_lock);
    squashfs_vfs_close_unlocked(node);
    mutex_unlock(&squashfs_lock);
}

static uint8_t *squashfs_read_directory_data(squashfs_vfs_node_t *snode, uint64_t *out_size) {
    uint64_t required;
    uint64_t block_offset;
    uint64_t written;
    uint64_t block_size;
    uint64_t copy_size;
    uint64_t on_disk_size;
    uint8_t *combined;
    uint8_t *block_data;
    uint16_t header;

    if (!snode || !out_size || snode->vfs.length <= 3) return NULL;
    required = snode->dir_block_offset + snode->vfs.length - 3;
    if (required == 0 || required > squashfs_ctx.size) return NULL;
    combined = (uint8_t *)kmalloc(required);
    if (!combined) return NULL;

    block_offset = squashfs_ctx.directory_table_start + snode->start_block;
    written = 0;
    while (written < required) {
        if (block_offset + 2 > squashfs_ctx.size) {
            kfree(combined);
            return NULL;
        }
        header = read_u16(squashfs_ctx.base + block_offset);
        on_disk_size = header & 0x7FFF;
        if (on_disk_size == 0 || block_offset + 2 + on_disk_size > squashfs_ctx.size) {
            kfree(combined);
            return NULL;
        }
        block_data = squashfs_read_metadata_block(block_offset, &block_size);
        if (!block_data) {
            kfree(combined);
            return NULL;
        }
        copy_size = block_size;
        if (copy_size > required - written) copy_size = required - written;
        memcpy(combined + written, block_data, copy_size);
        written += copy_size;
        kfree(block_data);
        block_offset += 2 + on_disk_size;
    }

    *out_size = written;
    return combined;
}

static uint8_t *squashfs_cache_directory_data(squashfs_vfs_node_t *snode,
                                               uint64_t *out_size) {
    uint8_t *cached_data;
    uint8_t *loaded_data;
    uint8_t *expected;
    uint64_t loaded_size;

    cached_data = __atomic_load_n(&snode->rd_cached_data, __ATOMIC_ACQUIRE);
    if (cached_data) {
        *out_size = __atomic_load_n(&snode->rd_cached_size, __ATOMIC_ACQUIRE);
        return cached_data;
    }

    loaded_data = squashfs_read_directory_data(snode, &loaded_size);
    if (!loaded_data) return NULL;
    __atomic_store_n(&snode->rd_cached_size, loaded_size, __ATOMIC_RELEASE);
    expected = NULL;
    if (!__atomic_compare_exchange_n(&snode->rd_cached_data, &expected,
                                     loaded_data, 0, __ATOMIC_RELEASE,
                                     __ATOMIC_ACQUIRE)) {
        kfree(loaded_data);
        cached_data = expected;
        *out_size = __atomic_load_n(&snode->rd_cached_size, __ATOMIC_ACQUIRE);
        return cached_data;
    }

    *out_size = loaded_size;
    return loaded_data;
}

static dirent_t *squashfs_vfs_readdir_unlocked(vfs_node_t *node, uint64_t index) {
    squashfs_vfs_node_t *snode;
    uint8_t *dir_data;
    uint64_t dir_size;
    uint64_t pos;
    uint64_t entry_count;
    squashfs_dir_header_t *hdr;
    uint64_t i;
    squashfs_dir_entry_t *entry;
    uint16_t actual_name_len;
    uint16_t copy_name_len;
    uint64_t dir_data_len;
    uint64_t end_pos;
    uint16_t group_remaining;
    uint32_t cur_inode_number;
    int in_group;
    dirent_t *dirent;

    if (!node || VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) return NULL;
    
    snode = (squashfs_vfs_node_t *)node->private_data;
    if (!snode) return NULL;
    dirent = &snode->rd_dirent;

    if (snode->vfs.length <= 3) return NULL;
    dir_data_len = snode->vfs.length - 3;

    dir_data = squashfs_cache_directory_data(snode, &dir_size);
    if (!dir_data) return NULL;

    end_pos = snode->dir_block_offset + dir_data_len;
    if (end_pos > dir_size) end_pos = dir_size;

    in_group = 0;
    if (index > 0 && index == snode->rd_last_index + 1 && snode->rd_last_pos > 0) {
        pos = snode->rd_last_pos;
        entry_count = snode->rd_last_entry_count;
        group_remaining = snode->rd_last_group_remaining;
        cur_inode_number = snode->rd_last_inode_number;
        if (group_remaining > 0) {
            in_group = 1;
        }
    } else {
        pos = snode->dir_block_offset;
        entry_count = 0;
        group_remaining = 0;
        cur_inode_number = 0;
    }

    if (in_group) {
        while (group_remaining > 0 && pos + sizeof(squashfs_dir_entry_t) <= end_pos) {
            entry = (squashfs_dir_entry_t *)(dir_data + pos);
            actual_name_len = entry->name_size + 1;
            if (pos + sizeof(squashfs_dir_entry_t) + actual_name_len > end_pos) {
                break;
            }

            if (entry_count == index) {
                copy_name_len = actual_name_len;
                if (vfs_dirent_set_name_n(dirent,
                        (const char *)(dir_data + pos + sizeof(squashfs_dir_entry_t)),
                        copy_name_len) != 0)
                    return NULL;
                dirent->inode = cur_inode_number + entry->inode_offset;
                switch (entry->type) {
                    case SQUASHFS_DIR_TYPE:
                    case SQUASHFS_LDIR_TYPE:
                        dirent->type = VFS_DIRECTORY;
                        break;
                    case SQUASHFS_SYMLINK_TYPE:
                    case SQUASHFS_LSYMLINK_TYPE:
                        dirent->type = VFS_SYMLINK;
                        break;
                    default:
                        dirent->type = VFS_FILE;
                        break;
                }
                snode->rd_last_index = index;
                snode->rd_last_pos = pos + sizeof(squashfs_dir_entry_t) + actual_name_len;
                snode->rd_last_entry_count = entry_count + 1;
                snode->rd_last_group_remaining = group_remaining - 1;
                snode->rd_last_inode_number = cur_inode_number;
                return dirent;
            }

            entry_count++;
            group_remaining--;
            pos += sizeof(squashfs_dir_entry_t) + actual_name_len;
        }
    }
    
    while (pos + sizeof(squashfs_dir_header_t) <= end_pos) {
        hdr = (squashfs_dir_header_t *)(dir_data + pos);
        pos += sizeof(squashfs_dir_header_t);
        
        for (i = 0; i <= hdr->count && pos + sizeof(squashfs_dir_entry_t) <= end_pos; i++) {
            entry = (squashfs_dir_entry_t *)(dir_data + pos);
            actual_name_len = entry->name_size + 1;
            if (pos + sizeof(squashfs_dir_entry_t) + actual_name_len > end_pos) {
                break;
            }
            
            if (entry_count == index) {
                copy_name_len = actual_name_len;
                if (vfs_dirent_set_name_n(dirent,
                        (const char *)(dir_data + pos + sizeof(squashfs_dir_entry_t)),
                        copy_name_len) != 0)
                    return NULL;
                dirent->inode = hdr->inode_number + entry->inode_offset;
                
                switch (entry->type) {
                    case SQUASHFS_DIR_TYPE:
                    case SQUASHFS_LDIR_TYPE:
                        dirent->type = VFS_DIRECTORY;
                        break;
                    case SQUASHFS_SYMLINK_TYPE:
                    case SQUASHFS_LSYMLINK_TYPE:
                        dirent->type = VFS_SYMLINK;
                        break;
                    default:
                        dirent->type = VFS_FILE;
                        break;
                }

                snode->rd_last_index = index;
                snode->rd_last_pos = pos + sizeof(squashfs_dir_entry_t) + actual_name_len;
                snode->rd_last_entry_count = entry_count + 1;
                snode->rd_last_group_remaining = hdr->count - i;
                snode->rd_last_inode_number = hdr->inode_number;
                
                return dirent;
            }
            
            entry_count++;
            pos += sizeof(squashfs_dir_entry_t) + actual_name_len;
        }
    }
    
    return NULL;
}

static dirent_t *squashfs_vfs_readdir(vfs_node_t *node, uint64_t index) {
    dirent_t *result;
    int pinned;

    if (squashfs_expand_syscall_stack() != 0) return NULL;
    mutex_lock(&squashfs_lock);
    pinned = sqfs_node_live_locked(node);
    if (pinned)
        __atomic_add_fetch(&node->ref_count, 1, __ATOMIC_ACQ_REL);
    result = pinned ? squashfs_vfs_readdir_unlocked(node, index) : NULL;
    if (pinned)
        __atomic_sub_fetch(&node->ref_count, 1, __ATOMIC_ACQ_REL);
    mutex_unlock(&squashfs_lock);
    return result;
}

typedef struct {
    uint64_t block;
    uint64_t offset;
    uint64_t size;
    uint64_t remaining;
    uint8_t *data;
    uint8_t *scratch;
    uint64_t scratch_phys;
    uint64_t scratch_pages;
} squashfs_dir_stream_t;

static int squashfs_dir_read(squashfs_dir_stream_t *stream, void *out,
                              uint64_t length) {
    uint8_t *dst;
    uint8_t *src;
    uint64_t stored;
    uint64_t chunk;
    uint64_t scratch_size;
    uint16_t header;
    int decoded;

    if (length > stream->remaining) return -1;
    dst = out;
    while (length) {
        if (!stream->data || stream->offset == stream->size) {
            if (stream->data) stream->offset = 0;
            if (squashfs_ctx.size < 2 ||
                stream->block > squashfs_ctx.size - 2) return -1;
            src = squashfs_ctx.base + stream->block;
            header = read_u16(src);
            stored = header & 0x7FFF;
            if (!stored || stored > squashfs_ctx.size - stream->block - 2)
                return -1;
            stream->block += stored + 2;
            if (header & 0x8000) {
                stream->data = src + 2;
                stream->size = stored;
            } else {
                scratch_size = 8192 + SQFS_DECOMP_PAD;
                if (!stream->scratch)
                    stream->scratch = sqfs_temp_alloc(scratch_size,
                        &stream->scratch_phys, &stream->scratch_pages);
                if (!stream->scratch) return -1;
                decoded = squashfs_decompress(src + 2, stored, stream->scratch,
                                              scratch_size, squashfs_ctx.compression_id);
                if (decoded <= 0) {
                    sqfs_decomp_failures++;
                    return -1;
                }
                if (decoded > 8192) {
                    sqfs_decomp_oversize++;
                    return -1;
                }
                if (decoded > 8192 - (int)SQFS_DECOMP_PAD) sqfs_decomp_padded++;
                stream->data = stream->scratch;
                stream->size = decoded;
            }
            if (stream->offset > stream->size) return -1;
            if (stream->offset == stream->size) continue;
        }
        chunk = stream->size - stream->offset;
        if (chunk > length) chunk = length;
        if (dst) {
            memcpy(dst, stream->data + stream->offset, chunk);
            dst += chunk;
        }
        stream->offset += chunk;
        stream->remaining -= chunk;
        length -= chunk;
    }
    return 0;
}

static vfs_node_t *squashfs_find_cached_dir(squashfs_vfs_node_t *snode,
                                             const char *name, size_t length) {
    const squashfs_dir_header_t *header;
    const squashfs_dir_entry_t *entry;
    const uint8_t *data;
    uint64_t remaining;
    uint64_t entry_length;
    uint64_t reference;
    uint64_t i;

    remaining = snode->vfs.length - 3;
    if (snode->dir_block_offset > snode->rd_cached_size ||
        remaining > snode->rd_cached_size - snode->dir_block_offset)
        return NULL;
    data = snode->rd_cached_data + snode->dir_block_offset;
    while (remaining >= sizeof(*header)) {
        header = (const squashfs_dir_header_t *)data;
        data += sizeof(*header);
        remaining -= sizeof(*header);
        for (i = 0; i <= header->count; i++) {
            if (remaining < sizeof(*entry)) return NULL;
            entry = (const squashfs_dir_entry_t *)data;
            data += sizeof(*entry);
            remaining -= sizeof(*entry);
            entry_length = (uint64_t)entry->name_size + 1;
            if (entry_length > remaining || entry_length > 256) return NULL;
            if (entry_length == length && !memcmp(data, name, length)) {
                reference = ((uint64_t)header->start_block << 16) | entry->offset;
                return squashfs_create_vfs_node(reference, name);
            }
            data += entry_length;
            remaining -= entry_length;
        }
    }
    return NULL;
}

static vfs_node_t *squashfs_vfs_finddir_unlocked(vfs_node_t *node, const char *name) {
    squashfs_vfs_node_t *snode;
    squashfs_dir_stream_t stream;
    squashfs_dir_header_t header;
    squashfs_dir_entry_t entry;
    char entry_name[256];
    size_t name_len;
    uint64_t entry_len;
    uint64_t inode_ref;
    uint64_t i;
    vfs_node_t *result;

    if (!node || !name || VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) return NULL;
    name_len = strlen(name);
    if (!name_len || name_len > sizeof(entry_name)) return NULL;
    snode = node->private_data;
    if (!snode || snode->vfs.length <= 3 ||
        squashfs_ctx.directory_table_start > squashfs_ctx.size ||
        snode->start_block > squashfs_ctx.size - squashfs_ctx.directory_table_start)
        return NULL;

    if (snode->rd_cached_data) {
        result = squashfs_find_cached_dir(snode, name, name_len);
        if (result) result->parent = node;
        return result;
    }
    memset(&stream, 0, sizeof(stream));
    stream.block = squashfs_ctx.directory_table_start + snode->start_block;
    stream.offset = snode->dir_block_offset;
    stream.remaining = snode->vfs.length - 3;
    result = NULL;
    while (stream.remaining) {
        if (squashfs_dir_read(&stream, &header, sizeof(header)) != 0) break;
        for (i = 0; i <= header.count; i++) {
            if (squashfs_dir_read(&stream, &entry, sizeof(entry)) != 0)
                goto out;
            entry_len = (uint64_t)entry.name_size + 1;
            if (entry_len > sizeof(entry_name) ||
                squashfs_dir_read(&stream, entry_len == name_len ? entry_name : NULL,
                                  entry_len) != 0)
                goto out;
            if (entry_len != name_len || memcmp(entry_name, name, name_len))
                continue;
            inode_ref = ((uint64_t)header.start_block << 16) | entry.offset;
            result = squashfs_create_vfs_node(inode_ref, name);
            if (result) result->parent = node;
            goto out;
        }
    }
out:
    if (stream.scratch)
        sqfs_temp_free(stream.scratch, stream.scratch_phys, stream.scratch_pages);
    return result;
}

static vfs_node_t *squashfs_vfs_finddir(vfs_node_t *node, const char *name) {
    vfs_node_t *result;
    int pinned;

    if (squashfs_expand_syscall_stack() != 0) return NULL;
    mutex_lock(&squashfs_lock);
    pinned = sqfs_node_live_locked(node);
    if (pinned)
        __atomic_add_fetch(&node->ref_count, 1, __ATOMIC_ACQ_REL);
    result = pinned ? squashfs_vfs_finddir_unlocked(node, name) : NULL;
    if (pinned)
        __atomic_sub_fetch(&node->ref_count, 1, __ATOMIC_ACQ_REL);
    mutex_unlock(&squashfs_lock);
    return result;
}

KERNEL_RESIDENT static vfs_node_t *squashfs_vfs_do_mount(const char *device, const char *mountpoint) {
    (void)device;
    (void)mountpoint;
    
    if (!squashfs_initialized || !squashfs_vfs_root) {
        printf("SQUASHFS: Not initialized\n");
        return NULL;
    }
    
    printf("SQUASHFS: Mounted on %s\n", mountpoint);
    return squashfs_vfs_root;
}

void KERNEL_INIT squashfs_init(uint64_t mod_start, uint64_t mod_end) {
    uint64_t mod_size;
    uint64_t start_page;
    uint64_t end_page;
    uint64_t phys;
    uint64_t virt;
    squashfs_super_t *super;
    squashfs_vfs_node_t *root_snode;

    mutex_init(&squashfs_lock);
    sqfs_read_inode = UINT64_MAX;
    mod_size = mod_end - mod_start;
    start_page = mod_start & ~0xFFF;
    end_page = (mod_end + 0xFFF) & ~0xFFF;
    squashfs_module_pages = (end_page - start_page) / PAGE_SIZE;
    KERNEL_INIT_LOG("SQUASHFS: Initializing from phys 0x%016lX - 0x%016lX (%lu bytes)\n",
           mod_start, mod_end, mod_size);
    
    if (mod_size < sizeof(squashfs_super_t)) {
        KERNEL_INIT_LOG("SQUASHFS: Image too small\n");
        return;
    }
    
    for (phys = start_page; phys < end_page; phys += 0x1000) {
        virt = phys + KERNEL_VMA;
        vmm_map_page(virt, phys, 0x003);
    }
    
    squashfs_ctx.base = (uint8_t *)(mod_start + KERNEL_VMA);
    squashfs_ctx.size = mod_size;
    
    super = (squashfs_super_t *)squashfs_ctx.base;
    
    if (super->magic != SQUASHFS_MAGIC && super->magic != SQUASHFS_MAGIC_SWAP) {
        KERNEL_INIT_LOG("SQUASHFS: Invalid magic 0x%08X (expected 0x%08X)\n",
               super->magic, SQUASHFS_MAGIC);
        return;
    }
    
    if (super->version_major != 4) {
        KERNEL_INIT_LOG("SQUASHFS: Unsupported version %u.%u (need 4.x)\n",
               super->version_major, super->version_minor);
        return;
    }
    
    squashfs_ctx.super = super;
    squashfs_ctx.block_size = super->block_size;
    squashfs_ctx.compression_id = super->compression_id;
    squashfs_ctx.inode_table_start = super->inode_table_start;
    squashfs_ctx.directory_table_start = super->directory_table_start;
    squashfs_ctx.fragment_table_start = super->fragment_table_start;
    squashfs_ctx.id_table_start = super->id_table_start;
    squashfs_ctx.fragment_count = super->fragment_entry_count;
    
    KERNEL_INIT_LOG("SQUASHFS: block_size=%u compression=%u inodes=%u\n",
           squashfs_ctx.block_size, squashfs_ctx.compression_id, super->inode_count);
    squashfs_vfs_root = squashfs_create_vfs_node(super->root_inode, "/");
    if (!squashfs_vfs_root) {
        KERNEL_INIT_LOG("SQUASHFS: Failed to create root node\n");
        return;
    }
    if (squashfs_vfs_root->private_data) {
        root_snode = (squashfs_vfs_node_t *)squashfs_vfs_root->private_data;
        root_snode->cached = 1;
        squashfs_vfs_root->flags &= ~(VFS_DYNAMIC | VFS_EMBEDDED);
    }
    
    squashfs_initialized = 1;
    KERNEL_INIT_LOG("SQUASHFS: Initialized successfully\n");
}

KERNEL_RESIDENT uint64_t squashfs_get_module_pages(void) {
    return squashfs_module_pages;
}

void KERNEL_INIT squashfs_vfs_register(void) {
    squashfs_fs_type.name = "squashfs";
    squashfs_fs_type.mount = squashfs_vfs_do_mount;
    squashfs_fs_type.unmount = NULL;
    squashfs_fs_type.mount_flags = vfs_readonly_mount_flags;
    squashfs_fs_type.next = NULL;
    
    vfs_register_fs(&squashfs_fs_type);
}

KERNEL_RESIDENT squashfs_context_t *squashfs_get_context(void) {
    if (!squashfs_initialized) {
        return NULL;
    }
    return &squashfs_ctx;
}
