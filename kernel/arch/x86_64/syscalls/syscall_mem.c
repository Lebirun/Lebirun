#include "syscall_defs.h"
#include <lebirun/ramfs.h>
#include <lebirun/devfs.h>
#include <lebirun/squashfs.h>
#include <lebirun/overlayfs.h>
#include <lebirun/smp.h>
#include <stdint.h>
#include <stddef.h>

extern void shm_prune_task(task_t *task);

#define PROT_NONE  0x0
#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4
#define MS_ASYNC 1
#define MS_INVALIDATE 2
#define MS_SYNC 4
#define MADV_NORMAL 0
#define MADV_RANDOM 1
#define MADV_SEQUENTIAL 2
#define MADV_WILLNEED 3
#define MADV_DONTNEED 4
#define MADV_FREE 8
#define MADV_REMOVE 9
#define MADV_DONTFORK 10
#define MADV_DOFORK 11
#define MADV_WIPEONFORK 18
#define MADV_KEEPONFORK 19
#define MAP_TYPE 0x0f
#define MAP_SHARED_VALIDATE 0x03
#define MAP_POPULATE 0x8000
#define MAP_NONBLOCK 0x10000
#define MAP_FIXED_NOREPLACE 0x100000

static int sys_msync(void *addr, size_t length, int flags);
static int sync_user_range(void *addr, size_t length, int flags,
                           int require_mapped);

static uint64_t mmap_pte_flags(int prot) {
    uint64_t flags;

    flags = VMM_PTE_PRESENT;
    if (prot != PROT_NONE) flags |= VMM_PTE_USER;
    if (prot & PROT_WRITE) flags |= VMM_PTE_WRITE;
    if (!(prot & PROT_EXEC)) flags |= VMM_PTE_NX;
    return flags;
}

static uint64_t align_up_u64(uint64_t v, uint64_t align) {
    if (!align) return v;
    return (v + align - 1u) & ~(align - 1u);
}

static int user_mmap_range_valid(uint64_t addr, uint64_t end) {
    if (addr >= USER_DYNAMIC_BASE && end < USER_DYNAMIC_LIMIT) return 1;
    return addr >= USER_HIGH_DYNAMIC_BASE && end < USER_HIGH_DYNAMIC_LIMIT;
}

static int user_range_free_pages(uint64_t addr, uint64_t size,
                                 uint64_t allow_base,
                                 uint64_t allow_size) {
    uint64_t end;
    uint64_t page;
    uint64_t last;
    uint64_t allow_end;
    uint64_t range_end;
    uint64_t area_end;
    int i;

    if (!current_task) return 0;
    if (size == 0) return 1;
    end = addr + size - 1;
    if (end < addr) return 0;
    range_end = end + 1;
    allow_end = allow_base + allow_size;
    for (i = 0; i < current_task->vm->file_map_count; i++) {
        area_end = current_task->vm->file_maps[i].vaddr +
                   current_task->vm->file_maps[i].memsz;
        if (area_end < current_task->vm->file_maps[i].vaddr) return 0;
        if (addr >= area_end || range_end <= current_task->vm->file_maps[i].vaddr)
            continue;
        if (allow_size != 0 &&
            current_task->vm->file_maps[i].vaddr >= allow_base &&
            area_end <= allow_end) continue;
        return 0;
    }
    if (addr < align_up_u64(current_task->vm->user_brk, PAGE_SIZE) &&
        range_end > current_task->vm->user_brk_start &&
        !(allow_size != 0 && addr >= allow_base && range_end <= allow_end))
        return 0;
    page = addr & ~(PAGE_SIZE - 1u);
    last = end & ~(PAGE_SIZE - 1u);
    for (;;) {
        if (vmm_get_phys_in_pml4(current_task->pml4_phys, page) != 0 &&
            !(allow_size != 0 && page >= allow_base && page < allow_end))
            return 0;
        if (page == last) break;
        page += PAGE_SIZE;
    }
    return 1;
}

static uint64_t user_mmap_auto_base(uint64_t next, uint64_t size) {
    uint64_t cursor;
    uint64_t base;

    if (size == 0 || size > USER_HIGH_DYNAMIC_LIMIT - USER_HIGH_DYNAMIC_BASE)
        return 0;
    if (next >= USER_HIGH_DYNAMIC_BASE && next <= USER_HIGH_DYNAMIC_LIMIT) {
        cursor = next & ~(PAGE_SIZE - 1u);
        while (cursor >= USER_HIGH_DYNAMIC_BASE + size) {
            base = cursor - size;
            if (user_range_free_pages(base, size, 0, 0)) return base;
            cursor -= PAGE_SIZE;
        }
        return 0;
    }
    cursor = next;
    if (cursor <= USER_DYNAMIC_BASE || cursor > USER_DYNAMIC_LIMIT)
        cursor = USER_DYNAMIC_LIMIT;
    cursor &= ~(PAGE_SIZE - 1u);
    while (cursor >= USER_DYNAMIC_BASE + size) {
        base = cursor - size;
        if (user_range_free_pages(base, size, 0, 0)) return base;
        cursor -= PAGE_SIZE;
    }
    cursor = USER_HIGH_DYNAMIC_LIMIT & ~(PAGE_SIZE - 1u);
    while (cursor >= USER_HIGH_DYNAMIC_BASE + size) {
        base = cursor - size;
        if (user_range_free_pages(base, size, 0, 0)) return base;
        cursor -= PAGE_SIZE;
    }
    return 0;
}

#define user_range_mapped_mem(addr, size) \
    syscall_user_range_present((addr), (size), 1, 0)

static int user_range_covered_by_vmas(uint64_t addr, uint64_t size) {
    uint64_t end;
    uint64_t position;
    uint64_t area_end;
    int found;
    int i;

    if (!current_task) return 0;
    if (size == 0) return 1;
    end = addr + size;
    if (end < addr || end > KERNEL_VMA) return 0;
    position = addr;
    while (position < end) {
        found = 0;
        for (i = 0; i < current_task->vm->file_map_count; i++) {
            area_end = current_task->vm->file_maps[i].vaddr +
                       current_task->vm->file_maps[i].memsz;
            if (position < current_task->vm->file_maps[i].vaddr ||
                position >= area_end) continue;
            position = area_end < end ? area_end : end;
            found = 1;
            break;
        }
        if (!found) return 0;
    }
    return 1;
}

static int user_range_free_mem(uint64_t addr, uint64_t size, uint64_t allow_base, uint64_t allow_size) {
    uint64_t end;

    if (!current_task) return 0;
    if (size == 0) return 1;
    end = addr + size - 1;
    if (end < addr) return 0;
    if (!user_mmap_range_valid(addr, end)) return 0;
    return user_range_free_pages(addr, size, allow_base, allow_size);
}

static int map_user_pages(uint64_t base, uint64_t size, uint64_t flags) {
    uint64_t count;

    count = vmm_map_range_in_pml4(current_task->pml4_phys, base, size, flags);
    if (!count) return -ENOMEM;
    current_task->vm->user_pages_count += count;
    return 0;
}

static int64_t sys_brk(uint64_t addr, const char *unused, int unused2) {
    uint64_t requested;
    uint64_t current_brk;
    uint64_t newbrk;
    uint64_t old_page_end;
    uint64_t shrink_page_end;

    (void)unused; (void)unused2;
    
    if (!current_task) {
        return -1;
    }
    
    requested = (uint64_t)addr;
    current_brk = current_task->vm->user_brk;
    
    if (requested == 0) {
        return (int64_t)current_brk;
    }

    if (requested < current_task->vm->user_brk_start ||
        requested > USER_DYNAMIC_LIMIT) {
        return (int64_t)current_brk;
    }
    if (!task_data_allows(current_task, requested)) return (int64_t)current_brk;
    
    if (requested < current_brk) {
        old_page_end = align_up_u64(current_brk, PAGE_SIZE);
        shrink_page_end = align_up_u64(requested, PAGE_SIZE);
        if (old_page_end > shrink_page_end) {
            if (task_unmap_vm_areas(current_task, shrink_page_end,
                                    old_page_end - shrink_page_end) != 0)
                return (int64_t)current_brk;
            task_release_user_range(current_task, shrink_page_end, old_page_end);
        }
        current_task->vm->user_brk = requested;
        return (int64_t)requested;
    }
    
    newbrk = align_up_u64(requested, PAGE_SIZE);
    
    if (newbrk > USER_DYNAMIC_LIMIT) {
        return (int64_t)current_brk;
    }
    
    old_page_end = align_up_u64(current_brk, PAGE_SIZE);
    if (newbrk > old_page_end) {
        if (!user_range_free_pages(old_page_end,
                                   newbrk - old_page_end, 0, 0))
            return (int64_t)current_brk;
        if (!task_memory_allows(current_task, newbrk - old_page_end)) {
            return (int64_t)current_brk;
        }
    }
    
    current_task->vm->user_brk = requested;
    return (int64_t)requested;
}

static int64_t sys_mmap(int a1, const char *a2, int a3) {
    uint64_t length;
    uint64_t size;
    uint64_t base;
    registers_t *r;

    (void)a2; (void)a3;
    if (!current_task) return -EINVAL;

    length = 0;

    if (current_task->syscall_frame) {
        r = current_task->syscall_frame;
        length = r->rcx;
    } else {
        length = (uint64_t)a1;
    }

    if (length == 0) return -EINVAL;

    size = align_up_u64(length, 0x1000u);
    if (size == 0) return -EINVAL;
    if (!task_memory_allows(current_task, size)) return -ENOMEM;

    base = user_mmap_auto_base(current_task->vm->mmap_next_addr, size);
    if (!base) return -ENOMEM;

    if (base + size < base || base + size >= KERNEL_VMA) return -EINVAL;
    if (!user_range_free_mem(base, size, 0, 0)) return -EINVAL;
    current_task->vm->mmap_next_addr = base;

    if (task_add_vm_area(current_task, NULL, base, size, 0, 0,
                         0x7 | VMM_PTE_NX,
                         TASK_VMA_PRIVATE | TASK_VMA_ANONYMOUS) != 0) {
        task_release_user_range(current_task, base, base + size);
        return -ENOMEM;
    }

    return (int64_t)base;
}

static int64_t sys_mmap2(void *addr, size_t length, int prot, int flags, int fd, int64_t pgoffset) {
    uint64_t size;
    uint64_t base;
    vfs_node_t *fnode;
    uint64_t file_off;
    framebuffer_t *fb_dev;
    uint64_t fb_phys_base;
    uint64_t fb_total;
    uint64_t fb_num_pages;
    uint64_t fb_offset;
    uint64_t pi;
    uint64_t page;
    task_fd_t *tfd;
    uint64_t pte_flags;
    uint32_t vma_map_flags;
    vfs_node_t *vma_node;
    uint64_t vma_file_size;
    uint64_t vma_offset;
    int result;
    
    if (length == 0 || !current_task) return -EINVAL;
    if (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) return -EINVAL;
    if ((prot & (PROT_WRITE | PROT_EXEC)) ==
        (PROT_WRITE | PROT_EXEC)) return -EACCES;
    pte_flags = mmap_pte_flags(prot);
    if ((flags & MAP_TYPE) == MAP_SHARED_VALIDATE) {
        if (flags & ~(MAP_SHARED_VALIDATE | 0x10 | 0x20 | 0x4000 |
                      MAP_POPULATE | MAP_NONBLOCK | MAP_FIXED_NOREPLACE))
            return -EOPNOTSUPP;
        flags = (flags & ~MAP_TYPE) | 0x1;
    } else if ((flags & MAP_TYPE) != 0x1 && (flags & MAP_TYPE) != 0x2) {
        return -EINVAL;
    }
    if (!(flags & 0x20) && fd < 0) return -EBADF;
    if (!(flags & 0x20) && pgoffset < 0) return -EINVAL;
    vma_map_flags = (flags & 0x1) ? TASK_VMA_SHARED : TASK_VMA_PRIVATE;
    if (flags & 0x1) pte_flags |= VMM_PTE_SHARED;
    if (fd < 0 || (flags & 0x20)) vma_map_flags |= TASK_VMA_ANONYMOUS;
    else vma_map_flags |= TASK_VMA_FILE;
    vma_map_flags |= TASK_VMA_MAYWRITE;
    vma_node = NULL;
    vma_file_size = 0;
    vma_offset = 0;
    tfd = NULL;
    if (!(flags & 0x20)) {
        tfd = task_fd_get(current_task, fd);
        if (!tfd || !tfd->in_use || !tfd->node) return -EBADF;
        if (tfd->type != FD_TYPE_FILE) return -ENODEV;
        if ((tfd->flags & 0x3) == VFS_O_WRONLY) return -EACCES;
        if (VFS_GET_TYPE(((vfs_node_t *)tfd->node)->flags) == VFS_DIRECTORY)
            return -ENODEV;
        if ((tfd->flags & 0x3) == VFS_O_RDONLY)
            vma_map_flags &= ~TASK_VMA_MAYWRITE;
        if ((prot & PROT_EXEC) &&
            (vfs_get_mount_flags_for_node((vfs_node_t *)tfd->node) &
             VFS_MS_NOEXEC)) return -EACCES;
        if ((flags & 0x1) && (prot & PROT_WRITE) &&
            ((tfd->flags & 0x3) == VFS_O_RDONLY)) return -EACCES;
        if ((prot & PROT_WRITE) && (flags & 0x1) && tfd->node &&
            ramfs_node_has_seal((vfs_node_t *)tfd->node, 0x0018u))
            return -EPERM;
    }

    size = align_up_u64(length, PAGE_SIZE);

    if (tfd && (uint64_t)pgoffset > (UINT64_MAX - size) / PAGE_SIZE)
        return -EOVERFLOW;
    if (size == 0 || size < length) return -EINVAL;
    if (!task_memory_allows(current_task, size)) return -ENOMEM;

    fb_dev = NULL;
    fb_offset = 0;
    fb_total = 0;
    if (tfd && devfs_is_fb(tfd->node)) {
        if ((prot & PROT_WRITE) && (tfd->flags & 3) == VFS_O_RDONLY)
            return -EACCES;
        fb_dev = fb_get();
        if (!fb_dev || !fb_dev->phys_addr) return -ENODEV;
        fb_offset = (uint64_t)pgoffset * PAGE_SIZE;
        fb_total = (uint64_t)fb_dev->pitch * fb_dev->height;
        if (fb_offset >= fb_total ||
            size > align_up_u64(fb_total - fb_offset, PAGE_SIZE))
            return -EINVAL;
    }

    if (flags & (0x10 | MAP_FIXED_NOREPLACE)) {
        if ((uint64_t)addr & 0xFFFu) return -EINVAL;
        base = (uint64_t)addr;
    } else {
        base = (uint64_t)(uintptr_t)addr & ~(PAGE_SIZE - 1);
        if (!base || base + size < base ||
            !user_mmap_range_valid(base, base + size - 1) ||
            !user_range_free_mem(base, size, 0, 0)) {
            base = user_mmap_auto_base(current_task->vm->mmap_next_addr, size);
            if (!base) return -ENOMEM;
            current_task->vm->mmap_next_addr = base;
        }
    }

    if (base < 0x1000) return -EPERM;
    if (base + size < base || base + size >= KERNEL_VMA) return -EINVAL;
    if (!user_mmap_range_valid(base, base + size - 1)) return -EINVAL;
    if ((flags & MAP_FIXED_NOREPLACE) &&
        !user_range_free_mem(base, size, 0, 0)) return -EEXIST;
    if ((flags & (0x10 | MAP_FIXED_NOREPLACE)) && base < current_task->vm->user_brk &&
        base + size > current_task->vm->user_brk_start) return -EINVAL;
    if ((flags & 0x10) && !(flags & MAP_FIXED_NOREPLACE) && base < KERNEL_VMA) {
        result = sync_user_range((void *)(uintptr_t)base, size, MS_ASYNC, 0);
        if (result < 0) return result;
        if (task_reserve_vm_areas(current_task, 1) != 0) return -ENOMEM;
        if (task_unmap_vm_areas(current_task, base, size) != 0)
            return -ENOMEM;
        task_release_user_range(current_task, base, base + size);
    } else if (!user_range_free_mem(base, size, 0, 0)) {
        return -EINVAL;
    }
    if (prot == PROT_NONE && ((flags & 0x1) || !(flags & 0x20)))
        current_task->vm->protnone = 1;

    if (fb_dev) {
        fnode = tfd->node;
        fb_phys_base = fb_dev->phys_addr + fb_offset;
        fb_num_pages = size / PAGE_SIZE;
        for (pi = 0; pi < fb_num_pages; pi++) {
            if (vmm_map_page_in_pml4(current_task->pml4_phys,
                base + pi * PAGE_SIZE, fb_phys_base + pi * PAGE_SIZE,
                pte_flags | VMM_PTE_NOFREE) != 0) {
                task_release_user_range(current_task, base, base + pi * PAGE_SIZE);
                return -ENOMEM;
            }
        }
        if (task_add_vm_area(current_task, fnode, base, size,
                             fb_total - fb_offset, fb_offset,
                             pte_flags | VMM_PTE_NOFREE,
                             TASK_VMA_SHARED | TASK_VMA_DEVICE |
                             (vma_map_flags & TASK_VMA_MAYWRITE)) != 0) {
            task_release_user_range(current_task, base, base + size);
            return -ENOMEM;
        }
        return (int64_t)base;
    }

    if (fd >= 0 && tfd && tfd->in_use && tfd->node) {
        fnode = (vfs_node_t *)tfd->node;
        if (!devfs_is_fb(fnode)) {
            file_off = (uint64_t)pgoffset * 4096;
            vma_node = fnode;
            if (VFS_GET_TYPE(fnode->flags) == VFS_FILE)
                vma_map_flags |= TASK_VMA_MMAP_FILE;
            vma_file_size = (vma_map_flags & TASK_VMA_MMAP_FILE) ? size : length;
            vma_offset = file_off;
        }
    }

    if (!vma_node && (flags & 0x1) && map_user_pages(base, size, pte_flags) < 0) {
        task_memory_pressure_reclaim_now();
        if (map_user_pages(base, size, pte_flags) < 0) return -ENOMEM;
    }

    if (task_add_vm_area(current_task, vma_node, base, size,
                         vma_file_size, vma_offset, pte_flags,
                         vma_map_flags) != 0) {
        task_release_user_range(current_task, base, base + size);
        return -ENOMEM;
    }

    if ((flags & (MAP_POPULATE | MAP_NONBLOCK)) == MAP_POPULATE &&
        prot != PROT_NONE && (vma_node || !(flags & 0x1))) {
        for (page = base; page < base + size; page += PAGE_SIZE) {
            if (vma_node) task_handle_file_page_fault(current_task, page);
            else task_handle_anon_page_fault(current_task, page, prot & PROT_WRITE);
        }
    }

    return (int64_t)base;
}

static int sys_munmap(void *addr, size_t length) {
    uint64_t base;
    uint64_t size;
    uint64_t end;

    if (!current_task) return -EINVAL;
    base = (uint64_t)addr;
    if (base & 0xFFF) return -EINVAL;
    if (length == 0) return -EINVAL;
    if (base >= KERNEL_VMA) return -EINVAL;

    size = align_up_u64(length, PAGE_SIZE);
    if (size == 0 || size < length) return -EINVAL;
    end = base + size;
    if (end < base) return -EINVAL;
    if (end > KERNEL_VMA) end = KERNEL_VMA;

    if (sync_user_range(addr, end - base, MS_ASYNC, 0) < 0) return -EIO;
    if (task_reserve_vm_areas(current_task, 1) != 0) return -ENOMEM;

    if (end > base && task_unmap_vm_areas(current_task, base,
                                           end - base) != 0) {
        return -ENOMEM;
    }

    if (end > base) {
        task_release_user_range(current_task, base, end);
    }

    if (base == current_task->vm->mmap_next_addr &&
            user_mmap_range_valid(base, end - 1)) {
        current_task->vm->mmap_next_addr = end;
    }

    return 0;
}

static int sys_mprotect(void *addr, size_t length, int prot) {
    uint64_t base;
    uint64_t size;
    uint64_t end;
    uint64_t area_end;
    uint64_t heap_start;
    uint64_t heap_end;
    uint64_t position;
    uint64_t next;
    uint64_t page;
    uint64_t pte_flags;
    uint64_t current_flags;
    uint64_t page_flags;
    uint64_t phys;
    int i;
    int reserve;
    int changed;

    if (!current_task) return -EINVAL;
    base = (uint64_t)(uintptr_t)addr;
    if (base & 0xFFFu) return -EINVAL;
    if (prot & ~7) return -EINVAL;
    if ((prot & (PROT_WRITE | PROT_EXEC)) ==
        (PROT_WRITE | PROT_EXEC)) return -EACCES;
    if (length == 0) return 0;
    size = align_up_u64(length, PAGE_SIZE);
    if (!size || size < length || base >= KERNEL_VMA || base + size < base ||
            base + size > KERNEL_VMA) return -EINVAL;
    end = base + size;
    for (i = 0; i < current_task->vm->file_map_count; i++) {
        area_end = current_task->vm->file_maps[i].vaddr +
                   current_task->vm->file_maps[i].memsz;
        if (end <= current_task->vm->file_maps[i].vaddr || base >= area_end)
            continue;
        if ((prot & PROT_WRITE) &&
            (current_task->vm->file_maps[i].map_flags & TASK_VMA_SHARED)) {
            if (!(current_task->vm->file_maps[i].map_flags & TASK_VMA_MAYWRITE))
                return -EACCES;
            if (current_task->vm->file_maps[i].node &&
                ramfs_node_has_seal(current_task->vm->file_maps[i].node,
                                    0x0018u)) return -EACCES;
        }
    }
    if (prot & PROT_EXEC) {
        for (i = 0; i < current_task->vm->file_map_count; i++) {
            area_end = current_task->vm->file_maps[i].vaddr +
                       current_task->vm->file_maps[i].memsz;
            if (end <= current_task->vm->file_maps[i].vaddr ||
                base >= area_end || !current_task->vm->file_maps[i].node)
                continue;
            if (vfs_get_mount_flags_for_node(current_task->vm->file_maps[i].node) &
                VFS_MS_NOEXEC) return -EACCES;
        }
    }
    heap_start = current_task->vm->user_brk_start;
    heap_end = align_up_u64(current_task->vm->user_brk, PAGE_SIZE);
    if (base < heap_end && end > heap_start && heap_start < heap_end) {
        if ((base < heap_start && !user_range_covered_by_vmas(base, heap_start - base)) ||
            (end > heap_end && !user_range_covered_by_vmas(heap_end, end - heap_end)))
            return -ENOMEM;
        if (heap_start < base) heap_start = base;
        if (heap_end > end) heap_end = end;
        reserve = 3;
        for (i = 0; i < current_task->vm->file_map_count; i++) {
            position = current_task->vm->file_maps[i].vaddr;
            if (position >= heap_start && position < heap_end) reserve++;
        }
        if (task_reserve_vm_areas(current_task, reserve) != 0)
            return -ENOMEM;
        for (position = heap_start; position < heap_end; position = next) {
            next = heap_end;
            for (i = 0; i < current_task->vm->file_map_count; i++) {
                area_end = current_task->vm->file_maps[i].vaddr;
                if (position >= area_end && position <
                    area_end + current_task->vm->file_maps[i].memsz) {
                    next = area_end + current_task->vm->file_maps[i].memsz;
                    break;
                }
                if (area_end > position && area_end < next) next = area_end;
            }
            if (i == current_task->vm->file_map_count &&
                task_add_vm_area(current_task, NULL, position, next - position,
                                 0, 0, mmap_pte_flags(PROT_READ | PROT_WRITE),
                                 TASK_VMA_PRIVATE | TASK_VMA_ANONYMOUS |
                                 TASK_VMA_MAYWRITE | TASK_VMA_BRK) != 0) return -ENOMEM;
        }
    } else if (!user_range_covered_by_vmas(base, size)) {
        return -ENOMEM;
    }
    pte_flags = mmap_pte_flags(prot);
    if (task_protect_vm_areas(current_task, base, size, pte_flags) != 0)
        return -ENOMEM;
    changed = 0;
    for (page = base; page < end; page = next) {
        phys = vmm_get_page_and_next(current_task->pml4_phys, page,
                                     &current_flags, &next);
        if (!phys) continue;
        if (prot == PROT_NONE) current_task->vm->protnone = 1;
        page_flags = pte_flags;
        if ((pte_flags & VMM_PTE_WRITE) &&
            !(current_flags & VMM_PTE_SHARED)) {
            if (current_flags & VMM_PTE_NOFREE) {
                page_flags &= ~VMM_PTE_WRITE;
            } else if ((current_flags & VMM_PTE_COW) || pfa_ref_get(phys) > 1) {
                page_flags = (page_flags & ~VMM_PTE_WRITE) | VMM_PTE_COW;
            }
        }
        if ((pte_flags & VMM_PTE_WRITE) && (current_flags & VMM_PTE_SHARED) &&
            pfa_mapped_file_dirty(phys) == 0)
            page_flags &= ~VMM_PTE_WRITE;
        if (vmm_protect_page_in_pml4(current_task->pml4_phys, page,
                                     page_flags) < 0) {
            if (changed) smp_tlb_flush_sync(current_task->pml4_phys);
            return -ENOMEM;
        }
        changed = 1;
    }
    if (changed && smp_tlb_flush_sync(current_task->pml4_phys) < 0)
        return -EAGAIN;
    return 0;
}

static void *sys_mremap(void *old_addr, size_t old_size, size_t new_size,
                         int flags, void *new_addr) {
    task_file_map_t original;
    uint64_t old_base;
    uint64_t old_len;
    uint64_t size;
    uint64_t base;
    uint64_t offset;
    uint64_t physical;
    uint64_t page_flags;
    uint64_t mapped_end;
    int index;
    int shared_growth;
    int result;
    int i;

    if (!current_task || !old_addr || !old_size || !new_size)
        return (void *)(long)-EINVAL;
    if ((flags & ~3) || ((flags & 2) && !(flags & 1)))
        return (void *)(long)-EINVAL;
    old_base = (uint64_t)(uintptr_t)old_addr;
    if (old_base & (PAGE_SIZE - 1)) return (void *)(long)-EINVAL;
    old_len = align_up_u64(old_size, PAGE_SIZE);
    size = align_up_u64(new_size, PAGE_SIZE);
    if (!old_len || !size || old_len < old_size || size < new_size ||
        old_base + old_len < old_base) return (void *)(long)-EINVAL;
    index = -1;
    for (i = 0; i < current_task->vm->file_map_count; i++) {
        if (old_base >= current_task->vm->file_maps[i].vaddr &&
            old_base + old_len <= current_task->vm->file_maps[i].vaddr +
                                  current_task->vm->file_maps[i].memsz) {
            index = i;
            break;
        }
    }
    if (index < 0) return (void *)(long)-EFAULT;
    original = current_task->vm->file_maps[index];
    if (original.map_flags & (TASK_VMA_DEVICE | TASK_VMA_SHM | TASK_VMA_BRK))
        return (void *)(long)-EINVAL;
    if (original.map_flags & TASK_VMA_MMAP_FILE) {
        offset = old_base - original.vaddr;
        if (offset > UINT64_MAX - original.offset ||
            size > UINT64_MAX - original.offset - offset)
            return (void *)(long)-EOVERFLOW;
    }
    if (size < old_len &&
        (original.map_flags & (TASK_VMA_FILE | TASK_VMA_SHARED)) ==
        (TASK_VMA_FILE | TASK_VMA_SHARED)) {
        result = sync_user_range((void *)(uintptr_t)(old_base + size),
                                 old_len - size, MS_ASYNC, 0);
        if (result < 0) return (void *)(long)result;
    }
    if (!(flags & 2) && size <= old_len) {
        if (size < old_len) {
            if (task_reserve_vm_areas(current_task, 2) != 0)
                return (void *)(long)-ENOMEM;
            index = task_isolate_vm_area(current_task, old_base, old_len);
            if (index < 0) return (void *)(long)-EFAULT;
            current_task->vm->file_maps[index].memsz = size;
            if (current_task->vm->file_maps[index].filesz > size)
                current_task->vm->file_maps[index].filesz = size;
            task_release_user_range(current_task, old_base + size, old_base + old_len);
        }
        return old_addr;
    }
    if (size > old_len && !task_memory_allows(current_task, size - old_len))
        return (void *)(long)-ENOMEM;
    base = old_base;
    if (flags & 2) {
        base = (uint64_t)(uintptr_t)new_addr;
        if ((base & (PAGE_SIZE - 1)) ||
            (base < old_base + old_len && old_base < base + size) ||
            (base < current_task->vm->user_brk &&
             current_task->vm->user_brk_start < base + size))
            return (void *)(long)-EINVAL;
    } else if (!user_range_free_mem(old_base + old_len, size - old_len, 0, 0)) {
        if (!(flags & 1)) return (void *)(long)-ENOMEM;
        base = user_mmap_auto_base(current_task->vm->mmap_next_addr, size);
        if (!base) return (void *)(long)-ENOMEM;
    }
    if (base + size < base || !user_mmap_range_valid(base, base + size - 1))
        return (void *)(long)-EINVAL;
    if (task_reserve_vm_areas(current_task, 3) != 0)
        return (void *)(long)-ENOMEM;
    shared_growth = size > old_len &&
                    (original.map_flags & TASK_VMA_SHARED) &&
                    (original.map_flags & TASK_VMA_ANONYMOUS);
    if (base != old_base) {
        if (flags & 2) {
            if (sys_munmap((void *)(uintptr_t)base, size) < 0 &&
                !user_range_free_mem(base, size, 0, 0))
                return (void *)(long)-ENOMEM;
        }
        if (!user_range_free_mem(base, size, 0, 0)) return (void *)(long)-ENOMEM;
        if (shared_growth && map_user_pages(base + old_len, size - old_len,
                                            original.flags) < 0)
            return (void *)(long)-ENOMEM;
        mapped_end = old_len < size ? old_len : size;
        for (offset = 0; offset < mapped_end; offset += PAGE_SIZE) {
            physical = vmm_get_phys_in_pml4(current_task->pml4_phys,
                                             old_base + offset);
            if (!physical) continue;
            page_flags = vmm_get_flags_in_pml4(current_task->pml4_phys,
                                               old_base + offset);
            if (vmm_map_page_in_pml4(current_task->pml4_phys, base + offset,
                                     physical, page_flags) < 0) {
                while (offset) {
                    offset -= PAGE_SIZE;
                    vmm_unmap_page_in_pml4(current_task->pml4_phys, base + offset);
                }
                vmm_prune_user_range(current_task->pml4_phys, base, mapped_end);
                if (shared_growth)
                    task_release_user_range(current_task, base + old_len, base + size);
                return (void *)(long)-ENOMEM;
            }
        }
        index = task_isolate_vm_area(current_task, old_base, old_len);
        if (index < 0) {
            for (offset = 0; offset < mapped_end; offset += PAGE_SIZE)
                vmm_unmap_page_in_pml4(current_task->pml4_phys, base + offset);
            vmm_prune_user_range(current_task->pml4_phys, base, mapped_end);
            if (shared_growth)
                task_release_user_range(current_task, base + old_len, base + size);
            return (void *)(long)-EFAULT;
        }
        for (offset = 0; offset < mapped_end; offset += PAGE_SIZE)
            vmm_unmap_page_in_pml4(current_task->pml4_phys, old_base + offset);
        vmm_user_tlb_sync(current_task->pml4_phys);
        if (size < old_len)
            task_release_user_range(current_task, old_base + size, old_base + old_len);
        vmm_prune_user_range(current_task->pml4_phys, old_base, old_len);
    }
    if (base == old_base && shared_growth &&
        map_user_pages(base + old_len, size - old_len, original.flags) < 0)
        return (void *)(long)-ENOMEM;
    if (base == old_base) {
        index = task_isolate_vm_area(current_task, old_base, old_len);
        if (index < 0) {
            if (shared_growth)
                task_release_user_range(current_task, base + old_len, base + size);
            return (void *)(long)-EFAULT;
        }
    }
    current_task->vm->file_maps[index].vaddr = base;
    current_task->vm->file_maps[index].memsz = size;
    if (original.map_flags & TASK_VMA_FILE)
        current_task->vm->file_maps[index].filesz = size;
    else if (current_task->vm->file_maps[index].filesz > size)
        current_task->vm->file_maps[index].filesz = size;
    if (base < current_task->vm->mmap_next_addr) current_task->vm->mmap_next_addr = base;
    return (void *)(uintptr_t)base;
}

static int sys_madvise(void *addr, size_t length, int advice) {
    uint64_t base;
    uint64_t size;
    uint64_t end;
    uint64_t page;
    uint64_t start;
    uint64_t stop;
    task_file_map_t *map;
    uint32_t set;
    uint32_t clear;
    int result;
    int i;

    base = (uint64_t)(uintptr_t)addr;
    if (base & 0xFFFu) return -EINVAL;
    if (length > 0 && (base >= KERNEL_VMA || base + length < base ||
            base + length > KERNEL_VMA)) return -ENOMEM;

    if (!((advice >= 0 && advice <= 4) ||
            (advice >= 8 && advice <= 21) ||
            (advice >= 100 && advice <= 101))) return -EINVAL;
    if (length == 0)
        return 0;
    if (!current_task) return -ESRCH;
    size = align_up_u64(length, PAGE_SIZE);
    if (size == 0 || size < length || base + size < base ||
        base + size > KERNEL_VMA) return -ENOMEM;
    end = base + size;
    if (advice == MADV_REMOVE) {
        if (!user_range_covered_by_vmas(base, size)) return -ENOMEM;
        for (i = 0; i < current_task->vm->file_map_count; i++) {
            map = &current_task->vm->file_maps[i];
            if (end <= map->vaddr || base >= map->vaddr + map->memsz) continue;
            if (!(map->map_flags & TASK_VMA_SHARED) ||
                !(map->flags & VMM_PTE_WRITE)) return -EACCES;
            if (!map->node) return -EOPNOTSUPP;
            if (vfs_get_mount_flags_for_node(map->node) & VFS_MS_RDONLY) return -EROFS;
            if (ramfs_node_has_seal(map->node, 0x0018u)) return -EPERM;
        }
        for (i = 0; i < current_task->vm->file_map_count; i++) {
            map = &current_task->vm->file_maps[i];
            start = base > map->vaddr ? base : map->vaddr;
            stop = end < map->vaddr + map->memsz ? end : map->vaddr + map->memsz;
            if (start >= stop) continue;
            result = ramfs_zero_range(map->node, map->offset + start - map->vaddr,
                                      stop - start);
            if (result < 0) return ramfs_err_to_errno(result);
        }
        return 0;
    }
    if (advice == MADV_DONTFORK || advice == MADV_DOFORK ||
        advice == MADV_WIPEONFORK || advice == MADV_KEEPONFORK) {
        if (!user_range_covered_by_vmas(base, size)) return -ENOMEM;
        if (advice == MADV_WIPEONFORK) {
            for (i = 0; i < current_task->vm->file_map_count; i++) {
                if (end <= current_task->vm->file_maps[i].vaddr ||
                    base >= current_task->vm->file_maps[i].vaddr +
                            current_task->vm->file_maps[i].memsz) continue;
                if (!(current_task->vm->file_maps[i].map_flags & TASK_VMA_ANONYMOUS) ||
                    (current_task->vm->file_maps[i].map_flags & TASK_VMA_SHARED))
                    return -EINVAL;
            }
        }
        set = 0;
        clear = 0;
        if (advice == MADV_DONTFORK) set = TASK_VMA_DONTFORK;
        if (advice == MADV_DOFORK) clear = TASK_VMA_DONTFORK;
        if (advice == MADV_WIPEONFORK) set = TASK_VMA_WIPEONFORK;
        if (advice == MADV_KEEPONFORK) clear = TASK_VMA_WIPEONFORK;
        return task_advise_vm_areas(current_task, base, size, set, clear) == 0 ?
               0 : -ENOMEM;
    }
    if (advice <= MADV_DONTNEED || advice == MADV_FREE) {
        for (page = base; page < end; page += PAGE_SIZE) {
            for (i = 0; i < current_task->vm->file_map_count; i++) {
                if (page >= current_task->vm->file_maps[i].vaddr &&
                    page < current_task->vm->file_maps[i].vaddr +
                           current_task->vm->file_maps[i].memsz) break;
            }
            if (i == current_task->vm->file_map_count) {
                if (!user_range_mapped_mem(page, PAGE_SIZE)) return -ENOMEM;
            } else if (advice == MADV_FREE &&
                       (!(current_task->vm->file_maps[i].map_flags &
                          TASK_VMA_ANONYMOUS) ||
                        (current_task->vm->file_maps[i].map_flags &
                         TASK_VMA_SHARED))) {
                return -EINVAL;
            }
        }
    }
    if (advice == MADV_NORMAL || advice == MADV_SEQUENTIAL ||
        advice == MADV_RANDOM) {
        if (!user_range_covered_by_vmas(base, size)) return -ENOMEM;
        set = advice == MADV_SEQUENTIAL ? TASK_VMA_SEQUENTIAL :
              advice == MADV_RANDOM ? TASK_VMA_RANDOM : 0;
        return task_advise_vm_areas(current_task, base, size, set,
                                   TASK_VMA_SEQUENTIAL | TASK_VMA_RANDOM) == 0 ? 0 : -ENOMEM;
    }
    if (advice == MADV_WILLNEED) {
        if (!user_range_covered_by_vmas(base, size)) return -ENOMEM;
        for (page = base; page < end; page += PAGE_SIZE) {
            for (i = 0; i < current_task->vm->file_map_count; i++) {
                if (!current_task->vm->file_maps[i].node) continue;
                if (current_task->vm->file_maps[i].map_flags & TASK_VMA_ANONYMOUS)
                    continue;
                if (page >= current_task->vm->file_maps[i].vaddr &&
                    page < current_task->vm->file_maps[i].vaddr +
                        current_task->vm->file_maps[i].memsz) {
                    task_handle_file_page_fault(current_task, page);
                    break;
                }
            }
        }
        return 0;
    }
    if (advice != MADV_DONTNEED && advice != MADV_FREE)
        return 0;
    if (sync_user_range(addr, length, MS_ASYNC, 0) < 0) return -EIO;
    for (i = 0; i < current_task->vm->file_map_count; i++) {
        map = &current_task->vm->file_maps[i];
        start = align_up_u64(map->vaddr, PAGE_SIZE);
        stop = align_up_u64(map->vaddr + map->memsz, PAGE_SIZE);
        if ((map->map_flags & TASK_VMA_SHARED) &&
            (map->map_flags & TASK_VMA_ANONYMOUS)) continue;
        if (start < base) start = base;
        if (stop > end) stop = end;
        if (start < stop) task_release_user_range(current_task, start, stop);
    }
    return 0;
}

static int sync_user_range(void *addr, size_t length, int flags,
                           int require_mapped) {
    uint64_t base;
    uint64_t end;
    uint64_t area_start;
    uint64_t area_end;
    uint64_t start;
    uint64_t finish;
    uint8_t *buffer;
    int i;
    int writable;
    int result;

    if (!current_task) return -ESRCH;
    if (flags & ~(MS_ASYNC | MS_INVALIDATE | MS_SYNC)) return -EINVAL;
    if ((flags & (MS_ASYNC | MS_SYNC)) == (MS_ASYNC | MS_SYNC))
        return -EINVAL;
    base = (uint64_t)(uintptr_t)addr;
    if (base & (PAGE_SIZE - 1)) return -EINVAL;
    if (length == 0) return 0;
    end = base + length;
    if (end < base || end > KERNEL_VMA) return -ENOMEM;
    if (require_mapped && !user_range_covered_by_vmas(base, length))
        return -ENOMEM;
    buffer = NULL;
    for (i = 0; i < current_task->vm->file_map_count; i++) {
        area_start = current_task->vm->file_maps[i].vaddr;
        area_end = area_start + current_task->vm->file_maps[i].memsz;
        if (end <= area_start || base >= area_end) continue;
        if (!(current_task->vm->file_maps[i].map_flags & TASK_VMA_SHARED) ||
            !(current_task->vm->file_maps[i].map_flags & TASK_VMA_FILE) ||
            !current_task->vm->file_maps[i].node) continue;
        start = base > area_start ? base : area_start;
        finish = end < area_end ? end : area_end;
        if (finish > area_start + current_task->vm->file_maps[i].filesz)
            finish = area_start + current_task->vm->file_maps[i].filesz;
        writable = (current_task->vm->file_maps[i].map_flags &
                    TASK_VMA_MAYWRITE) != 0;
        result = task_sync_file_mapping(current_task, &current_task->vm->file_maps[i],
                                        start, finish, &buffer);
        if (result < 0) {
            if (buffer) slab_page_free(buffer, PAGE_SIZE);
            return result;
        }
        if (writable && (flags & MS_SYNC) &&
            vfs_sync_node(current_task->vm->file_maps[i].node, 0) != 0) {
            slab_page_free(buffer, PAGE_SIZE);
            return -EIO;
        }
        if ((flags & MS_INVALIDATE) && finish > start)
            task_release_user_range(current_task, start, align_up_u64(finish, PAGE_SIZE));
    }
    slab_page_free(buffer, PAGE_SIZE);
    return 0;
}

static int sys_msync(void *addr, size_t length, int flags) {
    int result;

    result = sync_user_range(addr, length, flags, 1);
    if (result == 0 && length) pfa_collect_file_pages();
    return result;
}

static int user_page_resident(uint64_t page) {
    task_file_map_t *map;
    vfs_node_t *node;
    vfs_node_t *backing;
    uint64_t offset;
    uint64_t inode;
    int i;

    if (vmm_get_flags_in_pml4(current_task->pml4_phys, page) & VMM_PTE_PRESENT)
        return 1;
    for (i = 0; i < current_task->vm->file_map_count; i++) {
        map = &current_task->vm->file_maps[i];
        if (!map->node || page < map->vaddr || page - map->vaddr >= map->filesz)
            continue;
        node = map->node;
        if (VFS_GET_TYPE(node->flags) != VFS_FILE) continue;
        offset = map->offset + page - map->vaddr;
        if (offset >= node->length) continue;
        if (pfa_file_page_resident(node, 0, offset)) return 1;
        backing = overlay_get_backing_node(node);
        if (!backing) backing = node;
        if (squashfs_file_identity(backing, &inode) &&
            pfa_file_page_resident(NULL, inode, offset)) return 1;
    }
    return 0;
}

static int sys_mincore(void *addr, size_t length, unsigned char *vec) {
    uint64_t base;
    size_t pages;
    size_t i;
    size_t done;
    size_t chunk;
    uint8_t values[64];

    if (!current_task) return -ESRCH;
    if (!vec) return -EFAULT;
    base = (uint64_t)(uintptr_t)addr;
    if (base & 0xFFFu) return -EINVAL;
    if (length == 0) return -EINVAL;
    if (base >= KERNEL_VMA || base + length < base ||
            base + length > KERNEL_VMA) return -ENOMEM;
    pages = (length + 0xFFF) / 0x1000;
    if (!user_range_covered_by_vmas(base, length)) return -ENOMEM;
    if (!user_access_ok(vec, pages, UACCESS_WRITE)) return -EFAULT;
    user_access_end();
    done = 0;
    while (done < pages) {
        chunk = pages - done;
        if (chunk > sizeof(values)) chunk = sizeof(values);
        for (i = 0; i < chunk; i++) {
            values[i] = user_page_resident(base + (done + i) * PAGE_SIZE);
        }
        if (copy_to_user(vec + done, values, chunk) < 0) return -EFAULT;
        done += chunk;
    }
    return 0;
}

#define VM_LOCKED(name, type, params, args, prune)             \
    static type name##_locked params {                          \
        task_vm_t *vm;                                          \
        type result;                                            \
        if (!current_task) return (type)(long)-ESRCH;           \
        vm = current_task->vm;                                  \
        mutex_lock(&vm->lock);                                  \
        result = name args;                                     \
        if (prune) shm_prune_task(current_task);                \
        mutex_unlock(&vm->lock);                                \
        if (prune) pfa_collect_file_pages();                     \
        return result;                                          \
    }

VM_LOCKED(sys_brk, int64_t, (uint64_t a, const char *b, int c), (a, b, c), 1)
VM_LOCKED(sys_mmap, int64_t, (int a, const char *b, int c), (a, b, c), 1)
VM_LOCKED(sys_mmap2, int64_t, (void *a, size_t b, int c, int d, int e,
                               int64_t f), (a, b, c, d, e, f), 1)
VM_LOCKED(sys_munmap, int, (void *a, size_t b), (a, b), 1)
VM_LOCKED(sys_mprotect, int, (void *a, size_t b, int c), (a, b, c), 0)
VM_LOCKED(sys_mremap, void *, (void *a, size_t b, size_t c, int d, void *e),
          (a, b, c, d, e), 1)
VM_LOCKED(sys_madvise, int, (void *a, size_t b, int c), (a, b, c), 0)
VM_LOCKED(sys_mincore, int, (void *a, size_t b, unsigned char *c), (a, b, c),
          0)
VM_LOCKED(sys_msync, int, (void *a, size_t b, int c), (a, b, c), 0)

void syscalls_mem_init(void) {
    syscall_table_set(SYSCALL_SBRK, (void *)(sys_brk_locked));
    syscall_table_set(SYSCALL_MMAP, (void *)(sys_mmap_locked));
    syscall_table_set(SYSCALL_MMAP2, (void *)(sys_mmap2_locked));
    syscall_table_set(SYSCALL_MUNMAP, (void *)(sys_munmap_locked));
    syscall_table_set(SYSCALL_MPROTECT, (void *)(sys_mprotect_locked));
    syscall_table_set(SYSCALL_MREMAP, (void *)(sys_mremap_locked));
    syscall_table_set(SYSCALL_MADVISE, (void *)(sys_madvise_locked));
    syscall_table_set(SYSCALL_MINCORE, (void *)(sys_mincore_locked));
    syscall_table_set(SYSCALL_MSYNC, (void *)(sys_msync_locked));
}
